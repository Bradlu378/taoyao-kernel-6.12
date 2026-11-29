// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * netlink interface
 *
 * Copyright (c) 2017 Goodix
 *
 * Kernel -> HAL events on NETLINK_TEST (25): a NLMSG_SPACE(MAX_MSGSIZE)
 * message whose first payload byte is the GF_NET_EVENT_* code. The HAL
 * announces its port id by sending any message first.
 */
#define pr_fmt(fmt)	"gf_netlink: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/types.h>
#include <linux/capability.h>
#include <linux/string.h>
#include <net/sock.h>
#include <net/netlink.h>

#include "gf_spi.h"

#define MAX_MSGSIZE 32

/* nlmsg_pid of the HAL's last message (a port id can be any u32) */
static u32 hal_portid;
static bool hal_registered;
static struct sock *nl_sk;

void gf_sendnlmsg(char *message)
{
	struct sk_buff *skb_1;
	struct nlmsghdr *nlh;
	int len = NLMSG_SPACE(MAX_MSGSIZE);
	size_t slen;
	u32 portid;
	int ret;

	/* nothing to send to until the HAL has said hello (stock: pid unset) */
	if (!message || !nl_sk || !smp_load_acquire(&hal_registered))
		return;

	portid = READ_ONCE(hal_portid);
	if (!portid)
		return;

	skb_1 = alloc_skb(len, GFP_KERNEL);
	if (!skb_1) {
		pr_err("alloc_skb error\n");
		return;
	}

	nlh = nlmsg_put(skb_1, 0, 0, 0, MAX_MSGSIZE, 0);
	if (!nlh) {
		kfree_skb(skb_1);
		return;
	}

	NETLINK_CB(skb_1).portid = 0;
	NETLINK_CB(skb_1).dst_group = 0;

	/* the whole payload is sent: no stale heap bytes after the string */
	slen = strnlen(message, MAX_MSGSIZE - 1);
	memset(NLMSG_DATA(nlh), 0, MAX_MSGSIZE);
	memcpy(NLMSG_DATA(nlh), message, slen);

	/* netlink_unicast() consumes the skb in every case */
	ret = netlink_unicast(nl_sk, skb_1, portid, MSG_DONTWAIT);
	if (ret < 0)
		pr_err("send msg from kernel to usespace failed ret %d\n", ret);
}

static void gf_nl_data_ready(struct sk_buff *skb)
{
	u32 portid;

	if (!netlink_capable(skb, CAP_NET_ADMIN))
		return;

	if (skb->len >= NLMSG_HDRLEN) {
		portid = NETLINK_CB(skb).portid ?
			 NETLINK_CB(skb).portid : nlmsg_hdr(skb)->nlmsg_pid;
		WRITE_ONCE(hal_portid, portid);
		smp_store_release(&hal_registered, true);
	}
}

int gf_netlink_init(void)
{
	struct netlink_kernel_cfg netlink_cfg = {
		.groups = 0,
		.flags = 0,
		.input = gf_nl_data_ready,
	};

	nl_sk = netlink_kernel_create(&init_net, NETLINK_TEST, &netlink_cfg);
	if (!nl_sk) {
		pr_err("create netlink socket error\n");
		return -ENOMEM;
	}

	return 0;
}

void gf_netlink_exit(void)
{
	if (nl_sk) {
		netlink_kernel_release(nl_sk);
		nl_sk = NULL;
	}

	pr_info("self module exited\n");
}
