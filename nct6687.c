// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * nct6687 - Driver for the hardware monitoring functionality of
 *	       Nuvoton NCT6687 Super-I/O chips
 *
 * Copyright (C) 2020  Frederic Boltz <frederic.boltz@gmail.com>
 *
 * Derived from nct6683 driver
 * Copyright (C) 2013  Guenter Roeck <linux@roeck-us.net>
 *
 * Inspired of LibreHardwareMonitor
 * https://github.com/LibreHardwareMonitor/LibreHardwareMonitor
 *
 * Supports the following chips:
 *
 * Chip       #voltage   #fan    #pwm    #temp  chip ID
 * nct6683    14(1)      8       8       7      0xc732  (partial support)
 * nct6686d   21(1)      16      8       32(1)  0xd440
 * nct6687    14(1)      8       8       7      0xd592
 *
 * Notes:
 *	(1) Total number of voltage and 9 displayed.
 */
// #define DEBUG 1
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/acpi.h>
#include <linux/bits.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/hwmon.h>
#include <linux/hwmon-sysfs.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/version.h>
#include <linux/workqueue.h>

#define DRVNAME "nct6687"

#define NCT6687_FAN_CURVE_POINTS 7	   // Number of points in the fan curve registers for each fan.
#define NCT6687_FAN_CURVE_POINT_SIZE 2 // Each curve point occupies 2 registers
#define NCT6687_FIRST_SYSTEM_FAN_INDEX 2
#define NCT6687_FAN_WATCHDOG_MAX_SECONDS 300

enum kinds {
	nct6683,
	nct6686,
	nct6687
};

/*
 * pwm*_enable values follow the hwmon ABI defined in
 * Documentation/ABI/testing/sysfs-class-hwmon:
 *
 *   1  - manual fan speed control (write pwm*)
 *   2+ - automatic fan speed control
 *
 * NCT668x exposes several automatic profiles internally; this driver
 * does not currently let userspace pick between them, so 2 simply means
 * "clear the manual-control bit" and the EC continues running whichever
 * profile firmware configured.
 *
 * The driver previously reported 99 for the auto state and rejected any
 * write other than 1 or 99. That made standard userspace (lm-sensors
 * `fancontrol`, ventd, etc.) trip on `-EINVAL` when restoring auto mode
 * on shutdown. Both values are accepted when writing pwm_enable;
 * reads always return the ABI-conforming 1 or 2.
 */
enum pwm_enable {
	manual_mode = 1,
	auto_mode = 2,
};

/*
 * Legacy auto-mode value historically reported / accepted by this
 * driver. Still accepted for callers that scripted around the old
 * behaviour; never reported when reading pwm_enable.
 */
#define NCT6687_LEGACY_AUTO_MODE 99

static bool force;
static bool manual;
static bool msi_fan_brute_force; /* No longer used; kept so existing options still load. */

module_param(force, bool, 0);
MODULE_PARM_DESC(force, "Set to one to enable support for unknown vendors");

module_param(manual, bool, 0);
MODULE_PARM_DESC(manual, "Set voltage input and voltage label configured with external sensors file");

module_param(msi_fan_brute_force, bool, 0);
MODULE_PARM_DESC(msi_fan_brute_force, "Ignored; msi_alt1 system fans use their direct PWM registers");

static const char *const nct6687_device_names[] = {
	"nct6683",
	"nct6686",
	"nct6687",
};

static const char *const nct6687_chip_names[] = {
	"NCT6683D",
	"NCT6686D",
	"NCT6687D",
};

/*
 * Super-I/O constants and functions
 */

#define NCT6687_LD_HWM 0x0b

#define SIO_REG_LDSEL 0x07		 /* Logical device select */
#define SIO_REG_DEVID 0x20		 /* Device ID (2 bytes) */
#define SIO_REG_DEVREVISION 0x21 /* Device ID (2 bytes) */
#define SIO_REG_ENABLE 0x30		 /* Logical device enable */
#define SIO_REG_ADDR 0x60		 /* Logical device address (2 bytes) */

#define SIO_NCT6683_ID 0xc730
#define SIO_NCT6686_ID 0xd440
#define SIO_NCT6687_ID 0xd590
#define SIO_ID_MASK 0xFFF0

static inline void superio_outb(int ioreg, int reg, int val)
{
	outb(reg, ioreg);
	outb(val, ioreg + 1);
}

static inline int superio_inb(int ioreg, int reg)
{
	outb(reg, ioreg);

	return inb(ioreg + 1);
}

static inline void superio_select(int ioreg, int ld)
{
	outb(SIO_REG_LDSEL, ioreg);
	outb(ld, ioreg + 1);
}

static inline int superio_enter(int ioreg)
{
	/*
	 * Try to reserve <ioreg> and <ioreg + 1> for exclusive access.
	 */
	if (!request_muxed_region(ioreg, 2, DRVNAME))
		return -EBUSY;

	outb(0x87, ioreg);
	outb(0x87, ioreg);

	return 0;
}

static inline void superio_exit(int ioreg)
{
	outb(0xaa, ioreg);
	outb(0x02, ioreg);
	outb(0x02, ioreg + 1);

	release_region(ioreg, 2);
}

/*
 * ISA constants
 */

#define IOREGION_OFFSET 4 /* Use EC port 1 */
#define IOREGION_LENGTH 4

/* Common and NCT6687 specific data */

#define NCT6687_NUM_REG_VOLTAGE ARRAY_SIZE(nct6687_voltage_definition)
#define NCT6687_NUM_REG_TEMP 7
#define NCT6687_NUM_REG_FAN 8

/*
 * Some boards expose extra tachometer-only inputs that have no PWM control
 * path (e.g. MSI MEG Z890 GODLIKE has a second pump header readable at 0x144
 * in the msi_alt1 mapping). Those channels get fanN_input/fanN_label but no
 * pwmN attribute, so all PWM/control arrays stay at NCT6687_NUM_REG_FAN.
 */
#define NCT6687_NUM_REG_FAN_MAX 9
#define NCT6687_NUM_REG_PWM 8
/* One temperature and one PWM attribute per automatic fan curve point */
#define NCT6687_NUM_CURVE_ATTRS (NCT6687_NUM_REG_PWM * NCT6687_FAN_CURVE_POINTS * 2)

#define NCT6687_FAN_MASK_ALL GENMASK(NCT6687_NUM_REG_FAN_MAX - 1, 0)
#define NCT6687_TEMP_MASK_ALL GENMASK(NCT6687_NUM_REG_TEMP - 1, 0)

/* Every use of fan_mask is also limited to the fan channels that nct6687_resolve_layout() found. */
static unsigned int fan_mask = NCT6687_FAN_MASK_ALL;   // Bit N enables fanN+1/pwmN+1
static unsigned int temp_mask = NCT6687_TEMP_MASK_ALL; // Bit N enables tempN+1

module_param(fan_mask, uint, 0444);
MODULE_PARM_DESC(fan_mask, "Bitmask of enabled fan/pwm channels, bit 0 = fan1/pwm1 (default: all channels)");

module_param(temp_mask, uint, 0444);
MODULE_PARM_DESC(temp_mask, "Bitmask of enabled temperature channels, bit 0 = temp1 (default: all channels)");

#define NCT6687_FAN_ENABLED(x) (fan_mask & BIT(x))
#define NCT6687_TEMP_ENABLED(x) (temp_mask & BIT(x))

#define NCT6687_REG_TEMP(x) (0x100 + (x) * 2)
#define NCT6687_REG_VOLTAGE(x) (0x120 + (x) * 2)
#define NCT6687_REG_FAN_RPM(x) (nct6687_layout.fans[x].reg_rpm)
#define NCT6687_REG_PWM(x) (nct6687_layout.fans[x].reg_pwm)
#define NCT6687_REG_PWM_WRITE(x) (nct6687_layout.fans[x].reg_pwm_write)

#define NCT6687_HWM_CFG 0x180

/* Shared by channels 0-7: bit N of the mode register puts channel N under manual control. */
#define NCT6687_REG_FAN_CTRL_MODE 0xA00
/* Manual-control bits of EC fan channels 8-15; the msi_alt1 system fans are 15 down to 10. */
#define NCT6687_REG_FAN_CTRL_MODE_HIGH 0x80F
#define NCT6687_REG_FAN_PWM_COMMAND 0xA01
#define NCT6687_FAN_CFG_REQ 0x80
#define NCT6687_FAN_CFG_DONE 0x40

#define NCT6687_REG_FAN_ENGINE_STS 0xCF8 /* 8 bit */
#define NCT6687_FAN_CFG_PHASE (1 << 3)
#define NCT6687_FAN_CFG_INVALID (1 << 4)
#define NCT6687_FAN_CFG_CHECK_DONE (1 << 5)
#define NCT6687_FAN_CFG_LOCK (1 << 6)

#define NCT6687_REG_BUILD_YEAR 0x604
#define NCT6687_REG_BUILD_MONTH 0x605
#define NCT6687_REG_BUILD_DAY 0x606
#define NCT6687_REG_VERSION_HI 0x608
#define NCT6687_REG_VERSION_LO 0x609

#define EC_SPACE_PAGE_REGISTER_OFFSET 0x00
#define EC_SPACE_INDEX_REGISTER_OFFSET 0x01
#define EC_SPACE_DATA_REGISTER_OFFSET 0x02
#define EC_SPACE_PAGE_SELECT 0xFF

struct voltage_reg {
	u16 reg;
	u16 multiplier;
	const char *label;
};

/* Default voltage register definitions for NCT6687D */
static const struct voltage_reg nct6687_voltage_definition[] = {
	[0] = { .reg = 0, .multiplier = 12, .label = "+12V" },
	[1] = { .reg = 1, .multiplier = 5, .label = "+5V" },
	[2] = { .reg = 11, .multiplier = 1, .label = "+3.3V" },
	[3] = { .reg = 2, .multiplier = 1, .label = "CPU Soc" },
	[4] = { .reg = 4, .multiplier = 1, .label = "CPU Vcore" },
	[5] = { .reg = 9, .multiplier = 1, .label = "CPU 1P8" },
	[6] = { .reg = 10, .multiplier = 1, .label = "CPU VDDP" },
	[7] = { .reg = 3, .multiplier = 2, .label = "DRAM" },
	[8] = { .reg = 5, .multiplier = 1, .label = "Chipset" },
	[9] = { .reg = 6, .multiplier = 1, .label = "CPU SA" },
	[10] = { .reg = 7, .multiplier = 1, .label = "Voltage #2" },
	[11] = { .reg = 8, .multiplier = 1, .label = "AVCC3" },
	[12] = { .reg = 12, .multiplier = 1, .label = "AVSB" },
	[13] = { .reg = 13, .multiplier = 1, .label = "VBat" },
};

/*
 * A board's voltage overrides are indexed by channel and sized to the channel
 * count, so an override past the last channel does not compile. A channel
 * without a label keeps nct6687_voltage_definition's input.
 */

/* MSI Z890 MS-7E32 voltage mapping adapted from LibreHardwareMonitor. */
static const struct voltage_reg nct6687_voltage_ms7e32_overrides[NCT6687_NUM_REG_VOLTAGE] = {
	[2] = { .reg = 8, .multiplier = 1, .label = "+3.3V" },
	[3] = { .reg = 2, .multiplier = 1, .label = "CPU Vcore" },
	[4] = { .reg = 3, .multiplier = 1, .label = "VIN5" },
	[5] = { .reg = 4, .multiplier = 2, .label = "VDIMM" },
	[6] = { .reg = 5, .multiplier = 1, .label = "Chipset" },
	[8] = { .reg = 7, .multiplier = 1, .label = "VIN7" },
	[9] = { .reg = 13, .multiplier = 1, .label = "VTT" },
	[10] = { .reg = 15, .multiplier = 1, .label = "+1.8V" },
	[11] = { .reg = 11, .multiplier = 1, .label = "+3V Standby" },
	[13] = { .reg = 14, .multiplier = 1, .label = "CMOS Battery" },
};

