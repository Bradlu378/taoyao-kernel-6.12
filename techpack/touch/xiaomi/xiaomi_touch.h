/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Xiaomi touch feature core interface.
 * Exported helpers may sleep and must be called from process
 * context (a threaded interrupt handler or a work item is fine).
 */

#ifndef __XIAOMI__TOUCH_H
#define __XIAOMI__TOUCH_H

/* the touch drivers rely on this include set, keep it */
#include <linux/device.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/wait.h>
#include <linux/types.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/debugfs.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/mempolicy.h>
#include <linux/dma-mapping.h>
#include <linux/export.h>
#include <linux/rtc.h>
#include <linux/seq_file.h>
#include <linux/time64.h>

/* MAX_BUF_SIZE, THP_CMD_BASE, enum MODE_CMD, enum MODE_TYPE (userspace ABI) */
#include <uapi/linux/xiaomi_touch.h>

/* touch_mode[][] columns: indexed by enum MODE_CMD (CUR, DEF, MIN, MAX, ...) */
#define VALUE_TYPE_SIZE 6
#define VALUE_GRIP_SIZE 9
#define BTN_INFO 0x152
#define MAX_TOUCH_ID 10
#define RAW_BUF_NUM 4

/* values of /sys/class/touch/touch_dev/suspend_state */
enum suspend_state {
	XIAOMI_TOUCH_RESUME = 0,
	XIAOMI_TOUCH_SUSPEND,
	XIAOMI_TOUCH_LP1,
	XIAOMI_TOUCH_LP2,
};

struct xiaomi_touch_interface {
	int thp_cmd_buf[MAX_BUF_SIZE];
	char thp_cmd_data_buf[MAX_BUF_SIZE];
	int thp_cmd_size;
	int thp_cmd_data_size;
	int touch_mode[Touch_Mode_NUM][VALUE_TYPE_SIZE];
	int (*setModeValue)(int Mode, int value);
	int (*setModeLongValue)(int Mode, int value_len, int *value);
	int (*getModeValue)(int Mode, int value_type);
	int (*getModeAll)(int Mode, int *modevalue);
	int (*resetMode)(int Mode);
	int (*prox_sensor_read)(void);
	int (*prox_sensor_write)(int on);
	int (*palm_sensor_read)(void);
	int (*palm_sensor_write)(int on);
	int (*get_touch_rx_num)(void);
	int (*get_touch_tx_num)(void);
	int (*get_touch_x_resolution)(void);
	int (*get_touch_y_resolution)(void);
	int (*enable_touch_raw)(int en);
	int (*enable_clicktouch_raw)(int count);
	int (*enable_touch_delta)(bool en);
	u8 (*panel_vendor_read)(void);
	u8 (*panel_color_read)(void);
	u8 (*panel_display_read)(void);
	char (*touch_vendor_read)(void);
	/* Optional high sampling rate and super-resolution callbacks */
	int (*bump_sample_rate)(int on);
	int (*get_touch_super_resolution_factor)(void);
	int long_mode_len;
	int long_mode_value[MAX_BUF_SIZE];

	bool is_enable_touchraw;
	int thp_downthreshold;
	int thp_upthreshold;
	int thp_movethreshold;
	int thp_noisefilter;
	int thp_islandthreshold;
	int thp_smooth;
	int thp_dump_raw;
	bool is_enable_touchdelta;
	int bump_sample_rate_status;
};

struct xiaomi_touch {
	struct miscdevice misc_dev;
	struct device *dev;
	struct class *class;
	struct mutex mutex;
	struct mutex palm_mutex;
	struct mutex prox_mutex;
	struct mutex fod_press_status_mutex;
	struct mutex gesture_mutex;
	wait_queue_head_t wait_queue;
};

#define LAST_TOUCH_EVENTS_MAX 512

enum touch_state {
	EVENT_INIT,
	EVENT_DOWN,
	EVENT_UP,
};

struct touch_event {
	u32 slot;
	enum touch_state state;
	struct timespec64 touch_time;
};

struct last_touch_event {
	int head;
	struct touch_event touch_event_buf[LAST_TOUCH_EVENTS_MAX];
};

struct xiaomi_touch_pdata {
	struct xiaomi_touch *device;
	struct xiaomi_touch_interface *touch_data[2];
	int suspend_state;
	phys_addr_t phy_base;
	int raw_head;
	int raw_tail;
	int raw_len;
	unsigned int *raw_data;
	spinlock_t raw_lock;
	int palm_value;
	bool palm_changed;
	int prox_value;
	bool prox_changed;
	const char *name;
	int fod_press_status_value;
	int gesture_single_tap_value;
	int gesture_double_tap_value;
	/* sensors.xiaomi.v2 enable flags (stored only; the IC modes follow the ioctls) */
	int gesture_single_tap_enabled;
	int gesture_double_tap_enabled;
	int fod_longpress_gesture_enabled;
	spinlock_t events_lock;
	int event_state[MAX_TOUCH_ID];
	struct proc_dir_entry *last_touch_events_proc;
	struct last_touch_event *last_touch_events;
};

/* the "touch" class; touch drivers put their own "tp_dev" device in it */
extern struct class *get_xiaomi_touch_class(void);

/* /sys/class/touch/touch_dev */
extern struct device *get_xiaomi_touch_dev(void);

/*
 * Register the mode/ioctl callbacks of touch panel touchId (0 = primary,
 * 1 = secondary). Every non-NULL callback in data is copied; data itself is
 * not kept. Returns -ENODEV before xiaomi_touch has probed.
 */
extern int xiaomitouch_register_modedata(int touchId,
					 struct xiaomi_touch_interface *data);

/* palm cover state: 1 covered, 0 not; notifies palm_sensor on change */
extern int update_palm_sensor_value(int value);

/* proximity (ear) state from the touch IC; notifies prox_sensor on change */
extern int update_prox_sensor_value(int value);

/* newer Xiaomi name for update_prox_sensor_value() */
extern int update_p_sensor_value(int value);

/*
 * Finger on the FOD area: 1 down, 0 up. Notifies fod_press_status on change
 * (the UdfpsHandler polls it). Does not touch the display.
 */
extern int update_fod_press_status(int value);

/*
 * The whole FOD press path in one call, as Xiaomi's touch drivers do it:
 * mi_disp_set_fod_queue_work(pressed, true) in msm_drm.ko (local HBM, looked
 * up at run time, skipped when the display module is not loaded), then
 * update_fod_press_status(pressed). Returns update_fod_press_status()'s
 * result.
 */
extern int xiaomi_touch_fod_press(int pressed);

/* single / double tap gesture seen: sets *_tap_state to 1 and notifies it */
extern int notify_gesture_single_tap(void);
extern int notify_gesture_double_tap(void);

/* raw frame for the THP HAL (mmap of /dev/xiaomi-touch); len is clamped */
extern int copy_touch_rawdata(char *raw_base, int len);

/* notifies update_rawdata: a new frame is in the shared buffer */
extern int update_touch_rawdata(void);

/* notifies clicktouch_raw */
extern int update_clicktouch_raw(void);

/* /proc/last_touch_events: slot 0..MAX_TOUCH_ID-1, state 1 down / 0 up; atomic-safe */
extern void last_touch_events_collect(int slot, int state);

/* enum suspend_state; notifies suspend_state */
extern int xiaomi_touch_set_suspend_state(int state);

/* queues {cmd, value} for the THP HAL in touch_thp_cmd and notifies it */
extern void thp_send_cmd_to_hal(int cmd, int value);

#endif /* __XIAOMI__TOUCH_H */
