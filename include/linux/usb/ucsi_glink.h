/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 *
 * Connector status notifications of the QTI UCSI glink driver
 * (drivers/usb/typec/ucsi/ucsi_qti_glink.c), as the msm-5.4 ucsi_glink
 * driver exported them. Clients such as the FSA4480 USB-C audio switch
 * (drivers/soc/qcom/fsa4480-i2c.c) use them to follow analog audio
 * accessory insertion and removal.
 */

#ifndef __UCSI_GLINK_H__
#define __UCSI_GLINK_H__

#include <linux/errno.h>
#include <linux/types.h>
#include <linux/usb/typec.h>

/**
 * struct ucsi_glink_constat_info - connector status passed to the notifier
 * @acc:			accessory mode reported by the PPM
 * @partner_usb:		partner supports USB data
 * @partner_alternate_mode:	partner supports an alternate mode
 * @partner_change:		partner changed since the last status
 * @connect:			something is connected to the port
 */
struct ucsi_glink_constat_info {
	enum typec_accessory acc;
	bool partner_usb;
	bool partner_alternate_mode;
	bool partner_change;
	bool connect;
};

struct notifier_block;

#if IS_ENABLED(CONFIG_UCSI_QTI_GLINK)

int register_ucsi_glink_notifier(struct notifier_block *nb);
int unregister_ucsi_glink_notifier(struct notifier_block *nb);

#else

static inline int register_ucsi_glink_notifier(struct notifier_block *nb)
{
	return -ENODEV;
}

static inline int unregister_ucsi_glink_notifier(struct notifier_block *nb)
{
	return -ENODEV;
}

#endif
#endif