/* MSI MAG B850 TOMAHAWK MAX WIFI (MS-7E62) voltage mapping. */
static const struct voltage_reg
nct6687_voltage_b850_tomahawk_max_overrides[NCT6687_NUM_REG_VOLTAGE] = {
	[2] = { .reg = 8, .multiplier = 1, .label = "+3.3V" },
	[5] = { .reg = 9, .multiplier = 1, .label = "+3V Standby" },
	[6] = { .reg = 10, .multiplier = 1, .label = "AVSB" },
	[7] = { .reg = 3, .multiplier = 2, .label = "CPU VDDIO" },
	[8] = { .reg = 5, .multiplier = 1, .label = "VIN5" },
	[9] = { .reg = 6, .multiplier = 1, .label = "VIN6" },
	[10] = { .reg = 7, .multiplier = 1, .label = "VIN7" },
	[11] = { .reg = 13, .multiplier = 1, .label = "VTT" },
	[12] = { .reg = 15, .multiplier = 1, .label = "VREF" },
	[13] = { .reg = 14, .multiplier = 1, .label = "VBAT" },
};

/*
 * manual=1: the raw reading of voltage register N as inN, for labels and
 * scaling from an external sensors file.
 */
static const struct voltage_reg nct6687_voltage_manual[NCT6687_NUM_REG_VOLTAGE] = {
	[0] = { .reg = 0, .multiplier = 1, .label = "in0" },
	[1] = { .reg = 1, .multiplier = 1, .label = "in1" },
	[2] = { .reg = 2, .multiplier = 1, .label = "in2" },
	[3] = { .reg = 3, .multiplier = 1, .label = "in3" },
	[4] = { .reg = 4, .multiplier = 1, .label = "in4" },
	[5] = { .reg = 5, .multiplier = 1, .label = "in5" },
	[6] = { .reg = 6, .multiplier = 1, .label = "in6" },
	[7] = { .reg = 7, .multiplier = 1, .label = "in7" },
	[8] = { .reg = 8, .multiplier = 1, .label = "in8" },
	[9] = { .reg = 9, .multiplier = 1, .label = "in9" },
	[10] = { .reg = 10, .multiplier = 1, .label = "in10" },
	[11] = { .reg = 11, .multiplier = 1, .label = "in11" },
	[12] = { .reg = 12, .multiplier = 1, .label = "in12" },
	[13] = { .reg = 13, .multiplier = 1, .label = "in13" },
};

static const char *const nct6687_temp_label[] = {
	"CPU",
	"System",
	"VRM MOS",
	"PCH",
	"CPU Socket",
	"PCIe x1",
	"M2_1",
	NULL,
};

struct nct6687_fan_config {
	u16 reg_rpm;
	u16 reg_pwm;
	u16 reg_pwm_write; // PWM write/control register
	const char *label;
};

static const struct nct6687_fan_config nct6687_fan_config_default[] = {
	{.reg_rpm = 0x140, .reg_pwm = 0x160, .reg_pwm_write = 0xA28, .label = "CPU Fan"},		// CPU Fan
	{.reg_rpm = 0x142, .reg_pwm = 0x161, .reg_pwm_write = 0xA29, .label = "Pump Fan"},		// PUMP Fan
	{.reg_rpm = 0x144, .reg_pwm = 0x162, .reg_pwm_write = 0xA2A, .label = "System Fan #1"}, // SYS Fan 1, Nil on others
	{.reg_rpm = 0x146, .reg_pwm = 0x163, .reg_pwm_write = 0xA2B, .label = "System Fan #2"}, // SYS Fan 2, EZConn on others
	{.reg_rpm = 0x148, .reg_pwm = 0x164, .reg_pwm_write = 0xA2C, .label = "System Fan #3"}, // SYS Fan 3
	{.reg_rpm = 0x14A, .reg_pwm = 0x165, .reg_pwm_write = 0xA2D, .label = "System Fan #4"}, // SYS Fan 4
	{.reg_rpm = 0x14C, .reg_pwm = 0x166, .reg_pwm_write = 0xA2E, .label = "System Fan #5"}, // SYS Fan 5
	{.reg_rpm = 0x14E, .reg_pwm = 0x167, .reg_pwm_write = 0xA2F, .label = "System Fan #6"}, // SYS Fan 6
};

// some MSI B850, X870, and Z890 boards
// PWM registers and control registers from LibreHardwareMonitor (NCT6687D with alternative mapping)
// https://github.com/LibreHardwareMonitor/LibreHardwareMonitor/blob/master/LibreHardwareMonitorLib/Hardware/Motherboard/Lpc/Nct677X.cs
static const struct nct6687_fan_config nct6687_fan_config_msi_alt[] = {
	{.reg_rpm = 0x140, .reg_pwm = 0x160, .reg_pwm_write = 0xA28, .label = "CPU Fan"},
	{.reg_rpm = 0x142, .reg_pwm = 0x161, .reg_pwm_write = 0xA29, .label = "Pump Fan"},
	{.reg_rpm = 0x15E, .reg_pwm = 0xE05, .reg_pwm_write = 0x265, .label = "System Fan #1"},
	{.reg_rpm = 0x15C, .reg_pwm = 0xE04, .reg_pwm_write = 0x264, .label = "System Fan #2"},
	{.reg_rpm = 0x15A, .reg_pwm = 0xE03, .reg_pwm_write = 0x263, .label = "System Fan #3"},
	{.reg_rpm = 0x158, .reg_pwm = 0xE02, .reg_pwm_write = 0x262, .label = "System Fan #4"},
	{.reg_rpm = 0x156, .reg_pwm = 0xE01, .reg_pwm_write = 0x261, .label = "System Fan #5"},
	{.reg_rpm = 0x154, .reg_pwm = 0xE00, .reg_pwm_write = 0x260, .label = "System Fan #6"},
	/*
	 * Tachometer-only channel: second pump header (PUMP_SYS Fan 2 in BIOS).
	 * 0x144 is unused in this mapping since the system fans moved to
	 * 0x154-0x15E. No PWM control path has been verified for it, so
	 * reg_pwm/reg_pwm_write are left at 0 and no pwm attribute is created.
	 */
	{.reg_rpm = 0x144, .reg_pwm = 0, .reg_pwm_write = 0, .label = "Pump Fan #2"},
};

/*
 * ASRock boards with the NCT6686D EC (verified on B850I Lightning WiFi) do not
 * act on the direct PWM registers at 0xA28-0xA2F.  Those read back a constant
 * 0x80 and the EC rejects the configuration as invalid on CFG_DONE.  Instead
 * the EC evaluates a 7-point fan curve per channel, based at 0x0B00 with a
 * stride of 0x18:
 *
 *   base + 0x00 .. 0x06   7 temperature points (degrees C)
 *   base + 0x08 .. 0x15   7 duty points (2 bytes each, value in the low byte)
 *
 * Verified against live hardware: interpolating the stored curve at the
 * channel's source temperature exactly reproduces the duty the EC reports at
 * 0x160 + index (three channels, three exact matches).
 *
 * reg_pwm_write therefore addresses the duty points, which every PWM write
 * flattens to a single duty (see nct6687_target_points()).  The EC follows the
 * curve only while the channel's manual-control bit is clear, so this driver
 * keeps that bit clear and a flattened curve is what manual control means here.
 */
static const struct nct6687_fan_config nct6687_fan_config_asrock[] = {
	{.reg_rpm = 0x140, .reg_pwm = 0x160, .reg_pwm_write = 0xB08, .label = "CPU Fan"},
	{.reg_rpm = 0x142, .reg_pwm = 0x161, .reg_pwm_write = 0xB20, .label = "Pump Fan"},
	{.reg_rpm = 0x144, .reg_pwm = 0x162, .reg_pwm_write = 0xB38, .label = "System Fan #1"},
	{.reg_rpm = 0x146, .reg_pwm = 0x163, .reg_pwm_write = 0xB50, .label = "System Fan #2"},
	{.reg_rpm = 0x148, .reg_pwm = 0x164, .reg_pwm_write = 0xB68, .label = "System Fan #3"},
	{.reg_rpm = 0x14A, .reg_pwm = 0x165, .reg_pwm_write = 0xB80, .label = "System Fan #4"},
	{.reg_rpm = 0x14C, .reg_pwm = 0x166, .reg_pwm_write = 0xB98, .label = "System Fan #5"},
	{.reg_rpm = 0x14E, .reg_pwm = 0x167, .reg_pwm_write = 0xBB0, .label = "System Fan #6"},
};

enum nct6687_fan_config_type {
	FAN_CONFIG_AUTO = 0, /* the board's fan map, chosen by nct6687_resolve_layout() */
	FAN_CONFIG_DEFAULT,
	FAN_CONFIG_MSI_ALT1, // some MSI B850, X870, and Z890 boards
	FAN_CONFIG_ASROCK, // ASRock boards whose NCT6686D EC is curve-driven
};

static const char *const nct6687_fan_config_names[] = {
	[FAN_CONFIG_AUTO] = "auto",
	[FAN_CONFIG_DEFAULT] = "default",
	[FAN_CONFIG_MSI_ALT1] = "msi_alt1",
	[FAN_CONFIG_ASROCK] = "asrock",
};

/* What the driver knows about a board; nct6687_resolve_layout() applies it once at load. */
struct nct6687_board_data {
	enum nct6687_fan_config_type fan_config; /* the fan map that fan_config=auto selects */
	unsigned int fan_channels; /* the most fan channels the board has, in any fan map */
	unsigned int hidden_voltage_mask;
	const struct voltage_reg (*voltage_overrides)[NCT6687_NUM_REG_VOLTAGE]; /* NULL: none */
};

/* Every board that is in neither nct6687_msi_alt_boards nor nct6687_asrock_boards. */
static const struct nct6687_board_data nct6687_unlisted_board = {
	.fan_config = FAN_CONFIG_DEFAULT,
	.fan_channels = NCT6687_NUM_REG_FAN,
};

static const struct nct6687_board_data nct6687_msi_alt_default = {
	.fan_config = FAN_CONFIG_MSI_ALT1,
	.fan_channels = NCT6687_NUM_REG_FAN,
};

/* MEG Z890 GODLIKE also exposes a verified second pump tachometer. */
static const struct nct6687_board_data nct6687_msi_alt_dual_pump = {
	.fan_config = FAN_CONFIG_MSI_ALT1,
	.fan_channels = NCT6687_NUM_REG_FAN_MAX,
};

static const struct nct6687_board_data nct6687_ms7e32 = {
	.fan_config = FAN_CONFIG_MSI_ALT1,
	.fan_channels = NCT6687_NUM_REG_FAN,
	.hidden_voltage_mask = BIT(7),
	.voltage_overrides = &nct6687_voltage_ms7e32_overrides,
};

static const struct nct6687_board_data nct6687_b850_tomahawk_max = {
	.fan_config = FAN_CONFIG_MSI_ALT1,
	.fan_channels = NCT6687_NUM_REG_FAN,
	.voltage_overrides = &nct6687_voltage_b850_tomahawk_max_overrides,
};

