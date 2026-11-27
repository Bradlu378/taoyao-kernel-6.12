/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _SDE_UAPI_LAHAINA_H
#define _SDE_UAPI_LAHAINA_H

#include <linux/build_bug.h>
#include <linux/stddef.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <drm/drm_property.h>
#include <drm/msm_drm_pp.h>
#include <drm/sde_drm.h>

/* scaler_v2 bytes a lahaina composer passes: everything before de_lpf_flags */
#define SDE_UAPI_LAHAINA_SCALER_V2_LEN	0x1a8

/* roi_v1 bytes a lahaina composer passes: everything before roi_feature_flags */
#define SDE_UAPI_LAHAINA_ROI_V1_LEN	0x24

/* sizeof(struct drm_msm_ltm_stats_data) in the lahaina UAPI (LTM_BLOCK_SIZE 2) */
#define SDE_UAPI_LAHAINA_LTM_STATS_LEN	0x45c0

#if IS_ENABLED(CONFIG_DRM_SDE_LAHAINA_UAPI)
/* a lahaina LTM client reads the stats with init_h[2] */
#define SDE_UAPI_LTM_INIT_H	2
#else
#define SDE_UAPI_LTM_INIT_H	LTM_BLOCK_SIZE
#endif

/*
 * The part of drm_msm_ltm_stats_data that the driver writes after each
 * histogram, from init_h[] on. Only the init_h[] length differs between the
 * lahaina layout and the current one, so with the lahaina UAPI everything
 * after it is written where a lahaina LTM client (libdpps) reads it.
 */
struct sde_uapi_ltm_stats_tail {
	__u32 init_h[SDE_UAPI_LTM_INIT_H];
	__u32 init_v;
	__u32 inc_h;
	__u32 inc_v;
	__u32 portrait_en;
	__u32 merge_en;
	__u32 cfg_param_01;
	__u32 cfg_param_02;
	__u32 cfg_param_03;
	__u32 cfg_param_04;
	__u32 feature_flag;
	__u32 checksum;
};

static_assert(offsetof(struct drm_msm_ltm_stats_data, init_h) +
	sizeof(struct sde_uapi_ltm_stats_tail) ==
	(IS_ENABLED(CONFIG_DRM_SDE_LAHAINA_UAPI) ? SDE_UAPI_LAHAINA_LTM_STATS_LEN :
	 sizeof(struct drm_msm_ltm_stats_data)));

static inline struct sde_uapi_ltm_stats_tail *sde_uapi_ltm_stats_tail(
		struct drm_msm_ltm_stats_data *stats)
{
	return (struct sde_uapi_ltm_stats_tail *)stats->init_h;
}

#if IS_ENABLED(CONFIG_DRM_SDE_LAHAINA_UAPI)
struct drm_property_blob *sde_uapi_lahaina_blob(struct drm_device *dev,
		const char *name, struct drm_property_blob *blob);

static inline unsigned long sde_uapi_copy_scaler_v2(struct sde_drm_scaler_v2 *dst,
		const void __user *usr)
{
	memset(dst, 0, sizeof(*dst));
	return copy_from_user(dst, usr, SDE_UAPI_LAHAINA_SCALER_V2_LEN);
}

/* no SPR ROI from a lahaina composer: roi_feature_flags 0 keeps spr_roi = roi */
static inline unsigned long sde_uapi_copy_roi_v1(struct sde_drm_roi_v1 *dst,
		const void __user *usr)
{
	memset(dst, 0, sizeof(*dst));
	return copy_from_user(dst, usr, SDE_UAPI_LAHAINA_ROI_V1_LEN);
}
#else
static inline struct drm_property_blob *sde_uapi_lahaina_blob(struct drm_device *dev,
		const char *name, struct drm_property_blob *blob)
{
	return blob;
}

static inline unsigned long sde_uapi_copy_scaler_v2(struct sde_drm_scaler_v2 *dst,
		const void __user *usr)
{
	return copy_from_user(dst, usr, sizeof(*dst));
}

static inline unsigned long sde_uapi_copy_roi_v1(struct sde_drm_roi_v1 *dst,
		const void __user *usr)
{
	return copy_from_user(dst, usr, sizeof(*dst));
}
#endif

#endif /* _SDE_UAPI_LAHAINA_H */
