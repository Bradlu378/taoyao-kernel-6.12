/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#ifndef _MI_SDE_CRTC_H_
#define _MI_SDE_CRTC_H_

struct sde_crtc_state;
struct msm_property_info;

#if IS_ENABLED(CONFIG_MI_DISP)
/*
 * "mi_fod_sync_info": the vendor composer tells which FOD/AOD layers
 * (MI_DIMLAYER_*) the frame carries.
 */
void mi_sde_crtc_install_properties(struct msm_property_info *property_info);
void mi_sde_crtc_update_layer_state(struct sde_crtc_state *cstate);
#else
static inline void mi_sde_crtc_install_properties(struct msm_property_info *property_info)
{
}

static inline void mi_sde_crtc_update_layer_state(struct sde_crtc_state *cstate)
{
}
#endif

#endif /* _MI_SDE_CRTC_H_ */