static const struct nct6687_board_data nct6687_asrock_curve = {
	.fan_config = FAN_CONFIG_ASROCK,
	.fan_channels = NCT6687_NUM_REG_FAN,
};

#define NCT6687_DMI_BOARD(_name) { \
	.matches = { DMI_MATCH(DMI_BOARD_NAME, _name) }, \
}

/*
 * MSI boards that require fan_config=msi_alt1 for proper system fan control
 * These boards use different RPM, PWM and manual-control registers for their system fans
 *
 * Based on LibreHardwareMonitor NCT6687DR chip detection:
 * https://github.com/LibreHardwareMonitor/LibreHardwareMonitor/blob/master/LibreHardwareMonitorLib/Hardware/Motherboard/Lpc/LpcIO.cs
 *
 * NOTE: only NCT6687DR-equipped MSI boards (B840/B850/X870/X870E/Z890) belong
 * here. Earlier MSI series with the plain NCT6687D chip (B650/B660/X670/Z690/
 * Z790, etc.) use the *default* register mapping at 0x140-0x14E and must NOT
 * be added to this list. Forcing fan_config=msi_alt1 on those boards reads
 * EC offsets 0x154-0x15E which are unused (zero) on non-DR variants, causing
 * all SYS_FAN inputs to report 0 RPM. See issue #167 for a worked example
 * on MSI MPG B650 CARBON WIFI (MS-7D74).
 */
static const struct dmi_system_id nct6687_msi_alt_boards[] = {
	// B840 Series
	NCT6687_DMI_BOARD("PRO B840-P WIFI (MS-7E57)"),
	NCT6687_DMI_BOARD("B840M GAMING PLUS WIFI6E (MS-7E77)"),

	// B850 Series
	NCT6687_DMI_BOARD("B850 GAMING PLUS WIFI (MS-7E56)"),
	NCT6687_DMI_BOARD("B850 GAMING PLUS WIFI6E (MS-7E80)"),
	NCT6687_DMI_BOARD("B850M GAMING PLUS WIFI6E (MS-7E81)"),
	NCT6687_DMI_BOARD("B850 GAMING PRO WIFI6E (MS-7E89)"),
	NCT6687_DMI_BOARD("PRO B850-P WIFI (MS-7E56)"),
	NCT6687_DMI_BOARD("PRO B850M-A WIFI (MS-7E66)"),
	{
		.matches = { DMI_MATCH(DMI_BOARD_NAME, "PRO B850M-P WIFI (MS-7E71)") },
		.driver_data = (void *)&nct6687_b850_tomahawk_max,
	},
	NCT6687_DMI_BOARD("MAG B850M MORTAR WIFI (MS-7E61)"),
	{
		.matches = { DMI_MATCH(DMI_BOARD_NAME, "MAG B850 TOMAHAWK MAX WIFI (MS-7E62)") },
		.driver_data = (void *)&nct6687_b850_tomahawk_max,
	},
	NCT6687_DMI_BOARD("MPG B850 EDGE TI WIFI (MS-7E62)"),
	NCT6687_DMI_BOARD("MPG B850I EDGE TI WIFI (MS-7E79)"),
	NCT6687_DMI_BOARD("B850MPOWER (MS-7E83)"),
	{
		.matches = { DMI_MATCH(DMI_BOARD_NAME, "PRO B850-S WIFI6E (MS-7E80)") },
		.driver_data = (void *)&nct6687_b850_tomahawk_max,
	},

	// B860 Series
	NCT6687_DMI_BOARD("MAG B860M MORTAR WIFI (MS-7E40)"),

	// X870 Series
	NCT6687_DMI_BOARD("X870 GAMING PLUS WIFI (MS-7E47)"),
	NCT6687_DMI_BOARD("X870E GAMING PLUS WIFI (MS-7E70)"),
	NCT6687_DMI_BOARD("MAG X870 TOMAHAWK WIFI (MS-7E51)"),
	NCT6687_DMI_BOARD("PRO X870-P WIFI (MS-7E47)"),
	NCT6687_DMI_BOARD("PRO X870E-P WIFI (MS-7E70)"),
	NCT6687_DMI_BOARD("MAG X870E TOMAHAWK WIFI (MS-7E59)"),
	NCT6687_DMI_BOARD("MAG X870E TOMAHAWK MAX WIFI PZ (MS-7E84)"),
	NCT6687_DMI_BOARD("MPG X870E CARBON WIFI (MS-7E49)"),
	NCT6687_DMI_BOARD("MPG X870E EDGE TI WIFI (MS-7E59)"),
	NCT6687_DMI_BOARD("MEG X870E GODLIKE (MS-7E48)"),

	// Z890 Series
	{
		.matches = { DMI_MATCH(DMI_BOARD_NAME, "MEG Z890 GODLIKE (MS-7E21)") },
		.driver_data = (void *)&nct6687_msi_alt_dual_pump,
	},
	NCT6687_DMI_BOARD("MEG Z890 ACE (MS-7E22)"),
	NCT6687_DMI_BOARD("MEG Z890M ACE (MS-7E23)"),
	NCT6687_DMI_BOARD("MPG Z890 CARBON WIFI (MS-7E17)"),
	NCT6687_DMI_BOARD("MPG Z890M CARBON WIFI (MS-7E18)"),
	NCT6687_DMI_BOARD("MPG Z890 EDGE TI WIFI (MS-7E19)"),
	NCT6687_DMI_BOARD("MPG Z890I EDGE TI WIFI (MS-7E33)"),
	NCT6687_DMI_BOARD("Z890 GAMING PLUS WIFI (MS-7E34)"),
	{
		.matches = { DMI_MATCH(DMI_BOARD_NAME, "MAG Z890 TOMAHAWK WIFI (MS-7E32)") },
		.driver_data = (void *)&nct6687_ms7e32,
	},
	NCT6687_DMI_BOARD("PRO Z890-A WIFI (MS-7E32)"),
	NCT6687_DMI_BOARD("PRO Z890-P WIFI (MS-7E34)"),
	NCT6687_DMI_BOARD("PRO Z890-S WIFI (MS-7E54)"),
	NCT6687_DMI_BOARD("PRO Z890-S WIFI WHITE (MS-7E54)"),
	{},
};

/*
 * ASRock boards whose NCT6686D EC needs fan_config=asrock.  Not every ASRock
 * NCT6686D board does (the W790 WS R2.0 works with the default map), so only
 * boards this has been verified on belong here; fan_config=asrock tests others.
 */
static const struct dmi_system_id nct6687_asrock_boards[] = {
	{
		.matches = {
			DMI_MATCH(DMI_BOARD_VENDOR, "ASRock"),
			DMI_MATCH(DMI_BOARD_NAME, "B850I Lightning WiFi"),
		},
		.driver_data = (void *)&nct6687_asrock_curve,
	},
	{},
};

/*
 * msi_alt1 boards whose automatic fan curve blocks (nct6687_curve_msi_alt[])
 * were measured; only these get the pwmN_auto_pointM attributes.
 */
static const struct dmi_system_id nct6687_curve_boards[] = {
	NCT6687_DMI_BOARD("PRO X870E-P WIFI (MS-7E70)"),
	{},
};

static enum nct6687_fan_config_type nct6687_fan_config_type = FAN_CONFIG_AUTO;

/* The fan map and voltage inputs in use, worked out once at load by nct6687_resolve_layout(). */
static struct {
	const struct nct6687_fan_config *fans;
	unsigned int fan_channels;
	const struct voltage_reg *voltage[NCT6687_NUM_REG_VOLTAGE];
	unsigned int hidden_voltage_mask;
	bool curve_board;
} nct6687_layout __ro_after_init;

static void __init nct6687_resolve_layout(void)
{
	const struct dmi_system_id *match = dmi_first_match(nct6687_msi_alt_boards) ?:
					    dmi_first_match(nct6687_asrock_boards);
	const struct nct6687_board_data *board = &nct6687_unlisted_board;
	bool chosen_by_board = nct6687_fan_config_type == FAN_CONFIG_AUTO;
	const char *board_name = dmi_get_system_info(DMI_BOARD_NAME);
	unsigned int map_channels;
	unsigned int i;

	if (match)
		board = match->driver_data ?: &nct6687_msi_alt_default;

	/* Stored back into the fan_config parameter, so that it reads the map in use. */
	if (chosen_by_board)
		nct6687_fan_config_type = board->fan_config;

	if (nct6687_fan_config_type == FAN_CONFIG_MSI_ALT1) {
		nct6687_layout.fans = nct6687_fan_config_msi_alt;
		map_channels = ARRAY_SIZE(nct6687_fan_config_msi_alt);
	} else if (nct6687_fan_config_type == FAN_CONFIG_ASROCK) {
		nct6687_layout.fans = nct6687_fan_config_asrock;
		map_channels = ARRAY_SIZE(nct6687_fan_config_asrock);
	} else {
		nct6687_layout.fans = nct6687_fan_config_default;
		map_channels = ARRAY_SIZE(nct6687_fan_config_default);
	}
	/* Pump Fan #2 is only in the msi_alt1 map, and only the board verified to have it shows it. */
	nct6687_layout.fan_channels = min(map_channels, board->fan_channels);

	for (i = 0; i < NCT6687_NUM_REG_VOLTAGE; i++) {
		const struct voltage_reg *override =
			board->voltage_overrides ? &(*board->voltage_overrides)[i] : NULL;

		if (manual)
			nct6687_layout.voltage[i] = &nct6687_voltage_manual[i];
		else if (override && override->label)
			nct6687_layout.voltage[i] = override;
		else
			nct6687_layout.voltage[i] = &nct6687_voltage_definition[i];
	}
	/* manual=1 shows every raw input. */
	nct6687_layout.hidden_voltage_mask = manual ? 0 : board->hidden_voltage_mask;
	nct6687_layout.curve_board = nct6687_fan_config_type == FAN_CONFIG_MSI_ALT1 &&
				     dmi_first_match(nct6687_curve_boards);

	pr_info("active fan config=%s (%s), %u fan channels, fan mask=0x%x, temp mask=0x%x, board \"%s\"\n",
		nct6687_fan_config_names[nct6687_fan_config_type],
		!chosen_by_board ? "set by fan_config" :
		board == &nct6687_asrock_curve ? "listed ASRock board" :
		match ? "listed MSI board" : "unlisted board",
		nct6687_layout.fan_channels,
		fan_mask, temp_mask, board_name ?: "unknown");
	if (msi_fan_brute_force)
		pr_info("msi_fan_brute_force is no longer used and is ignored\n");
}

static int nct6687_fan_config_op_write_handler(const char *val, const struct kernel_param *kp)
{
	int type = sysfs_match_string(nct6687_fan_config_names, val);

	if (type < 0)
		return type;
	nct6687_fan_config_type = type;

	return 0;
}

static int nct6687_fan_config_op_read_handler(char *buffer, const struct kernel_param *kp)
{
	return sysfs_emit(buffer, "%s\n", nct6687_fan_config_names[nct6687_fan_config_type]);
}

static const struct kernel_param_ops nct6687_fan_config_op_ops = {
	.set = nct6687_fan_config_op_write_handler,
	.get = nct6687_fan_config_op_read_handler};

/*
 * fan_config is read only at load (perm 0444): nct6687_resolve_layout() turns
 * it into nct6687_layout once, before any device exists.
 */
