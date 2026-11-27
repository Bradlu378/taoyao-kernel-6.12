/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Hook for touch drivers into the Xiaomi mi_disp local HBM (under-display
 * fingerprint) support of msm_drm.ko.
 */

#ifndef _MI_DISP_FOD_H_
#define _MI_DISP_FOD_H_

#include <linux/errno.h>
#include <linux/module.h>
#include <linux/types.h>

/*
 * Exported (GPL) by msm_drm.ko, techpack/display/msm/mi_disp/mi_sde_connector.c:
 * fod_btn 1 = finger down on the sensor area, 0 = finger up; from_touch is
 * true for touch drivers. It queues the local HBM on/off and returns at once,
 * so it may be called from a threaded interrupt handler.
 */
int mi_disp_set_fod_queue_work(u32 fod_btn, bool from_touch);

/*
 * Looks the display symbol up at run time, so the touch module neither
 * depends on msm_drm.ko for loading nor fails to load without it.
 */
static inline int mi_disp_fod_notify(u32 fod_btn)
{
	int (*fn)(u32 fod_btn, bool from_touch);
	int ret;

	fn = symbol_get(mi_disp_set_fod_queue_work);
	if (!fn)
		return -ENODEV;

	ret = fn(fod_btn, true);
	symbol_put(mi_disp_set_fod_queue_work);

	return ret;
}

#endif /* _MI_DISP_FOD_H_ */
