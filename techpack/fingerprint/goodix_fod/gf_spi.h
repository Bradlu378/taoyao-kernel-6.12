/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Goodix under-display (FOD) fingerprint sensor driver, as Xiaomi ships it
 * for taoyao (taoyao-s-oss drivers/input/fingerprint/goodix_fod), on 6.12.
 *
 * Coypright (c) 2017 Goodix
 *
 * Userspace ABI (fingerprint.goodix_fod.so / the Goodix HAL), unchanged:
 * /dev/goodix_fp with the GF_IOC_* ioctls below, netlink protocol
 * NETLINK_TEST (25) carrying one GF_NET_EVENT_* byte, the "uinput-goodix"
 * input device and the "fp_wakelock" wakeup source.
 */
#ifndef __GF_SPI_H
#define __GF_SPI_H

#include <linux/types.h>
#include <linux/input.h>
#include <linux/list.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>

/**********************************************************/
enum FP_MODE {
	GF_IMAGE_MODE = 0,
	GF_KEY_MODE,
	GF_SLEEP_MODE,
	GF_FF_MODE,
	GF_DEBUG_MODE = 0x56
};

#define SUPPORT_NAV_EVENT

#if defined(SUPPORT_NAV_EVENT)
#define GF_NAV_INPUT_UP				KEY_UP
#define GF_NAV_INPUT_DOWN			KEY_DOWN
#define GF_NAV_INPUT_LEFT			KEY_LEFT
#define GF_NAV_INPUT_RIGHT			KEY_RIGHT
#define GF_NAV_INPUT_CLICK			KEY_VOLUMEDOWN
#define GF_NAV_INPUT_DOUBLE_CLICK		KEY_VOLUMEUP
#define GF_NAV_INPUT_LONG_PRESS			KEY_SEARCH
#define GF_NAV_INPUT_HEAVY			KEY_CHAT
#endif

#define GF_KEY_INPUT_HOME			KEY_HOME
#define GF_KEY_INPUT_MENU			KEY_MENU
#define GF_KEY_INPUT_BACK			KEY_BACK
#define GF_KEY_INPUT_POWER			KEY_POWER
#define GF_KEY_INPUT_CAMERA			KEY_CAMERA

#if defined(SUPPORT_NAV_EVENT)
typedef enum gf_nav_event {
	GF_NAV_NONE = 0,
	GF_NAV_FINGER_UP,
	GF_NAV_FINGER_DOWN,
	GF_NAV_UP,
	GF_NAV_DOWN,
	GF_NAV_LEFT,
	GF_NAV_RIGHT,
	GF_NAV_CLICK,
	GF_NAV_HEAVY,
	GF_NAV_LONG_PRESS,
	GF_NAV_DOUBLE_CLICK,
} gf_nav_event_t;
#endif

typedef enum gf_key_event {
	GF_KEY_NONE = 0,
	GF_KEY_HOME,
	GF_KEY_POWER,
	GF_KEY_MENU,
	GF_KEY_BACK,
	GF_KEY_CAMERA,
} gf_key_event_t;

struct gf_key {
	enum gf_key_event key;
	uint32_t value;	/* key down = 1, key up = 0 */
};

struct gf_key_map {
	unsigned int type;
	unsigned int code;
};

struct gf_ioc_chip_info {
	unsigned char vendor_id;
	unsigned char mode;
	unsigned char operation;
	unsigned char reserved[5];
};

#define GF_IOC_MAGIC	'g'	/* define magic number */
#define GF_IOC_INIT				_IOR(GF_IOC_MAGIC, 0, uint8_t)
#define GF_IOC_EXIT				_IO(GF_IOC_MAGIC, 1)
#define GF_IOC_RESET				_IO(GF_IOC_MAGIC, 2)
#define GF_IOC_ENABLE_IRQ			_IO(GF_IOC_MAGIC, 3)
#define GF_IOC_DISABLE_IRQ			_IO(GF_IOC_MAGIC, 4)
#define GF_IOC_ENABLE_SPI_CLK			_IOW(GF_IOC_MAGIC, 5, uint32_t)
#define GF_IOC_DISABLE_SPI_CLK			_IO(GF_IOC_MAGIC, 6)
#define GF_IOC_ENABLE_POWER			_IO(GF_IOC_MAGIC, 7)
#define GF_IOC_DISABLE_POWER			_IO(GF_IOC_MAGIC, 8)
#define GF_IOC_INPUT_KEY_EVENT			_IOW(GF_IOC_MAGIC, 9, struct gf_key)
#define GF_IOC_ENTER_SLEEP_MODE			_IO(GF_IOC_MAGIC, 10)
#define GF_IOC_GET_FW_INFO			_IOR(GF_IOC_MAGIC, 11, uint8_t)
#define GF_IOC_REMOVE				_IO(GF_IOC_MAGIC, 12)
#define GF_IOC_CHIP_INFO			_IOW(GF_IOC_MAGIC, 13, struct gf_ioc_chip_info)

#if defined(SUPPORT_NAV_EVENT)
#define GF_IOC_NAV_EVENT			_IOW(GF_IOC_MAGIC, 14, gf_nav_event_t)
#define GF_IOC_MAXNR				15	/* THIS MACRO IS NOT USED NOW... */
#else
#define GF_IOC_MAXNR				14	/* THIS MACRO IS NOT USED NOW... */
#endif

/*
 * Stock build options: platform bus, netlink events, no AP-side SPI clock
 * control, no fasync, no power GPIO (GF_PW_CTL), no fp_vdd_vreg.
 */
#define USE_PLATFORM_BUS		1
#define GF_NETLINK_ENABLE		1
#define GF_NET_EVENT_IRQ		1
#define GF_NET_EVENT_FB_BLACK		2
#define GF_NET_EVENT_FB_UNBLACK		3
#define NETLINK_TEST			25

struct gf_dev {
	dev_t devt;
	struct list_head device_entry;
	struct platform_device *spi;

	struct input_dev *input;
	/* buffer is NULL unless this device is open (users > 0) */
	unsigned int users;
	int irq_gpio;
	int reset_gpio;
	int irq;
	int irq_enabled;
	/* the GPIOs and the interrupt are held only while the node is open */
	bool gpios_requested;
	bool irq_requested;
	char device_available;
	/* the sensor rail ("l11c_vdd" on taoyao), on from probe to remove */
	struct regulator *vreg;
	bool vreg_enabled;
};

int gf_parse_dts(struct gf_dev *gf_dev);
void gf_cleanup(struct gf_dev *gf_dev);

int gf_power_on(struct gf_dev *gf_dev);
int gf_power_off(struct gf_dev *gf_dev);

int gf_hw_reset(struct gf_dev *gf_dev, unsigned int delay_ms);
int gf_irq_num(struct gf_dev *gf_dev);

void gf_sendnlmsg(char *message);
int gf_netlink_init(void);
void gf_netlink_exit(void);

#endif /* __GF_SPI_H */