module_param_cb(fan_config, &nct6687_fan_config_op_ops, NULL, 0444);
MODULE_PARM_DESC(fan_config, "Fan register mapping: auto (the board's map, the default), default, msi_alt1 or asrock");

/* ------------------------------------------------------- */

/* A channel's state from before this driver's first change, restored on release. */
struct nct6687_saved_control {
	bool saved; /* the fields below hold the state to restore */
	bool manual_control; /* the channel's manual-control bit */
	u8 target[NCT6687_FAN_CURVE_POINTS]; /* PWM target; only target[0] without curve writes */
};

/* An automatic fan curve: 7 temperature and duty points. */
struct nct6687_curve {
	u8 temp[NCT6687_FAN_CURVE_POINTS]; /* degrees C */
	u8 pwm[NCT6687_FAN_CURVE_POINTS];
};

struct nct6687_data {
	int addr; /* IO base of EC space */
	enum kinds kind;

	struct device *dev;

	/*
	 * Also held across the fan-config handshake, sleeps included: every EC
	 * access is a page/index/data sequence on shared ports, and a handshake
	 * must not interleave with a sensor read.
	 */
	struct mutex update_lock;	/* used to protect sensor updates */
	bool valid;					/* true if following fields are valid */
	unsigned long last_updated; /* In jiffies */

	/*
	 * Voltage values in mV (hwmon ABI). s32 rather than s16 because a
	 * 12-bit raw reading multiplied by the +12V definition's multiplier
	 * of 12 peaks around 49140 mV — past the 32767 ceiling of s16.
	 */
	s32 voltage[NCT6687_NUM_REG_VOLTAGE];

	/* Temperature values */
	s32 temperature[NCT6687_NUM_REG_TEMP];

	/* Fan attribute values */
	u16 rpm[NCT6687_NUM_REG_FAN_MAX];
	struct nct6687_saved_control saved[NCT6687_NUM_REG_FAN];
	/*
	 * Protected by update_lock, which is also held to queue or cancel the
	 * work: every deadline change queues the work at that deadline.
	 */
	struct delayed_work fan_watchdog_work;
	unsigned long fan_watchdog_deadline;
	unsigned int fan_watchdog_timeout;

	u8 pwm[NCT6687_NUM_REG_PWM];
	enum pwm_enable pwm_enable[NCT6687_NUM_REG_PWM];

	/* Remember extra register values over suspend/resume */
	u8 hwm_cfg;
	/*
	 * Emulated manual state for curve-driven ASRock channels: true once a
	 * flat curve has been written and verified, cleared when the channel is
	 * restored.  Kept separate from saved[].saved, which is recorded before
	 * the first write so a partial failure can still be undone.
	 */
	bool manual_active[NCT6687_NUM_REG_PWM];
	u8 manual_pwm[NCT6687_NUM_REG_PWM];

	/* Automatic fan curve attributes, created at probe */
	struct sensor_device_attribute_2 curve_sattrs[NCT6687_NUM_CURVE_ATTRS];
	struct attribute *curve_attrs[NCT6687_NUM_CURVE_ATTRS + 1];
	struct attribute_group curve_group;
	const struct attribute_group *groups[3];

	/*
	 * Curves written through those attributes, written back on resume
	 * because the firmware restores its own. Protected by update_lock.
	 */
	struct nct6687_curve curves[NCT6687_NUM_REG_PWM];
	unsigned long curves_written; /* bit N: curves[N] holds a written curve */
	unsigned long curves_dirty; /* bit N: EC curve state unverified after a failed write */
};

struct nct6687_sio_data {
	enum kinds kind;
};

static u16 nct6687_read(struct nct6687_data *data, u16 address)
{
	u8 page = (u8)(address >> 8);
	u8 index = (u8)(address & 0xFF);
	int res;

	outb_p(EC_SPACE_PAGE_SELECT, data->addr + EC_SPACE_PAGE_REGISTER_OFFSET);
	outb_p(page, data->addr + EC_SPACE_PAGE_REGISTER_OFFSET);
	outb_p(index, data->addr + EC_SPACE_INDEX_REGISTER_OFFSET);

	res = inb_p(data->addr + EC_SPACE_DATA_REGISTER_OFFSET);

	return res;
}

static u16 nct6687_read16(struct nct6687_data *data, u16 reg)
{
	return (nct6687_read(data, reg) << 8) | nct6687_read(data, reg + 1);
}

static void nct6687_write(struct nct6687_data *data, u16 address, u16 value)
{
	u8 page = (u8)(address >> 8);
	u8 index = (u8)(address & 0xFF);

	outb_p(EC_SPACE_PAGE_SELECT, data->addr + EC_SPACE_PAGE_REGISTER_OFFSET);
	outb_p(page, data->addr + EC_SPACE_PAGE_REGISTER_OFFSET);
	outb_p(index, data->addr + EC_SPACE_INDEX_REGISTER_OFFSET);
	outb_p(value, data->addr + EC_SPACE_DATA_REGISTER_OFFSET);
}

/*
 * In the msi_alt1 mapping, system fan 1-6 (index 2-7) are EC fan channels 15
 * down to 10. Their manual-control bits are bits 7 down to 2 of
 * NCT6687_REG_FAN_CTRL_MODE_HIGH, and their PWM targets are 0x265 down to
 * 0x260 (reg_pwm_write). The CPU and pump fans are channels 0 and 1, with their
 * bits in NCT6687_REG_FAN_CTRL_MODE. Read from the fan tables of MSI BIOS 2A52
 * for the PRO X870E-P WIFI (MS-7E70); LibreHardwareMonitor uses the same map.
 */
static bool nct6687_msi_alt_system_fan(int index)
{
	return index >= NCT6687_FIRST_SYSTEM_FAN_INDEX &&
	       nct6687_fan_config_type == FAN_CONFIG_MSI_ALT1;
}

static u16 nct6687_manual_reg(int index)
{
	return nct6687_msi_alt_system_fan(index) ? NCT6687_REG_FAN_CTRL_MODE_HIGH :
						   NCT6687_REG_FAN_CTRL_MODE;
}

static u8 nct6687_manual_mask(int index)
{
	if (nct6687_msi_alt_system_fan(index))
		return BIT(7 - (index - NCT6687_FIRST_SYSTEM_FAN_INDEX));

	return BIT(index);
}

static bool nct6687_read_manual(struct nct6687_data *data, int index)
{
	return nct6687_read(data, nct6687_manual_reg(index)) & nct6687_manual_mask(index);
}

/* Every channel of fan_config=asrock is driven by its fan curve. */
static bool nct6687_uses_asrock_curve(void)
{
	return nct6687_fan_config_type == FAN_CONFIG_ASROCK;
}

/*
 * A fan's PWM target is its reg_pwm_write register, or for fan_config=asrock
 * all 7 duty points of the fan curve (2 bytes per point, value in the low byte).
 */
static unsigned int nct6687_target_points(void)
{
	return nct6687_uses_asrock_curve() ? NCT6687_FAN_CURVE_POINTS : 1;
}

static u16 nct6687_target_register(int index, unsigned int point)
{
	return NCT6687_REG_PWM_WRITE(index) + point * NCT6687_FAN_CURVE_POINT_SIZE;
}

static void nct6687_read_target(struct nct6687_data *data, int index, u8 *target)
{
	unsigned int i;

	for (i = 0; i < nct6687_target_points(); i++)
		target[i] = nct6687_read(data, nct6687_target_register(index, i));
}

/* Writes the points that differ and returns true when every point holds its value. */
static bool nct6687_write_target(struct nct6687_data *data, int index, const u8 *target)
{
	unsigned int points = nct6687_target_points();
	bool changed = false;
	unsigned int i;

	for (i = 0; i < points; i++) {
		u16 reg = nct6687_target_register(index, i);

		if (nct6687_read(data, reg) != target[i]) {
			nct6687_write(data, reg, target[i]);
			changed = true;
		}
	}

	if (!changed)
		return true;

	for (i = 0; i < points; i++) {
		if (nct6687_read(data, nct6687_target_register(index, i)) != target[i]) {
			pr_err("Failed to verify fan %d PWM target\n", index);
			return false;
		}
	}

	return true;
}

static void nct6687_update_temperatures(struct nct6687_data *data)
{
	int i;

	for (i = 0; i < NCT6687_NUM_REG_TEMP; i++) {
		s32 value;
		s32 half;
		s32 temperature;

		if (!NCT6687_TEMP_ENABLED(i))
			continue;

		value = (s8)nct6687_read(data, NCT6687_REG_TEMP(i));
		half = (nct6687_read(data, NCT6687_REG_TEMP(i) + 1) >> 7) & 0x1;
		temperature = (value * 1000) + (500 * half);

		data->temperature[i] = temperature;

		pr_debug("%s[%d]], addr=%04X, value=%d, half=%d, temperature=%d\n",
			 __func__, i, NCT6687_REG_TEMP(i), value, half,
			 temperature);
	}
}

static void nct6687_update_voltage(struct nct6687_data *data)
{
	int index;

	/* Measured voltages and limits */
	for (index = 0; index < NCT6687_NUM_REG_VOLTAGE; index++) {
		const struct voltage_reg *input = nct6687_layout.voltage[index];
		s16 high = nct6687_read(data, NCT6687_REG_VOLTAGE(input->reg)) * 16;
		s16 low = ((u16)nct6687_read(data, NCT6687_REG_VOLTAGE(input->reg) + 1)) >> 4;
		s16 value = low + high;
		/*
		 * value (max 4095) * multiplier (12 for +12V rail) reaches
		 * ~49140 mV, which overflows s16. Use s32 to keep rail values
		 * correct under worst-case inputs.
		 */
		s32 voltage = value * input->multiplier;

		data->voltage[index] = voltage;

		pr_debug("%s[%d], %s, reg=%d, addr=0x%04x, value=%d, voltage=%d\n",
			 __func__, index, input->label, input->reg,
			 NCT6687_REG_VOLTAGE(input->reg), value, voltage);
	}

	pr_debug("nct6687_update_voltage\n");
}

/*
 * A set manual-control bit is manual control on every board.  The ASRock curve
 * is followed only with the bit clear, so there this driver keeps it clear and
 * a channel it holds (with a flattened curve) is in manual control as well.
 */
static enum pwm_enable nct6687_pwm_enable_of(const struct nct6687_data *data, bool manual_bit,
					     int index)
{
	if (manual_bit || (nct6687_uses_asrock_curve() && data->manual_active[index]))
		return manual_mode;

	return auto_mode;
}

static void nct6687_update_fans(struct nct6687_data *data)
{
	int i;

	/* tachometer-only channels included (no PWM state touched here) */
	for (i = 0; i < nct6687_layout.fan_channels; i++) {
		u16 rpm;

		if (!NCT6687_FAN_ENABLED(i))
			continue;

		rpm = nct6687_read16(data, NCT6687_REG_FAN_RPM(i));

		data->rpm[i] = rpm;

		pr_debug("%s[%d], rpm=%d", __func__, i, rpm);
	}

	for (i = 0; i < NCT6687_NUM_REG_PWM; i++) {
		if (!NCT6687_FAN_ENABLED(i))
			continue;

		data->pwm[i] = nct6687_read(data, NCT6687_REG_PWM(i));
		data->pwm_enable[i] = nct6687_pwm_enable_of(data, nct6687_read_manual(data, i), i);

		pr_debug("%s[%d], pwm=%d", __func__, i, data->pwm[i]);
	}
}

static struct nct6687_data *nct6687_update_device(struct device *dev)
{
	struct nct6687_data *data = dev_get_drvdata(dev);

