/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#ifndef _MI_DISP_PARSER_H_
#define _MI_DISP_PARSER_H_

struct dsi_panel;

/* parses the mi,* properties of the panel node into panel->mi_cfg */
int mi_dsi_panel_parse_config(struct dsi_panel *panel);

#endif /* _MI_DISP_PARSER_H_ */
