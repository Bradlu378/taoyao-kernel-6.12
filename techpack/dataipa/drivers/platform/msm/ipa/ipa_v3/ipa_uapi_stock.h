/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Stock SM7325 vendor IPA UAPI translation helpers.
 */
#ifndef _IPA_UAPI_STOCK_H_
#define _IPA_UAPI_STOCK_H_

#ifdef CONFIG_IPA_VENDOR_54_COMPAT
#include <linux/compiler_types.h>
#include <linux/ioctl.h>
#include <linux/types.h>
#include <linux/msm_ipa.h>

/*
 * The stock struct ipa_ioc_get_ep_info has no teth_prot/teth_prot_valid
 * (24 bytes), so its GET_PHERIPHERAL_EP_INFO number is 0xc018cf52.
 */
#define IPA_IOC_GET_PHERIPHERAL_EP_INFO_STOCK \
	_IOC(_IOC_READ | _IOC_WRITE, IPA_IOC_MAGIC, \
		IPA_IOCTL_GET_PHERIPHERAL_EP_INFO, 24)

/*
 * Called by ipa3_ioctl() for every command, after the clock vote. Returns
 * false when uapi_stock is off or @cmd carries nothing that differs in the
 * stock layout; otherwise it has run the command and *@retval is its result.
 */
bool ipa3_is_uapi_stock(void);
bool ipa3_stock_ioctl(unsigned int cmd, unsigned long arg, long *retval);
size_t ipa3_stock_msg_len(const struct ipa_msg_meta *meta);

/*
 * Copy a queued message payload to user space for ipa3_read(), in the
 * stock layout when uapi_stock is on. Returns 0 or -EFAULT.
 */
int ipa3_stock_copy_msg_to_user(char __user *dst,
	const struct ipa_msg_meta *meta, const void *payload);

/* same for IPA_IOC_PULL_MSG, in place on the kernel copy of @len bytes */
void ipa3_stock_msg_fixup(const struct ipa_msg_meta *meta, void *payload,
	size_t len);

/* ipa.c: the driver part of IPA_IOC_GET_PHERIPHERAL_EP_INFO */
int ipa3_stock_get_ep_info(struct ipa_ioc_get_ep_info *ep_info, u8 *param);
#endif

#endif /* _IPA_UAPI_STOCK_H_ */