	mutex_lock(&data->update_lock);

	if (time_after(jiffies, data->last_updated + HZ) || !data->valid) {
		/* Measured voltages and limits */
		nct6687_update_voltage(data);

		/* Measured temperatures and limits */
		nct6687_update_temperatures(data);

		/* Measured fan speeds and limits */
		nct6687_update_fans(data);

		data->last_updated = jiffies;
		data->valid = true;
	}

	mutex_unlock(&data->update_lock);

	return data;
}

/* True while the EC is still in a configuration phase or has a request pending. */
static bool nct6687_cfg_busy(struct nct6687_data *data)
{
	return (nct6687_read(data, NCT6687_REG_FAN_ENGINE_STS) & NCT6687_FAN_CFG_PHASE) ||
	       (nct6687_read(data, NCT6687_REG_FAN_PWM_COMMAND) & NCT6687_FAN_CFG_REQ);
}

/* Returns true on success and false on timeout. */
static bool start_fan_cfg_update(struct nct6687_data *data)
{
	bool busy;
	u8 engsts;

	engsts = nct6687_read(data, NCT6687_REG_FAN_ENGINE_STS);
	if (!(engsts & NCT6687_FAN_CFG_LOCK) &&
	    (engsts & NCT6687_FAN_CFG_PHASE)) {
		pr_warn("Fan registers are already accessible\n");
		return true;
	}

	/* Wait up to a second until config phase is done and config request is clear. */
	if (read_poll_timeout(nct6687_cfg_busy, busy, !busy, USEC_PER_MSEC,
			      USEC_PER_SEC, false, data)) {
		pr_err("EC is stuck in configuration phase for too long\n");
		return false;
	}

	nct6687_write(data, NCT6687_REG_FAN_PWM_COMMAND, NCT6687_FAN_CFG_REQ);

	/* Wait up to a second until EC enters config phase and unlocks the register set. */
	if (read_poll_timeout(nct6687_read, engsts,
			      !(engsts & NCT6687_FAN_CFG_LOCK) && (engsts & NCT6687_FAN_CFG_PHASE),
			      USEC_PER_MSEC, USEC_PER_SEC, false,
			      data, NCT6687_REG_FAN_ENGINE_STS)) {
		pr_err("Failed to gain access to fan configuration registers\n");
		return false;
	}

	return true;
}

static bool finish_fan_cfg_update(struct nct6687_data *data)
{
	u8 engsts;
	u8 donecmd;
	bool success = true;

	engsts = nct6687_read(data, NCT6687_REG_FAN_ENGINE_STS);
	if ((engsts & NCT6687_FAN_CFG_LOCK) ||
	    !(engsts & NCT6687_FAN_CFG_PHASE)) {
		pr_warn("Fan registers are already not accessible\n");
		return false;
	}

	/*
	 * Using NCT6687_FAN_CFG_DONE for NCT6683 reportedly switches to auto mode
	 * and clears 0xA00, 0xA28-0xA2F registers.  This could have been an effect
	 * of not locking/unlocking register set properly, but keep 0x00 until
	 * someone re-tests on NCT6683.
	 */
	donecmd = data->kind == nct6683 ? 0x00 : NCT6687_FAN_CFG_DONE;

	nct6687_write(data, NCT6687_REG_FAN_PWM_COMMAND, donecmd);

	/* Wait up to a second until EC checks new configuration. */
	if (read_poll_timeout(nct6687_read, engsts, engsts & NCT6687_FAN_CFG_CHECK_DONE,
			      USEC_PER_MSEC, USEC_PER_SEC, false,
			      data, NCT6687_REG_FAN_ENGINE_STS)) {
		pr_err("Failed waiting for new configuration to be accepted\n");
		success = false;
	}

	if (engsts & NCT6687_FAN_CFG_INVALID) {
		pr_warn("The device rejected new configuration as invalid\n");
		success = false;
	}

	if (!(engsts & NCT6687_FAN_CFG_LOCK)) {
		pr_warn("Fan registers are still accessible\n");
		success = false;
	}

	return success;
}

/* Sets or clears the channel's manual-control bit; nct6687_refresh_fan_state() verifies it. */
static void nct6687_write_manual_bit(struct nct6687_data *data, int index, bool manual_control)
{
	u16 reg = nct6687_manual_reg(index);
	u8 mode = nct6687_read(data, reg);

	if (manual_control)
		mode |= nct6687_manual_mask(index);
	else
		mode &= ~nct6687_manual_mask(index);
	nct6687_write(data, reg, mode);
}

/* The manual-control bit that gives manual_control; the ASRock curve needs it clear. */
static bool nct6687_manual_bit(bool manual_control)
{
	return manual_control && !nct6687_uses_asrock_curve();
}

/*
 * Re-reads the channel's cached PWM state after this driver changed it, so a
 * read never returns the state from before the change, and returns true when
 * the channel's manual-control bit is manual_bit.  Called after the
 * configuration handshake, so it also catches a bit the EC changed on CFG_DONE.
 */
static bool nct6687_refresh_fan_state(struct nct6687_data *data, int index, bool manual_bit)
{
	bool current_bit;

	data->pwm[index] = nct6687_read(data, NCT6687_REG_PWM(index));
	current_bit = nct6687_read_manual(data, index);
	data->pwm_enable[index] = nct6687_pwm_enable_of(data, current_bit, index);
	if (current_bit != manual_bit) {
		pr_err("Failed to verify fan %d control mode\n", index);
		return false;
	}

	return true;
}

/*
 * Ends this driver's manual-control session on the channel, once its
 * manual-control bit is verified to be manual_bit.  From then on pwm_enable
 * follows that bit alone, also on the ASRock curve.
 */
static void nct6687_end_fan_control(struct nct6687_data *data, int index, bool manual_bit)
{
	data->saved[index].saved = false;
	data->manual_active[index] = false;
	data->pwm_enable[index] = manual_bit ? manual_mode : auto_mode;
}

/*
 * Records the channel's state before this driver's first change. Call it inside
 * a configuration handshake and before that change, so that a change that fails
 * halfway can still be undone.
 */
static void nct6687_save_fan_control(struct nct6687_data *data, int index)
{
	struct nct6687_saved_control *saved = &data->saved[index];

	if (saved->saved)
		return;

	saved->manual_control = nct6687_read_manual(data, index);
	nct6687_read_target(data, index, saved->target);
	saved->saved = true;

	pr_debug("Saved fan %d state: manual=%d, PWM target %*ph\n", index,
		 saved->manual_control, nct6687_target_points(), saved->target);
}

/* Writes the saved PWM target back; true when nothing is saved. */
static bool nct6687_restore_fan_pwm(struct nct6687_data *data, int index)
{
	bool success;

	if (!data->saved[index].saved)
		return true;

	if (!start_fan_cfg_update(data))
		return false;

	success = nct6687_write_target(data, index, data->saved[index].target);

	if (!finish_fan_cfg_update(data))
		success = false;

	return success;
}

/* Restores the saved PWM target and control mode; true when nothing is saved. */
static bool nct6687_restore_fan_control(struct nct6687_data *data, int index)
{
	struct nct6687_saved_control *saved = &data->saved[index];

	if (!saved->saved)
		return true;

	if (!nct6687_restore_fan_pwm(data, index))
		return false;

	nct6687_write_manual_bit(data, index, saved->manual_control);
	if (!nct6687_refresh_fan_state(data, index, saved->manual_control))
		return false;

	nct6687_end_fan_control(data, index, saved->manual_control);

	return true;
}

/* Takes manual control of the channel at duty val; called with update_lock held. */
static bool nct6687_set_pwm(struct nct6687_data *data, int index, u8 val)
{
	u8 target[NCT6687_FAN_CURVE_POINTS];
	bool success;

	if (!start_fan_cfg_update(data))
		return false;

	nct6687_save_fan_control(data, index);
	nct6687_write_manual_bit(data, index, nct6687_manual_bit(true));
	memset(target, val, sizeof(target));
	success = nct6687_write_target(data, index, target);

	if (!finish_fan_cfg_update(data))
		success = false;

	if (!nct6687_refresh_fan_state(data, index, nct6687_manual_bit(true)))
		success = false;

	if (nct6687_uses_asrock_curve()) {
		if (success) {
			data->manual_pwm[index] = val;
			data->manual_active[index] = true;
			data->pwm_enable[index] = manual_mode;
		} else if (!data->manual_active[index]) {
			/* Undo any partial write; saved[] stays set if rollback also fails. */
			nct6687_restore_fan_control(data, index);
		}
	}

	return success;
}

static int nct6687_write_pwm(struct device *dev, int index, long val)
{
	struct nct6687_data *data = dev_get_drvdata(dev);
	bool success;

	if (val < 0 || val > 255 || index >= NCT6687_NUM_REG_FAN)
		return -EINVAL;

	mutex_lock(&data->update_lock);
	success = nct6687_set_pwm(data, index, val);
	mutex_unlock(&data->update_lock);

	return success ? 0 : -EIO;
}

static int nct6687_write_pwm_enable(struct device *dev, int index, long val)
{
	struct nct6687_data *data = dev_get_drvdata(dev);
	bool manual_control = val == manual_mode;
	bool success = true;

	if (index >= NCT6687_NUM_REG_FAN)
		return -EINVAL;
	if (val != manual_mode && val != auto_mode && val != NCT6687_LEGACY_AUTO_MODE)
		return -EINVAL;

	mutex_lock(&data->update_lock);

	if (manual_control) {
		if (nct6687_uses_asrock_curve()) {
			/*
			 * No manual mode of its own: flatten the curve at the
			 * held duty (repairing it after a failed write or
			 * resume), or at the duty the EC drives now.
			 */
			u8 duty = data->manual_active[index] ?
				  data->manual_pwm[index] :
				  nct6687_read(data, NCT6687_REG_PWM(index));

			success = nct6687_set_pwm(data, index, duty);
		} else if (!data->saved[index].saved) {
			if (!start_fan_cfg_update(data)) {
				mutex_unlock(&data->update_lock);
				return -EIO;
			}
			nct6687_save_fan_control(data, index);
			success = finish_fan_cfg_update(data);
		}
	} else {
		success = nct6687_restore_fan_pwm(data, index);
	}

	if (success && (!manual_control || !nct6687_uses_asrock_curve())) {
		bool manual_bit = nct6687_manual_bit(manual_control);

		/* auto_mode or NCT6687_LEGACY_AUTO_MODE clears the manual-control bit. */
		nct6687_write_manual_bit(data, index, manual_bit);
		success = nct6687_refresh_fan_state(data, index, manual_bit);
	}

	/* An explicit auto request ends this driver's manual-control session. */
	if (success && !manual_control)
		nct6687_end_fan_control(data, index, false);

	mutex_unlock(&data->update_lock);

	return success ? 0 : -EIO;
}

