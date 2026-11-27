/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _DSI_MI_DISPLAY_H_
#define _DSI_MI_DISPLAY_H_

struct dsi_display;

/*
 * Xiaomi mi_disp hooks (/sys/class/mi_display/disp-DSI-<n> and /dev/mi_display).
 */
#if IS_ENABLED(CONFIG_MI_DISP)
int dsi_mi_display_register(void);
void dsi_mi_display_unregister(void);
void dsi_mi_display_init(struct dsi_display *display);
void dsi_mi_display_deinit(struct dsi_display *display);
void dsi_mi_display_fps_changed(struct dsi_display *display);
#else
static inline int dsi_mi_display_register(void)
{
	return 0;
}

static inline void dsi_mi_display_unregister(void)
{
}

static inline void dsi_mi_display_init(struct dsi_display *display)
{
}

static inline void dsi_mi_display_deinit(struct dsi_display *display)
{
}

static inline void dsi_mi_display_fps_changed(struct dsi_display *display)
{
}
#endif

#if IS_ENABLED(CONFIG_MI_DISP)
/* after a successful dsi_display_set_power(), and for SDE_MODE_DPMS_OFF */
void dsi_mi_display_power_event(struct dsi_display *display, int power_mode);
#else
static inline void dsi_mi_display_power_event(struct dsi_display *display,
		int power_mode)
{
}
#endif

#endif /* _DSI_MI_DISPLAY_H_ */