static void nct6687_fan_watchdog_work(struct work_struct *work)
{
	struct nct6687_data *data = container_of(to_delayed_work(work),
						 struct nct6687_data, fan_watchdog_work);
	int failures = 0;
	int restored = 0;
	int i;

	mutex_lock(&data->update_lock);

	/* A renewal while this work waited for the lock queued it again at the new deadline. */
	if (!data->fan_watchdog_timeout || time_before(jiffies, data->fan_watchdog_deadline)) {
		mutex_unlock(&data->update_lock);
		return;
	}

	for (i = 0; i < NCT6687_NUM_REG_FAN; i++) {
		if (!data->saved[i].saved)
			continue;
		if (nct6687_restore_fan_control(data, i))
			restored++;
		else
			failures++;
	}

	/* The expired lease stays armed, and retried each second, until every channel is back. */
	if (failures)
		mod_delayed_work(system_long_wq, &data->fan_watchdog_work, HZ);
	else
		data->fan_watchdog_timeout = 0;

	mutex_unlock(&data->update_lock);

	if (failures) {
		dev_err_ratelimited(data->dev,
				    "fan-control watchdog expired; restored %d channels, failed to restore %d, retrying\n",
				    restored, failures);
	} else {
		dev_warn(data->dev,
			 "fan-control watchdog expired; restored %d channels\n", restored);
	}
}

static ssize_t fan_control_watchdog_show(struct device *dev,
					 struct device_attribute *attr, char *buf)
{
	struct nct6687_data *data = dev_get_drvdata(dev);
	unsigned int timeout;

	mutex_lock(&data->update_lock);
	timeout = data->fan_watchdog_timeout;
	mutex_unlock(&data->update_lock);

	return sysfs_emit(buf, "%u\n", timeout);
}

static ssize_t fan_control_watchdog_store(struct device *dev,
					  struct device_attribute *attr,
					  const char *buf, size_t count)
{
	struct nct6687_data *data = dev_get_drvdata(dev);
	unsigned int timeout;
	int err;

	err = kstrtouint(buf, 10, &timeout);
	if (err)
		return err;
	if (timeout > NCT6687_FAN_WATCHDOG_MAX_SECONDS)
		return -ERANGE;

	mutex_lock(&data->update_lock);
	data->fan_watchdog_timeout = timeout;
	if (timeout) {
		unsigned long delay = msecs_to_jiffies(timeout * MSEC_PER_SEC);

		/* Queued after the deadline is set, so the work never runs before it. */
		data->fan_watchdog_deadline = jiffies + delay;
		mod_delayed_work(system_long_wq, &data->fan_watchdog_work, delay);
	} else {
		cancel_delayed_work(&data->fan_watchdog_work);
	}
	mutex_unlock(&data->update_lock);

	return count;
}

static DEVICE_ATTR_RW(fan_control_watchdog);

static struct attribute *nct6687_fan_watchdog_attrs[] = {
	&dev_attr_fan_control_watchdog.attr,
	NULL,
};

static const struct attribute_group nct6687_fan_watchdog_group = {
	.attrs = nct6687_fan_watchdog_attrs,
};

/*
 * Automatic fan curves (msi_alt1 boards with the NCT6687D-R).
 *
 * Each PWM channel's curve is a 24-byte block in EC space:
 *   bytes 0-6:   7 temperature points, in degrees C
 *   byte 7:      0
 *   bytes 8-20:  7 duty points (0-255) at even offsets; the odd bytes are 0
 *   bytes 21-23: unknown (02 05 05 on MS-7E70), left as read
 * The block of EC fan channel ch is at 0xB00 + 0x18 * ch. The EC runs the
 * curve while the channel is not under manual control; a curve written during
 * manual control takes effect when the channel returns to automatic mode.
 *
 * The EC interpolates linearly between the points against the CPU temperature
 * and ramps the output at about 2 % per second. It takes a new curve only
 * inside the configuration handshake (start_fan_cfg_update() and
 * finish_fan_cfg_update()). It rejects a curve whose duty falls as the
 * temperature rises: NCT6687_REG_FAN_ENGINE_STS then reads 0xF4, with
 * NCT6687_FAN_CFG_INVALID and bit 7 (DRIVE_BY_DEFAULT_VAL) set, and every
 * fan runs at a fixed default duty (154 on MS-7E70) until a valid curve is
 * written. On acceptance the status reads 0x60 or 0x64.
 *
 * Measured on an MSI PRO X870E-P WIFI (MS-7E70) on 2026-11-08 by direct EC
 * access: raising duty point 1 of SYS_FAN1 (0xC70) from 127 to 170 moved only
 * SYS_FAN1, from 158 to 175, and raising duty point 2 of CPU_FAN (0xB0A) from
 * 89 to 120 moved only CPU_FAN, from 107 to 132, at a CPU temperature of 49 C.
 * The block addresses of PUMP and SYS_FAN2-6 follow the 0x18 stride.
 *
 * The firmware writes its own curves back on resume from S3, so the driver
 * writes back the curves set through its attributes (nct6687_restore_curves()).
 */
#define NCT6687_CURVE_PWM_OFFSET 8
/* Above 127 C the byte's signedness is unknown; no firmware curve goes there. */
#define NCT6687_CURVE_TEMP_MAX 127

/* Curve blocks of the PWM channels in the msi_alt1 mapping, in channel order. */
static const u16 nct6687_curve_msi_alt[NCT6687_NUM_REG_PWM] = {
	0xB00, 0xB18, 0xC68, 0xC50, 0xC38, 0xC20, 0xC08, 0xBF0,
};

/* The channel's curve block, or 0 when it is not known for this board. */
static u16 nct6687_curve_reg(int index)
{
	if (!nct6687_layout.curve_board)
		return 0;

	return nct6687_curve_msi_alt[index];
}

static u16 nct6687_curve_temp_reg(int index, int point)
{
	return nct6687_curve_reg(index) + point;
}

static u16 nct6687_curve_pwm_reg(int index, int point)
{
	return nct6687_curve_reg(index) + NCT6687_CURVE_PWM_OFFSET +
	       point * NCT6687_FAN_CURVE_POINT_SIZE;
}

static void nct6687_read_curve(struct nct6687_data *data, int index, struct nct6687_curve *curve)
{
	int i;

	for (i = 0; i < NCT6687_FAN_CURVE_POINTS; i++) {
		curve->temp[i] = nct6687_read(data, nct6687_curve_temp_reg(index, i));
		curve->pwm[i] = nct6687_read(data, nct6687_curve_pwm_reg(index, i));
	}
}

/* The EC accepts only a curve whose points do not fall. */
static bool nct6687_curve_valid(const struct nct6687_curve *curve)
{
	int i;

	for (i = 1; i < NCT6687_FAN_CURVE_POINTS; i++) {
		if (curve->temp[i] < curve->temp[i - 1] || curve->pwm[i] < curve->pwm[i - 1])
			return false;
	}

	return true;
}

/* Writes all 14 points in one handshake; true when the EC holds and accepted them. */
static bool nct6687_write_curve(struct nct6687_data *data, int index,
				const struct nct6687_curve *curve)
{
	struct nct6687_curve written;
	bool success;
	int i;

	if (!start_fan_cfg_update(data))
		return false;

	for (i = 0; i < NCT6687_FAN_CURVE_POINTS; i++) {
		nct6687_write(data, nct6687_curve_temp_reg(index, i), curve->temp[i]);
		nct6687_write(data, nct6687_curve_pwm_reg(index, i), curve->pwm[i]);
	}

	nct6687_read_curve(data, index, &written);
	success = !memcmp(&written, curve, sizeof(written));
	if (!success)
		pr_err("Failed to verify fan %d curve\n", index);

	if (!finish_fan_cfg_update(data))
		success = false;

	return success;
}

/*
 * Writes back the curves written through the attributes, which the firmware
 * replaces with its own on resume.
 */
static void nct6687_restore_curves(struct nct6687_data *data)
{
	int index;

	for_each_set_bit(index, &data->curves_written, NCT6687_NUM_REG_PWM) {
		if (nct6687_write_curve(data, index, &data->curves[index])) {
			clear_bit(index, &data->curves_dirty);
		} else {
			set_bit(index, &data->curves_dirty);
			dev_err(data->dev, "Failed to restore fan %d curve\n", index);
		}
	}
}

static int nct6687_store_curve_point(struct device *dev, struct device_attribute *attr,
				     bool is_temp, u8 value)
{
	struct sensor_device_attribute_2 *sattr = to_sensor_dev_attr_2(attr);
	struct nct6687_data *data = dev_get_drvdata(dev);
	int index = sattr->nr;
	int point = sattr->index;
	struct nct6687_curve old, curve;
	int err = 0;

	mutex_lock(&data->update_lock);

	nct6687_read_curve(data, index, &old);
	curve = old;
	if (is_temp)
		curve.temp[point] = value;
	else
		curve.pwm[point] = value;

	if (!nct6687_curve_valid(&curve)) {
		err = -EINVAL;
		goto out;
	}

	/*
	 * An unchanged curve is still remembered so resume writes it back,
	 * unless a prior failed write/restore or invalid EC engine status
	 * requires a fresh handshake.
	 */
	if (test_bit(index, &data->curves_dirty) ||
	    (nct6687_read(data, NCT6687_REG_FAN_ENGINE_STS) & NCT6687_FAN_CFG_INVALID) ||
	    memcmp(&curve, &old, sizeof(curve))) {
		if (!nct6687_write_curve(data, index, &curve)) {
			dev_err(dev, "fan %d curve not accepted (engine status 0x%02x); restoring the previous curve\n",
				index, nct6687_read(data, NCT6687_REG_FAN_ENGINE_STS));
			if (nct6687_write_curve(data, index, &old)) {
				clear_bit(index, &data->curves_dirty);
			} else {
				set_bit(index, &data->curves_dirty);
				dev_err(dev, "Failed to restore fan %d curve\n", index);
			}
			err = -EIO;
			goto out;
		}
		clear_bit(index, &data->curves_dirty);
	}

	data->curves[index] = curve;
	set_bit(index, &data->curves_written);

out:
	mutex_unlock(&data->update_lock);

	return err;
}

static ssize_t nct6687_curve_temp_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sensor_device_attribute_2 *sattr = to_sensor_dev_attr_2(attr);
	struct nct6687_data *data = dev_get_drvdata(dev);
	u8 value;

	mutex_lock(&data->update_lock);
	value = nct6687_read(data, nct6687_curve_temp_reg(sattr->nr, sattr->index));
	mutex_unlock(&data->update_lock);

	return sysfs_emit(buf, "%d\n", value * 1000);
}

static ssize_t nct6687_curve_temp_store(struct device *dev, struct device_attribute *attr,
					const char *buf, size_t count)
{
	long val;
	int err;

	err = kstrtol(buf, 10, &val);
	if (err)
		return err;

	val = DIV_ROUND_CLOSEST(clamp_val(val, 0, NCT6687_CURVE_TEMP_MAX * 1000), 1000);
	err = nct6687_store_curve_point(dev, attr, true, val);

	return err ? err : count;
}

static ssize_t nct6687_curve_pwm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sensor_device_attribute_2 *sattr = to_sensor_dev_attr_2(attr);
	struct nct6687_data *data = dev_get_drvdata(dev);
	u8 value;

	mutex_lock(&data->update_lock);
	value = nct6687_read(data, nct6687_curve_pwm_reg(sattr->nr, sattr->index));
	mutex_unlock(&data->update_lock);

	return sysfs_emit(buf, "%d\n", value);
}

static ssize_t nct6687_curve_pwm_store(struct device *dev, struct device_attribute *attr,
				       const char *buf, size_t count)
{
	long val;
	int err;

	err = kstrtol(buf, 10, &val);
	if (err)
		return err;

	if (val < 0 || val > 255)
		return -EINVAL;

	err = nct6687_store_curve_point(dev, attr, false, val);

	return err ? err : count;
}

/* Creates curve attribute n: pwmN_auto_pointM_temp or pwmN_auto_pointM_pwm. */
static int nct6687_add_curve_attr(struct device *dev, struct nct6687_data *data, int n,
				  int index, int point, bool is_temp)
{
	struct sensor_device_attribute_2 *sattr = &data->curve_sattrs[n];
	const char *name;

	name = devm_kasprintf(dev, GFP_KERNEL, "pwm%d_auto_point%d_%s",
			      index + 1, point + 1, is_temp ? "temp" : "pwm");
	if (!name)
		return -ENOMEM;

	sysfs_attr_init(&sattr->dev_attr.attr);
	sattr->dev_attr.attr.name = name;
	sattr->dev_attr.attr.mode = 0644;
	sattr->dev_attr.show = is_temp ? nct6687_curve_temp_show : nct6687_curve_pwm_show;
	sattr->dev_attr.store = is_temp ? nct6687_curve_temp_store : nct6687_curve_pwm_store;
	sattr->nr = index;
	sattr->index = point;
	data->curve_attrs[n] = &sattr->dev_attr.attr;

	return 0;
}

/*
 * Creates pwmN_auto_pointM_temp and pwmN_auto_pointM_pwm for every enabled
 * channel with a known curve block, and the attribute groups to register.
 */
static int nct6687_init_groups(struct device *dev, struct nct6687_data *data)
{
	int groups = 0;
	int count = 0;
	int index;
	int point;
	int err;

	data->groups[groups++] = &nct6687_fan_watchdog_group;

	for (index = 0; index < NCT6687_NUM_REG_PWM; index++) {
		if (!nct6687_curve_reg(index) || !NCT6687_FAN_ENABLED(index))
			continue;

		for (point = 0; point < NCT6687_FAN_CURVE_POINTS; point++) {
			err = nct6687_add_curve_attr(dev, data, count++, index, point, true);
			if (err)
				return err;

			err = nct6687_add_curve_attr(dev, data, count++, index, point, false);
			if (err)
				return err;
		}
	}

	if (count) {
		data->curve_group.attrs = data->curve_attrs;
		data->groups[groups++] = &data->curve_group;
	}

	return 0;
}

static umode_t nct6687_is_visible(const void *drvdata,
				  enum hwmon_sensor_types type, u32 attr, int channel)
{
	switch (type) {
	case hwmon_in:
		return (nct6687_layout.hidden_voltage_mask & BIT(channel)) ? 0 : 0444;
	case hwmon_fan:
		if (channel >= nct6687_layout.fan_channels || !NCT6687_FAN_ENABLED(channel))
			return 0;
		return 0444;
	case hwmon_temp:
		return NCT6687_TEMP_ENABLED(channel) ? 0444 : 0;
	case hwmon_pwm:
		if (channel >= NCT6687_NUM_REG_PWM || !NCT6687_FAN_ENABLED(channel))
			return 0;
		return 0644;
	default:
		return 0;
	}
}

static int nct6687_read_hwmon(struct device *dev, enum hwmon_sensor_types type,
			      u32 attr, int channel, long *val)
{
	struct nct6687_data *data = nct6687_update_device(dev);

	switch (type) {
	case hwmon_in:
		switch (attr) {
		case hwmon_in_input:
			*val = data->voltage[channel];
			return 0;
		default:
			return -EOPNOTSUPP;
		}
	case hwmon_fan:
		switch (attr) {
		case hwmon_fan_input:
			*val = data->rpm[channel];
			return 0;
		default:
			return -EOPNOTSUPP;
		}
	case hwmon_temp:
		switch (attr) {
		case hwmon_temp_input:
			*val = data->temperature[channel];
			return 0;
		default:
			return -EOPNOTSUPP;
		}
	case hwmon_pwm:
		switch (attr) {
		case hwmon_pwm_input:
			*val = data->pwm[channel];
			return 0;
		case hwmon_pwm_enable:
			*val = data->pwm_enable[channel];
			return 0;
		default:
			return -EOPNOTSUPP;
		}
	default:
		return -EOPNOTSUPP;
	}
}

static int nct6687_read_string(struct device *dev, enum hwmon_sensor_types type,
			       u32 attr, int channel, const char **str)
{
	switch (type) {
	case hwmon_in:
		if (attr != hwmon_in_label)
			return -EOPNOTSUPP;
		*str = nct6687_layout.voltage[channel]->label;
		return 0;
	case hwmon_fan:
		if (attr != hwmon_fan_label)
			return -EOPNOTSUPP;
		*str = nct6687_layout.fans[channel].label;
		return 0;
	case hwmon_temp:
		if (attr != hwmon_temp_label)
			return -EOPNOTSUPP;
		*str = nct6687_temp_label[channel];
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int nct6687_write_hwmon(struct device *dev, enum hwmon_sensor_types type,
			       u32 attr, int channel, long val)
{
	if (type != hwmon_pwm)
		return -EOPNOTSUPP;

	switch (attr) {
	case hwmon_pwm_input:
		return nct6687_write_pwm(dev, channel, val);
	case hwmon_pwm_enable:
		return nct6687_write_pwm_enable(dev, channel, val);
	default:
		return -EOPNOTSUPP;
	}
}

#define NCT6687_IN_CONFIG (HWMON_I_INPUT | HWMON_I_LABEL)
#define NCT6687_FAN_CONFIG (HWMON_F_INPUT | HWMON_F_LABEL)
#define NCT6687_TEMP_CONFIG (HWMON_T_INPUT | HWMON_T_LABEL)
#define NCT6687_PWM_CONFIG (HWMON_PWM_INPUT | HWMON_PWM_ENABLE)

static const struct hwmon_channel_info *nct6687_info[] = {
	HWMON_CHANNEL_INFO(in,
			   NCT6687_IN_CONFIG, NCT6687_IN_CONFIG, NCT6687_IN_CONFIG,
			   NCT6687_IN_CONFIG, NCT6687_IN_CONFIG, NCT6687_IN_CONFIG,
			   NCT6687_IN_CONFIG, NCT6687_IN_CONFIG, NCT6687_IN_CONFIG,
			   NCT6687_IN_CONFIG, NCT6687_IN_CONFIG, NCT6687_IN_CONFIG,
			   NCT6687_IN_CONFIG, NCT6687_IN_CONFIG),
	HWMON_CHANNEL_INFO(fan,
			   NCT6687_FAN_CONFIG, NCT6687_FAN_CONFIG, NCT6687_FAN_CONFIG,
			   NCT6687_FAN_CONFIG, NCT6687_FAN_CONFIG, NCT6687_FAN_CONFIG,
			   NCT6687_FAN_CONFIG, NCT6687_FAN_CONFIG, NCT6687_FAN_CONFIG),
	HWMON_CHANNEL_INFO(temp,
			   NCT6687_TEMP_CONFIG, NCT6687_TEMP_CONFIG, NCT6687_TEMP_CONFIG,
			   NCT6687_TEMP_CONFIG, NCT6687_TEMP_CONFIG, NCT6687_TEMP_CONFIG,
			   NCT6687_TEMP_CONFIG),
	HWMON_CHANNEL_INFO(pwm,
			   NCT6687_PWM_CONFIG, NCT6687_PWM_CONFIG, NCT6687_PWM_CONFIG,
			   NCT6687_PWM_CONFIG, NCT6687_PWM_CONFIG, NCT6687_PWM_CONFIG,
			   NCT6687_PWM_CONFIG, NCT6687_PWM_CONFIG),
	NULL,
};

static const struct hwmon_ops nct6687_hwmon_ops = {
	.is_visible = nct6687_is_visible,
	.read = nct6687_read_hwmon,
	.read_string = nct6687_read_string,
	.write = nct6687_write_hwmon,
};

static const struct hwmon_chip_info nct6687_chip_info = {
	.ops = &nct6687_hwmon_ops,
	.info = nct6687_info,
};

/* Get the monitoring functions started */
static inline void nct6687_init_device(struct nct6687_data *data)
{
	u8 tmp;

	pr_debug("nct6687_init_device\n");

	/* Start hardware monitoring if needed */
	tmp = nct6687_read(data, NCT6687_HWM_CFG);
	if (!(tmp & 0x80)) {
		pr_debug("%s: 0x%04x\n", __func__, tmp);
		nct6687_write(data, NCT6687_HWM_CFG, tmp | 0x80);
	}

	// enable SIO voltage
	nct6687_write(data, 0x1BB, 0x61);
	nct6687_write(data, 0x1BC, 0x62);
	nct6687_write(data, 0x1BD, 0x63);
	nct6687_write(data, 0x1BE, 0x64);
	nct6687_write(data, 0x1BF, 0x65);
}

static void nct6687_restore_firmware_state(void *arg)
{
	struct device *dev = arg;
	struct nct6687_data *data = dev_get_drvdata(dev);
	int i;

	/*
	 * The hwmon device, registered after this action, is removed first and
	 * waits for its running sysfs writes, so nothing can queue the watchdog
	 * again; the _sync cancel also stops a retry that queues itself.
	 */
	cancel_delayed_work_sync(&data->fan_watchdog_work);

	mutex_lock(&data->update_lock);

	for (i = 0; i < NCT6687_NUM_REG_FAN; i++) {
		if (!nct6687_restore_fan_control(data, i))
			dev_err(dev, "Failed to restore fan %d control state\n", i);
	}

	mutex_unlock(&data->update_lock);
}

/*
 * EC pages dumped by debugfs ec_pages. Page 4 holds the EC's SMBus master;
 * the firmware stops POST when that master stays busy, so it is never read.
 */
#define NCT6687_EC_DUMP_FIRST_PAGE 0x01
#define NCT6687_EC_DUMP_LAST_PAGE 0x0E
#define NCT6687_EC_SMBUS_PAGE 0x04

/* Read-only dump of the EC pages, one "PPR0: 16 bytes" line per row. */
static int nct6687_ec_pages_show(struct seq_file *s, void *unused)
{
	struct nct6687_data *data = s->private;
	int page, row, col;

	mutex_lock(&data->update_lock);
	if (data->removing) {
		mutex_unlock(&data->update_lock);
		return -ENODEV;
	}

	for (page = NCT6687_EC_DUMP_FIRST_PAGE; page <= NCT6687_EC_DUMP_LAST_PAGE; page++) {
		if (page == NCT6687_EC_SMBUS_PAGE)
			continue;

		for (row = 0; row < 0x100; row += 0x10) {
			seq_printf(s, "%04x:", (page << 8) | row);
			for (col = 0; col < 0x10; col++)
				seq_printf(s, " %02x", nct6687_read(data, (page << 8) | row | col));
			seq_putc(s, '\n');
		}
	}

	mutex_unlock(&data->update_lock);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(nct6687_ec_pages);

static void nct6687_remove_debugfs(void *arg)
{
	debugfs_remove_recursive(arg);
}

static int nct6687_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct nct6687_sio_data *sio_data = dev->platform_data;
	struct nct6687_data *data;
	struct device *hwmon_dev;
	struct dentry *debugfs;
	struct resource *res;
	char build[16];
	int err;

	res = platform_get_resource(pdev, IORESOURCE_IO, 0);
	if (!devm_request_region(dev, res->start, IOREGION_LENGTH, DRVNAME))
		return -EBUSY;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->kind = sio_data->kind;
	data->addr = res->start;
	data->dev = dev;

	mutex_init(&data->update_lock);
	INIT_DELAYED_WORK(&data->fan_watchdog_work, nct6687_fan_watchdog_work);
	platform_set_drvdata(pdev, data);

	/* Register before hwmon so its sysfs interface is removed first. */
	err = devm_add_action_or_reset(dev, nct6687_restore_firmware_state, dev);
	if (err)
		return err;

	nct6687_init_device(data);

	scnprintf(build, sizeof(build), "%02d/%02d/%02d", nct6687_read(data, NCT6687_REG_BUILD_MONTH), nct6687_read(data, NCT6687_REG_BUILD_DAY), nct6687_read(data, NCT6687_REG_BUILD_YEAR));

	dev_info(dev, "%s EC firmware version %d.%d build %s\n", nct6687_chip_names[data->kind], nct6687_read(data, NCT6687_REG_VERSION_HI), nct6687_read(data, NCT6687_REG_VERSION_LO), build);

	err = nct6687_init_groups(dev, data);
	if (err)
		return err;

	hwmon_dev = devm_hwmon_device_register_with_info(
		dev, nct6687_device_names[data->kind], data,
		&nct6687_chip_info, data->groups);
	if (IS_ERR(hwmon_dev))
		return PTR_ERR(hwmon_dev);

	/* Registered after hwmon, so it is removed first. */
	debugfs = debugfs_create_dir(dev_name(dev), NULL);
	debugfs_create_file("ec_pages", 0400, debugfs, data, &nct6687_ec_pages_fops);
	err = devm_add_action_or_reset(dev, nct6687_remove_debugfs, debugfs);
	if (err)
		return err;

	return 0;
}

static int nct6687_suspend(struct device *dev)
{
	struct nct6687_data *data = dev_get_drvdata(dev);

	/*
	 * Do not let the watchdog access the EC while the device is suspended.
	 * User space is frozen, so no sysfs write can queue it again before resume.
	 */
	cancel_delayed_work_sync(&data->fan_watchdog_work);

	mutex_lock(&data->update_lock);
	data->hwm_cfg = nct6687_read(data, NCT6687_HWM_CFG);
	mutex_unlock(&data->update_lock);

	return 0;
}

static int nct6687_resume(struct device *dev)
{
	struct nct6687_data *data = dev_get_drvdata(dev);
	int i;

	mutex_lock(&data->update_lock);

	nct6687_write(data, NCT6687_HWM_CFG, data->hwm_cfg);

	nct6687_restore_curves(data);

	/*
	 * pwm_enable of an ASRock channel this driver holds does not come from
	 * the EC, so flatten its curve again in case the firmware reloaded its
	 * own curve or set the manual-control bit while asleep.  Unchanged
	 * points are not rewritten.  Elsewhere pwm_enable reads the EC's
	 * manual-control bit and so already shows what the firmware left.
	 */
	for (i = 0; i < NCT6687_NUM_REG_FAN; i++) {
		if (!nct6687_uses_asrock_curve() || !data->manual_active[i])
			continue;
		if (!nct6687_set_pwm(data, i, data->manual_pwm[i]))
			dev_err(dev, "Failed to restore fan %d manual control after resume\n", i);
	}

	/* Force re-reading all values */
	data->valid = false;
	/* jiffies stops in system sleep, preserving the remaining lease. */
	if (data->fan_watchdog_timeout) {
		unsigned long now = jiffies;

		mod_delayed_work(system_long_wq, &data->fan_watchdog_work,
				 time_before(now, data->fan_watchdog_deadline) ?
				 data->fan_watchdog_deadline - now : 0);
	}

	mutex_unlock(&data->update_lock);

	return 0;
}

/*
 * Sleep PM ops registered via .driver.pm. The platform_driver.suspend
 * / .resume slots are deprecated; .driver.pm is the modern dispatch
 * path in platform_pm_suspend / platform_pm_resume.
 * The PM helpers also wire freeze/thaw and poweroff/restore, so hibernate uses
 * the same handlers as S3.
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 1, 0)
static SIMPLE_DEV_PM_OPS(nct6687_dev_pm_ops, nct6687_suspend, nct6687_resume);
#define NCT6687_PM_OPS (&nct6687_dev_pm_ops)
#else
static DEFINE_SIMPLE_DEV_PM_OPS(nct6687_dev_pm_ops, nct6687_suspend,
				nct6687_resume);
#define NCT6687_PM_OPS pm_sleep_ptr(&nct6687_dev_pm_ops)
#endif

static struct platform_driver nct6687_driver = {
	.driver = {
		.name = DRVNAME,
		.pm = NCT6687_PM_OPS,
	},
	.probe = nct6687_probe,
};

static int __init nct6687_find(int sioaddr, struct nct6687_sio_data *sio_data)
{
	u16 address;
	u16 verify;
	u16 val;
	int err;

	err = superio_enter(sioaddr);
	if (err)
		return err;

	val = (superio_inb(sioaddr, SIO_REG_DEVID) << 8) | superio_inb(sioaddr, SIO_REG_DEVREVISION);

	pr_debug("found chip ID: 0x%04x\n", val);

	switch (val & SIO_ID_MASK) {
	case SIO_NCT6683_ID:
		sio_data->kind = nct6683;
		break;
	case SIO_NCT6686_ID:
		sio_data->kind = nct6686;
		break;
	case SIO_NCT6687_ID:
		sio_data->kind = nct6687;
		break;
	default:
		if (force) {
			/*
			 * Only allow force=1 on chips whose ID is plausibly in the
			 * Nuvoton NCT668x family (upper nibble 0xD). Other vendors'
			 * SuperIOs — ITE IT87xx at 0x87xx, Fintek F71xxx at 0x07xx,
			 * even Nuvoton's own NCT677x at 0xc8xx-0xc9xx — use
			 * completely different register maps. Forcing the NCT6687
			 * map onto them at minimum produces nonsense readings and
			 * at worst writes to unknown control bits that can leave
			 * the EC in a state the BIOS can no longer recover.
			 *
			 * If you reach this branch the right move is usually to
			 * add the chip ID to the explicit switch above, after
			 * verifying the register map matches; force is meant for
			 * experimentation with brand-new NCT668x variants, not
			 * for cross-vendor attachment.
			 */
			if ((val & 0xF000) != 0xD000) {
				pr_warn("force=1 refused: chip ID 0x%04x is outside the Nuvoton NCT668x range (0xD000-0xDFFF); attach the vendor-appropriate driver instead\n",
					val);
				goto fail;
			}
			pr_warn("force=1: attaching nct6687 to unrecognised chip ID 0x%04x in the NCT668x range — readings may be incorrect, please file a support request with the board's DMI info\n",
				val);
			sio_data->kind = nct6687;
			break;
		}
		if (val != 0xffff)
			pr_debug("unsupported chip ID: 0x%04x\n", val);
		goto fail;
	}

	/* We have a known chip, find the HWM I/O address */
	superio_select(sioaddr, NCT6687_LD_HWM);
	address = (superio_inb(sioaddr, SIO_REG_ADDR) << 8) | superio_inb(sioaddr, SIO_REG_ADDR + 1);
	/* LibreHardwareMonitor's LpcIO reads the address twice, 1 ms apart (Thread.Sleep(1)). */
	usleep_range(1000, 2000);
	verify = (superio_inb(sioaddr, SIO_REG_ADDR) << 8) | superio_inb(sioaddr, SIO_REG_ADDR + 1);

	if (address == 0 || address != verify) {
		pr_err("EC base I/O port unconfigured\n");
		goto fail;
	}

	if ((address & 0x07) == 0x05)
		address &= 0xFFF8;

	if (address < 0x100 || (address & 0xF007) != 0) {
		pr_err("EC Invalid address: 0x%04X\n", address);
		goto fail;
	}

	/* Activate logical device if needed */
	val = superio_inb(sioaddr, SIO_REG_ENABLE);
	if (!(val & 0x01)) {
		pr_warn("Forcibly enabling EC access. Data may be unusable.\n");
		superio_outb(sioaddr, SIO_REG_ENABLE, val | 0x01);
	}

	superio_exit(sioaddr);
	pr_info("Found %s or compatible chip at 0x%04x:0x%04x\n", nct6687_chip_names[sio_data->kind], sioaddr, address);

	return address;

fail:
	superio_exit(sioaddr);
	return -ENODEV;
}

/*
 * when Super-I/O functions move to a separate file, the Super-I/O
 * bus will manage the lifetime of the device and this module will only keep
 * track of the nct6687 driver. But since we use platform_device_alloc(), we
 * must keep track of the device
 */
static struct platform_device *pdev[2];

static int __init sensors_nct6687_init(void)
{
	struct nct6687_sio_data sio_data;
	int sioaddr[2] = {0x2e, 0x4e};
	struct resource res;
	bool found = false;
	int address;
	int i, err;

	if (fan_mask & ~NCT6687_FAN_MASK_ALL) {
		pr_warn("fan_mask=0x%x has bits above fan%d, ignoring them\n", fan_mask, NCT6687_NUM_REG_FAN_MAX);
		fan_mask &= NCT6687_FAN_MASK_ALL;
	}

	if (temp_mask & ~NCT6687_TEMP_MASK_ALL) {
		pr_warn("temp_mask=0x%x has bits above temp%d, ignoring them\n", temp_mask, NCT6687_NUM_REG_TEMP);
		temp_mask &= NCT6687_TEMP_MASK_ALL;
	}

	nct6687_resolve_layout();

	err = platform_driver_register(&nct6687_driver);
	if (err)
		return err;

	/*
	 * initialize sio_data->kind.
	 *
	 * when Super-I/O functions move to a separate file, the Super-I/O
	 * driver will probe 0x2e and 0x4e and auto-detect the presence of a
	 * nct6687 hardware monitor, and call probe()
	 */
	for (i = 0; i < ARRAY_SIZE(pdev); i++) {
		address = nct6687_find(sioaddr[i], &sio_data);
		if (address <= 0)
			continue;

		pdev[i] = platform_device_alloc(DRVNAME, address);
		if (!pdev[i]) {
			err = -ENOMEM;
			goto exit_device_unregister;
		}

		err = platform_device_add_data(pdev[i], &sio_data, sizeof(sio_data));
		if (err)
			goto exit_device_put;

		memset(&res, 0, sizeof(res));

		res.name = DRVNAME;
		res.start = address + IOREGION_OFFSET;
		res.end = address + IOREGION_OFFSET + IOREGION_LENGTH - 1;
		res.flags = IORESOURCE_IO;

		err = acpi_check_resource_conflict(&res);
		if (err) {
			platform_device_put(pdev[i]);
			pdev[i] = NULL;
			continue;
		}

		err = platform_device_add_resources(pdev[i], &res, 1);
		if (err)
			goto exit_device_put;

		/* platform_device_add calls probe() */
		err = platform_device_add(pdev[i]);
		if (err)
			goto exit_device_put;

		found = true;
	}

	if (!found) {
		err = -ENODEV;
		goto exit_unregister;
	}

	return 0;

exit_device_put:
	platform_device_put(pdev[i]);

exit_device_unregister:
	while (--i >= 0) {
		if (pdev[i])
			platform_device_unregister(pdev[i]);
	}

exit_unregister:
	platform_driver_unregister(&nct6687_driver);

	return err;
}

static void __exit sensors_nct6687_exit(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(pdev); i++) {
		if (pdev[i])
			platform_device_unregister(pdev[i]);
	}

	platform_driver_unregister(&nct6687_driver);
}

MODULE_AUTHOR("Frederic Boltz <frederic.boltz@gmail.com>");
MODULE_DESCRIPTION("Driver for NCT6687D");
MODULE_LICENSE("GPL");
MODULE_VERSION("1.0.0");

module_init(sensors_nct6687_init);
module_exit(sensors_nct6687_exit);
