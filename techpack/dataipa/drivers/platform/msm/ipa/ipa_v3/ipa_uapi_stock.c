// SPDX-License-Identifier: GPL-2.0-only
/*
 * Stock SM7325 vendor IPA UAPI translation layer (/dev/ipa).
 *
 * Translates between the stock vendor 5.4 IPA ioctl/message record layout and
 * the native driver structures when uapi_stock=1, or auto-detects the active
 * userspace ipacm ABI at runtime when uapi_stock=-1 (default).
 */
#include <linux/compat.h>
#include <linux/moduleparam.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include "ipa_i.h"
#include "ipahal_fltrt.h"
#include "ipa_uapi_stock.h"
#include "ipa_uapi_stock_xlat.h"

static int uapi_stock = -1;
module_param(uapi_stock, int, 0444);

bool ipa3_is_uapi_stock(void)
{
	return READ_ONCE(uapi_stock) > 0;
}
MODULE_PARM_DESC(uapi_stock,
	"IPA UAPI layout: -1 = auto-detect (default), 0 = native CLO/AOSP, 1 = stock vendor");

IPA_STOCK_ASSERT(IPA_IOC_GET_PHERIPHERAL_EP_INFO_STOCK == 0xc018cf52);
IPA_STOCK_ASSERT(IPA_IOC_GET_PHERIPHERAL_EP_INFO == 0xc020cf52);
IPA_STOCK_ASSERT(IPA_STOCK_SZ_GET_EP_INFO ==
	_IOC_SIZE(IPA_IOC_GET_PHERIPHERAL_EP_INFO_STOCK));

/*
 * Commands with a header and an array of records behind it. The header is
 * the same in both layouts; the record count is a __u8 (rules, proc ctxs)
 * or a __u32 limited to IPA_NUM_PROPS_MAX (interface properties), so no
 * size below can overflow.
 */
struct ipa_stock_arr_ioc {
	unsigned int cmd;
	u16 hdr_size;
	u16 cnt_ofs;
	u8 cnt_size;
	u8 rec;		/* enum ipa_stock_rec */
	bool out_only;	/* the records are written by the driver only */
	u32 cnt_max;	/* larger counts get -EFAULT, as natively */
	int err;	/* result when the driver refuses the request */
};

/* cmd, header type, count, array, record, max count, output only, error */
#define IPA_STOCK_ARR_IOCTLS(X)						\
	X(IPA_IOC_ADD_RT_RULE, ipa_ioc_add_rt_rule, num_rules, rules,	\
		RT_RULE_ADD, U8_MAX, false, -EFAULT)			\
	X(IPA_IOC_ADD_RT_RULE_EXT, ipa_ioc_add_rt_rule_ext, num_rules,	\
		rules, RT_RULE_ADD_EXT, U8_MAX, false, -EFAULT)		\
	X(IPA_IOC_ADD_RT_RULE_AFTER, ipa_ioc_add_rt_rule_after,	\
		num_rules, rules, RT_RULE_ADD, U8_MAX, false, -EFAULT)	\
	X(IPA_IOC_MDFY_RT_RULE, ipa_ioc_mdfy_rt_rule, num_rules, rules, \
		RT_RULE_MDFY, U8_MAX, false, -EFAULT)			\
	X(IPA_IOC_ADD_FLT_RULE, ipa_ioc_add_flt_rule, num_rules, rules, \
		FLT_RULE_ADD, U8_MAX, false, -EFAULT)			\
	X(IPA_IOC_ADD_FLT_RULE_AFTER, ipa_ioc_add_flt_rule_after,	\
		num_rules, rules, FLT_RULE_ADD, U8_MAX, false, -EFAULT)	\
	X(IPA_IOC_MDFY_FLT_RULE, ipa_ioc_mdfy_flt_rule, num_rules,	\
		rules, FLT_RULE_MDFY, U8_MAX, false, -EFAULT)		\
	X(IPA_IOC_ADD_HDR_PROC_CTX, ipa_ioc_add_hdr_proc_ctx,		\
		num_proc_ctxs, proc_ctx, HDR_PROC_CTX_ADD, U8_MAX, false, \
		-EFAULT)						\
	X(IPA_IOC_QUERY_INTF_TX_PROPS, ipa_ioc_query_intf_tx_props,	\
		num_tx_props, tx, TX_INTF_PROP, IPA_NUM_PROPS_MAX, true, -1) \
	X(IPA_IOC_QUERY_INTF_RX_PROPS, ipa_ioc_query_intf_rx_props,	\
		num_rx_props, rx, RX_INTF_PROP, IPA_NUM_PROPS_MAX, true, -1)

#define IPA_STOCK_X_ARR(c, h, cnt, arr, r, max, out, e) {		\
	.cmd = (c),							\
	.hdr_size = sizeof(struct h),					\
	.cnt_ofs = offsetof(struct h, cnt),				\
	.cnt_size = sizeof_field(struct h, cnt),			\
	.rec = IPA_STOCK_##r,						\
	.out_only = (out),						\
	.cnt_max = (max),						\
	.err = (e),							\
},
static const struct ipa_stock_arr_ioc ipa_stock_arr_ioctls[] = {
	IPA_STOCK_ARR_IOCTLS(IPA_STOCK_X_ARR)
};
#undef IPA_STOCK_X_ARR

#define IPA_STOCK_X_ARR_CHECK(c, h, cnt, arr, r, max, out, e)		\
	IPA_STOCK_ASSERT(offsetof(struct h, arr) == sizeof(struct h));	\
	IPA_STOCK_ASSERT(__builtin_types_compatible_p(			\
		__typeof__(((struct h *)0)->arr[0]), ipa_stock_nat_##r)); \
	IPA_STOCK_ASSERT(sizeof_field(struct h, cnt) == 1 ||		\
		(sizeof_field(struct h, cnt) == 4 && (max) <= U8_MAX));
IPA_STOCK_ARR_IOCTLS(IPA_STOCK_X_ARR_CHECK)
#undef IPA_STOCK_X_ARR_CHECK

static int ipa3_stock_arr_call(unsigned int cmd, void *p)
{
	switch (cmd) {
	case IPA_IOC_ADD_RT_RULE:
		return ipa3_add_rt_rule_usr(p, true);
	case IPA_IOC_ADD_RT_RULE_EXT:
		return ipa3_add_rt_rule_ext(p);
	case IPA_IOC_ADD_RT_RULE_AFTER:
		return ipa3_add_rt_rule_after(p);
	case IPA_IOC_MDFY_RT_RULE:
		return ipa3_mdfy_rt_rule(p);
	case IPA_IOC_ADD_FLT_RULE:
		return ipa3_add_flt_rule_usr(p, true);
	case IPA_IOC_ADD_FLT_RULE_AFTER:
		return ipa3_add_flt_rule_after(p);
	case IPA_IOC_MDFY_FLT_RULE:
		return ipa3_mdfy_flt_rule(p);
	case IPA_IOC_ADD_HDR_PROC_CTX:
		return ipa3_add_hdr_proc_ctx(p, true);
	case IPA_IOC_QUERY_INTF_TX_PROPS:
		return ipa3_query_intf_tx_props(p);
	case IPA_IOC_QUERY_INTF_RX_PROPS:
		return ipa3_query_intf_rx_props(p);
	}
	return -ENOTTY;
}

union ipa_stock_arr_hdr {
#define IPA_STOCK_X_ARR_HDR(c, h, cnt, arr, r, max, out, e) struct h h;
	IPA_STOCK_ARR_IOCTLS(IPA_STOCK_X_ARR_HDR)
#undef IPA_STOCK_X_ARR_HDR
};

static long ipa3_stock_arr(const struct ipa_stock_arr_ioc *d,
	unsigned long arg)
{
	const struct ipa_stock_map *m = &ipa_stock_maps[d->rec];
	void __user *uarg = (void __user *)arg;
	union ipa_stock_arr_hdr hdr;
	const u8 *h = (const u8 *)&hdr;
	size_t n, st_len, nat_len;
	u8 *st = NULL, *nat = NULL;
	u32 cnt32;
	long ret = 0;

	/* the header is read once; the driver gets this copy */
	if (copy_from_user(&hdr, uarg, d->hdr_size))
		return -EFAULT;
	if (d->cnt_size == 1) {
		n = h[d->cnt_ofs];
	} else {
		memcpy(&cnt32, h + d->cnt_ofs, sizeof(cnt32));
		n = cnt32;
	}
	if (!n && d->cmd != IPA_IOC_QUERY_INTF_TX_PROPS &&
	    d->cmd != IPA_IOC_QUERY_INTF_RX_PROPS)
		return -EINVAL;
	if (n > d->cnt_max) {
		IPAERR_RL("stock layout: %zu records, max %u\n", n,
			d->cnt_max);
		return -EFAULT;
	}

	st_len = n * m->st_size;
	nat_len = d->hdr_size + n * m->nat_size;
	if (st_len) {
		st = kvmalloc(st_len, GFP_KERNEL);
		if (!st)
			return -ENOMEM;
	}
	nat = kvzalloc(nat_len, GFP_KERNEL);
	if (!nat) {
		ret = -ENOMEM;
		goto out;
	}
	if (st_len && copy_from_user(st, uarg + d->hdr_size, st_len)) {
		ret = -EFAULT;
		goto out;
	}
	memcpy(nat, h, d->hdr_size);
	if (n)
		ipa_stock_array_in(d->rec, nat + d->hdr_size, m->nat_size, st, n);

	if (ipa3_stock_arr_call(d->cmd, nat)) {
		ret = d->err;
		goto out;
	}

	if (n) {
		if (d->out_only)
			memset(st, 0, st_len);
		ipa_stock_array_out(d->rec, st, nat + d->hdr_size, m->nat_size, n);
	}
	if (copy_to_user(uarg, nat, d->hdr_size) ||
	    (st_len && copy_to_user(uarg + d->hdr_size, st, st_len)))
		ret = -EFAULT;
out:
	kvfree(st);
	kvfree(nat);
	return ret;
}

/*
 * The *_V2 rule commands: a fixed header with the record size and a user
 * pointer to the records. The driver works on its internal records
 * (struct ipa_*_rule_*_i), of which the native user record is the start
 * (asserted below); as in ipa3_ioctl_*_v2(), the members only the internal
 * record has are left 0.
 */
union ipa_stock_v2_hdr {
	struct ipa_ioc_add_rt_rule_v2 add_rt;
	struct ipa_ioc_add_rt_rule_ext_v2 add_rt_ext;
	struct ipa_ioc_add_rt_rule_after_v2 add_rt_after;
	struct ipa_ioc_mdfy_rt_rule_v2 mdfy_rt;
	struct ipa_ioc_add_flt_rule_v2 add_flt;
	struct ipa_ioc_add_flt_rule_after_v2 add_flt_after;
	struct ipa_ioc_mdfy_flt_rule_v2 mdfy_flt;
};

struct ipa_stock_v2_ioc {
	unsigned int cmd;
	u16 hdr_size;
	u16 cnt_ofs;	/* __u8 num_rules */
	u16 esz_ofs;	/* __u32 size of one user record */
	u16 rules_ofs;	/* __u64 user pointer to the records */
	u16 i_size;	/* internal record */
	u16 rule_ofs;	/* its struct ipa_rt_rule_i / ipa_flt_rule_i */
	u8 rec;
	bool flt;
};

/* cmd, header type, size member, record, internal record, filter rule */
#define IPA_STOCK_V2_IOCTLS(X)						\
	X(IPA_IOC_ADD_RT_RULE_V2, ipa_ioc_add_rt_rule_v2, rule_add_size, \
		RT_RULE_ADD_V2, ipa_rt_rule_add_i, false)		\
	X(IPA_IOC_ADD_RT_RULE_EXT_V2, ipa_ioc_add_rt_rule_ext_v2,	\
		rule_add_ext_size, RT_RULE_ADD_EXT_V2,			\
		ipa_rt_rule_add_ext_i, false)				\
	X(IPA_IOC_ADD_RT_RULE_AFTER_V2, ipa_ioc_add_rt_rule_after_v2,	\
		rule_add_size, RT_RULE_ADD_V2, ipa_rt_rule_add_i, false) \
	X(IPA_IOC_MDFY_RT_RULE_V2, ipa_ioc_mdfy_rt_rule_v2,		\
		rule_mdfy_size, RT_RULE_MDFY_V2, ipa_rt_rule_mdfy_i, false) \
	X(IPA_IOC_ADD_FLT_RULE_V2, ipa_ioc_add_flt_rule_v2,		\
		flt_rule_size, FLT_RULE_ADD_V2, ipa_flt_rule_add_i, true) \
	X(IPA_IOC_ADD_FLT_RULE_AFTER_V2, ipa_ioc_add_flt_rule_after_v2,	\
		flt_rule_size, FLT_RULE_ADD_V2, ipa_flt_rule_add_i, true) \
	X(IPA_IOC_MDFY_FLT_RULE_V2, ipa_ioc_mdfy_flt_rule_v2,		\
		rule_mdfy_size, FLT_RULE_MDFY_V2, ipa_flt_rule_mdfy_i, true)

#define IPA_STOCK_X_V2(c, h, esz, r, it, f) {				\
	.cmd = (c),							\
	.hdr_size = sizeof(struct h),					\
	.cnt_ofs = offsetof(struct h, num_rules),			\
	.esz_ofs = offsetof(struct h, esz),				\
	.rules_ofs = offsetof(struct h, rules),				\
	.i_size = sizeof(struct it),					\
	.rule_ofs = offsetof(struct it, rule),				\
	.rec = IPA_STOCK_##r,						\
	.flt = (f),							\
},
static const struct ipa_stock_v2_ioc ipa_stock_v2_ioctls[] = {
	IPA_STOCK_V2_IOCTLS(IPA_STOCK_X_V2)
};
#undef IPA_STOCK_X_V2

#define IPA_STOCK_X_V2_CHECK(c, h, esz, r, it, f)			\
	IPA_STOCK_ASSERT(sizeof_field(struct h, num_rules) == 1);	\
	IPA_STOCK_ASSERT(sizeof_field(struct h, esz) == 4);		\
	IPA_STOCK_ASSERT(sizeof_field(struct h, rules) == 8);		\
	IPA_STOCK_ASSERT(sizeof(ipa_stock_nat_##r) <= sizeof(struct it)); \
	IPA_STOCK_ASSERT(offsetof(ipa_stock_nat_##r, rule) ==		\
		offsetof(struct it, rule));				\
	IPA_STOCK_ASSERT(offsetof(ipa_stock_nat_##r, status) ==		\
		offsetof(struct it, status));				\
	IPA_STOCK_ASSERT(offsetofend(ipa_stock_nat_##r, rule) <=	\
		sizeof(ipa_stock_nat_##r));
IPA_STOCK_V2_IOCTLS(IPA_STOCK_X_V2_CHECK)
#undef IPA_STOCK_X_V2_CHECK

/* every member of the user rule is at its place in the internal rule */
#define IPA_STOCK_SAME(i, u, m)						\
	IPA_STOCK_ASSERT(offsetof(struct i, m) == offsetof(struct u, m) && \
		sizeof_field(struct i, m) == sizeof_field(struct u, m))
IPA_STOCK_SAME(ipa_rt_rule_i, ipa_rt_rule_v2, dst);
IPA_STOCK_SAME(ipa_rt_rule_i, ipa_rt_rule_v2, hdr_hdl);
IPA_STOCK_SAME(ipa_rt_rule_i, ipa_rt_rule_v2, hdr_proc_ctx_hdl);
IPA_STOCK_SAME(ipa_rt_rule_i, ipa_rt_rule_v2, attrib);
IPA_STOCK_SAME(ipa_rt_rule_i, ipa_rt_rule_v2, max_prio);
IPA_STOCK_SAME(ipa_rt_rule_i, ipa_rt_rule_v2, hashable);
IPA_STOCK_SAME(ipa_rt_rule_i, ipa_rt_rule_v2, retain_hdr);
IPA_STOCK_SAME(ipa_rt_rule_i, ipa_rt_rule_v2, coalesce);
IPA_STOCK_SAME(ipa_rt_rule_i, ipa_rt_rule_v2, enable_stats);
IPA_STOCK_SAME(ipa_rt_rule_i, ipa_rt_rule_v2, cnt_idx);
IPA_STOCK_SAME(ipa_rt_rule_i, ipa_rt_rule_v2, close_aggr_irq_mod);
IPA_STOCK_SAME(ipa_flt_rule_i, ipa_flt_rule_v2, retain_hdr);
IPA_STOCK_SAME(ipa_flt_rule_i, ipa_flt_rule_v2, to_uc);
IPA_STOCK_SAME(ipa_flt_rule_i, ipa_flt_rule_v2, action);
IPA_STOCK_SAME(ipa_flt_rule_i, ipa_flt_rule_v2, rt_tbl_hdl);
IPA_STOCK_SAME(ipa_flt_rule_i, ipa_flt_rule_v2, attrib);
IPA_STOCK_SAME(ipa_flt_rule_i, ipa_flt_rule_v2, eq_attrib);
IPA_STOCK_SAME(ipa_flt_rule_i, ipa_flt_rule_v2, rt_tbl_idx);
IPA_STOCK_SAME(ipa_flt_rule_i, ipa_flt_rule_v2, eq_attrib_type);
IPA_STOCK_SAME(ipa_flt_rule_i, ipa_flt_rule_v2, max_prio);
IPA_STOCK_SAME(ipa_flt_rule_i, ipa_flt_rule_v2, hashable);
IPA_STOCK_SAME(ipa_flt_rule_i, ipa_flt_rule_v2, rule_id);
IPA_STOCK_SAME(ipa_flt_rule_i, ipa_flt_rule_v2, set_metadata);
IPA_STOCK_SAME(ipa_flt_rule_i, ipa_flt_rule_v2, pdn_idx);
IPA_STOCK_SAME(ipa_flt_rule_i, ipa_flt_rule_v2, enable_stats);
IPA_STOCK_SAME(ipa_flt_rule_i, ipa_flt_rule_v2, cnt_idx);
IPA_STOCK_SAME(ipa_flt_rule_i, ipa_flt_rule_v2, close_aggr_irq_mod);
IPA_STOCK_SAME(ipa_rt_rule_add_i, ipa_rt_rule_add_v2, at_rear);
IPA_STOCK_SAME(ipa_rt_rule_add_i, ipa_rt_rule_add_v2, rt_rule_hdl);
IPA_STOCK_SAME(ipa_rt_rule_add_ext_i, ipa_rt_rule_add_ext_v2, at_rear);
IPA_STOCK_SAME(ipa_rt_rule_add_ext_i, ipa_rt_rule_add_ext_v2, rt_rule_hdl);
IPA_STOCK_SAME(ipa_rt_rule_add_ext_i, ipa_rt_rule_add_ext_v2, rule_id);
IPA_STOCK_SAME(ipa_rt_rule_mdfy_i, ipa_rt_rule_mdfy_v2, rt_rule_hdl);
IPA_STOCK_SAME(ipa_flt_rule_add_i, ipa_flt_rule_add_v2, at_rear);
IPA_STOCK_SAME(ipa_flt_rule_add_i, ipa_flt_rule_add_v2, flt_rule_hdl);
IPA_STOCK_SAME(ipa_flt_rule_mdfy_i, ipa_flt_rule_mdfy_v2, rule_hdl);
#undef IPA_STOCK_SAME

static int ipa3_stock_v2_call(unsigned int cmd, union ipa_stock_v2_hdr *h)
{
	switch (cmd) {
	case IPA_IOC_ADD_RT_RULE_V2:
		return ipa3_add_rt_rule_usr_v2(&h->add_rt, true);
	case IPA_IOC_ADD_RT_RULE_EXT_V2:
		return ipa3_add_rt_rule_ext_v2(&h->add_rt_ext, true);
	case IPA_IOC_ADD_RT_RULE_AFTER_V2:
		return ipa3_add_rt_rule_after_v2(&h->add_rt_after);
	case IPA_IOC_MDFY_RT_RULE_V2:
		return ipa3_mdfy_rt_rule_v2(&h->mdfy_rt);
	case IPA_IOC_ADD_FLT_RULE_V2:
		return ipa3_add_flt_rule_usr_v2(&h->add_flt, true);
	case IPA_IOC_ADD_FLT_RULE_AFTER_V2:
		return ipa3_add_flt_rule_after_v2(&h->add_flt_after);
	case IPA_IOC_MDFY_FLT_RULE_V2:
		return ipa3_mdfy_flt_rule_v2(&h->mdfy_flt);
	}
	return -ENOTTY;
}

static void ipa3_stock_v2_defaults(const struct ipa_stock_v2_ioc *d, u8 *k,
	size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		void *r = k + i * d->i_size + d->rule_ofs;

		if (d->flt) {
			struct ipa_flt_rule_i *f = r;

			f->ttl_update = 0;
			f->qos_class = 0;
		} else {
			struct ipa_rt_rule_i *t = r;

			t->ttl_update = 0;
			t->qos_class = 0;
			t->skip_ingress = 0;
		}
	}
}

static long ipa3_stock_v2(const struct ipa_stock_v2_ioc *d, unsigned long arg)
{
	const struct ipa_stock_map *m = &ipa_stock_maps[d->rec];
	union ipa_stock_v2_hdr hdr;
	u8 *h = (u8 *)&hdr;
	void __user *urules;
	size_t n, st_len;
	u8 *st = NULL, *k = NULL;
	u32 esz;
	u64 uptr, kp;
	long ret = 0;

	if (copy_from_user(&hdr, (const void __user *)arg, d->hdr_size)) {
		IPAERR_RL("copy_from_user fails\n");
		return -EFAULT;
	}
	n = h[d->cnt_ofs];
	if (!n)
		return -EINVAL;
	memcpy(&esz, h + d->esz_ofs, sizeof(esz));
	memcpy(&uptr, h + d->rules_ofs, sizeof(uptr));
	if (unlikely(esz != m->st_size)) {
		IPAERR_RL("unexpected rule size %u (stock layout: %u)\n",
			esz, m->st_size);
		return -EPERM;
	}
	if (unlikely(!uptr)) {
		IPAERR_RL("unexpected NULL rules\n");
		return -EPERM;
	}
	if (is_compat_task())
		urules = compat_ptr((compat_uptr_t)uptr);
	else
		urules = u64_to_user_ptr(uptr);

	st_len = n * m->st_size;
	st = kvmalloc(st_len, GFP_KERNEL);
	if (!st)
		return -EFAULT;	/* as memdup_user() in ipa3_ioctl_*_v2() */
	if (copy_from_user(st, urules, st_len)) {
		ret = -EFAULT;
		goto out;
	}
	k = kvcalloc(n, d->i_size, GFP_KERNEL);
	if (!k) {
		ret = -ENOMEM;
		goto out;
	}
	ipa_stock_array_in(d->rec, k, d->i_size, st, n);
	ipa3_stock_v2_defaults(d, k, n);

	kp = (u64)(uintptr_t)k;
	memcpy(h + d->rules_ofs, &kp, sizeof(kp));
	if (ipa3_stock_v2_call(d->cmd, &hdr)) {
		IPAERR_RL("stock layout: v2 rule ioctl %x fails\n", d->cmd);
		ret = -EPERM;
		goto out;
	}

	ipa_stock_array_out(d->rec, st, k, d->i_size, n);
	if (copy_to_user(urules, st, st_len)) {
		IPAERR_RL("copy_to_user fails\n");
		ret = -EFAULT;
	}
out:
	kvfree(k);
	kvfree(st);
	return ret;
}

static noinline_for_stack long ipa3_stock_generate_flt_eq(unsigned long arg)
{
	u8 st[IPA_STOCK_SZ_GENERATE_FLT_EQ];
	struct ipa_ioc_generate_flt_eq eq;

	if (copy_from_user(st, (const void __user *)arg, sizeof(st)))
		return -EFAULT;
	ipa_stock_rec_in(IPA_STOCK_GENERATE_FLT_EQ, &eq, st);
	if (ipahal_flt_generate_equation(eq.ip, &eq.attrib, &eq.eq_attrib))
		return -EFAULT;
	ipa_stock_rec_out(IPA_STOCK_GENERATE_FLT_EQ, st, &eq);
	if (copy_to_user((void __user *)arg, st, sizeof(st)))
		return -EFAULT;
	return 0;
}

static long ipa3_stock_get_vlan_mode(unsigned long arg)
{
	struct ipa_ioc_get_vlan_mode vlan_mode;
	bool is_vlan_mode;
	int iface, ret;

	if (copy_from_user(&vlan_mode, (const void __user *)arg,
		sizeof(vlan_mode)))
		return -EFAULT;
	iface = ipa_stock_vlan_iface_in(vlan_mode.iface);
	if (iface < 0) {
		IPAERR_RL("invalid stock iface %u\n", (u32)vlan_mode.iface);
		return -EINVAL;
	}
	ret = ipa_is_vlan_mode((enum ipa_vlan_ifaces)iface, &is_vlan_mode);
	if (ret)
		return ret;
	/* iface stays the caller's stock value */
	vlan_mode.is_vlan_mode = is_vlan_mode;
	if (copy_to_user((void __user *)arg, &vlan_mode, sizeof(vlan_mode)))
		return -EFAULT;
	return 0;
}

static long ipa3_stock_ep_info(unsigned long arg)
{
	u8 st[IPA_STOCK_SZ_GET_EP_INFO];
	struct ipa_ioc_get_ep_info ep_info;
	void __user *uinfo;
	u8 *param;
	long ret = 0;

	if (copy_from_user(st, (const void __user *)arg, sizeof(st))) {
		IPAERR_RL("copy_from_user fails\n");
		return -EFAULT;
	}
	ipa_stock_rec_in(IPA_STOCK_GET_EP_INFO, &ep_info, st);
	if (ep_info.max_ep_pairs != QUERY_MAX_EP_PAIRS) {
		IPAERR_RL("unexpected max_ep_pairs %d\n",
			ep_info.max_ep_pairs);
		return -EFAULT;
	}
	if (ep_info.ep_pair_size !=
		(QUERY_MAX_EP_PAIRS * sizeof(struct ipa_ep_pair_info))) {
		IPAERR_RL("unexpected ep_pair_size %u\n",
			ep_info.ep_pair_size);
		return -EFAULT;
	}
	if (unlikely(!ep_info.info)) {
		IPAERR_RL("unexpected NULL info\n");
		return -EFAULT;
	}
	param = kzalloc(ep_info.ep_pair_size, GFP_KERNEL);
	if (!param)
		return -ENOMEM;
	if (ipa3_stock_get_ep_info(&ep_info, param) < 0) {
		IPAERR("ipa3_get_ep_info failed\n");
		ret = -EFAULT;
		goto out;
	}
	if (is_compat_task())
		uinfo = compat_ptr((compat_uptr_t)ep_info.info);
	else
		uinfo = u64_to_user_ptr(ep_info.info);
	if (copy_to_user(uinfo, param, ep_info.ep_pair_size)) {
		IPAERR_RL("copy_to_user fails\n");
		ret = -EFAULT;
		goto out;
	}
	ipa_stock_rec_out(IPA_STOCK_GET_EP_INFO, st, &ep_info);
	if (copy_to_user((void __user *)arg, st, sizeof(st))) {
		IPAERR_RL("copy_to_user fails\n");
		ret = -EFAULT;
	}
out:
	kfree(param);
	return ret;
}

bool ipa3_stock_ioctl(unsigned int cmd, unsigned long arg, long *retval)
{
	int mode = READ_ONCE(uapi_stock);
	size_t i;

	if (mode == 0)
		return false;

	if (mode < 0) {
		if (cmd == IPA_IOC_GET_PHERIPHERAL_EP_INFO_STOCK) {
			WRITE_ONCE(uapi_stock, 1);
			pr_info_once("ipa: latched stock vendor IPA UAPI layout (uapi_stock=1)\n");
			mode = 1;
		} else if (cmd == IPA_IOC_GET_PHERIPHERAL_EP_INFO) {
			WRITE_ONCE(uapi_stock, 0);
			pr_info_once("ipa: latched native IPA UAPI layout (uapi_stock=0)\n");
			return false;
		} else {
			for (i = 0; i < ARRAY_SIZE(ipa_stock_v2_ioctls); i++) {
				u32 esz = 0;

				if (ipa_stock_v2_ioctls[i].cmd != cmd)
					continue;
				if (copy_from_user(&esz,
				    (const u8 __user *)arg +
				    ipa_stock_v2_ioctls[i].esz_ofs,
				    sizeof(esz)))
					return false;
				if (esz == ipa_stock_maps[ipa_stock_v2_ioctls[i].rec].st_size) {
					WRITE_ONCE(uapi_stock, 1);
					pr_info_once("ipa: latched stock vendor IPA UAPI layout (uapi_stock=1)\n");
					mode = 1;
				} else {
					WRITE_ONCE(uapi_stock, 0);
					pr_info_once("ipa: latched native IPA UAPI layout (uapi_stock=0)\n");
					return false;
				}
				break;
			}
			if (mode < 0)
				return false;
		}
	} else {
		pr_info_once("ipa: using stock vendor IPA UAPI translation\n");
	}

	for (i = 0; i < ARRAY_SIZE(ipa_stock_arr_ioctls); i++) {
		if (ipa_stock_arr_ioctls[i].cmd == cmd) {
			*retval = ipa3_stock_arr(&ipa_stock_arr_ioctls[i], arg);
			return true;
		}
	}
	for (i = 0; i < ARRAY_SIZE(ipa_stock_v2_ioctls); i++) {
		if (ipa_stock_v2_ioctls[i].cmd == cmd) {
			*retval = ipa3_stock_v2(&ipa_stock_v2_ioctls[i], arg);
			return true;
		}
	}
	switch (cmd) {
	case IPA_IOC_GENERATE_FLT_EQ:
		*retval = ipa3_stock_generate_flt_eq(arg);
		return true;
	case IPA_IOC_GET_VLAN_MODE:
		*retval = ipa3_stock_get_vlan_mode(arg);
		return true;
	case IPA_IOC_GET_PHERIPHERAL_EP_INFO_STOCK:
		*retval = ipa3_stock_ep_info(arg);
		return true;
	}
	return false;
}

size_t ipa3_stock_msg_len(const struct ipa_msg_meta *meta)
{
	if (ipa3_is_uapi_stock() && ipa_stock_is_wlan_msg(meta))
		return IPA_STOCK_SZ_WLAN_MSG;
	return meta->msg_len;
}

int ipa3_stock_copy_msg_to_user(char __user *dst,
	const struct ipa_msg_meta *meta, const void *payload)
{
	const size_t ofs = IPA_STOCK_WLAN_MSG_EX_ATTRIBS;
	const size_t esz = sizeof(struct ipa_wlan_hdr_attrib_val);
	const u8 *src = payload;
	size_t len = meta->msg_len, done = 0, n, i;
	u8 st[IPA_STOCK_WLAN_ATTRIB_SIZE];

	if (ipa3_is_uapi_stock() && ipa_stock_is_wlan_msg(meta)) {
		u8 st_wlan[IPA_STOCK_SZ_WLAN_MSG];

		memset(st_wlan, 0, sizeof(st_wlan));
		ipa_stock_rec_out(IPA_STOCK_WLAN_MSG, st_wlan, payload);
		if (copy_to_user(dst, st_wlan, sizeof(st_wlan)))
			return -EFAULT;
		return 0;
	}

	if (ipa3_is_uapi_stock() && meta->msg_type == WLAN_CLIENT_CONNECT_EX) {
		n = ipa_stock_wlan_msg_ex_attribs(payload, len);
		if (n) {
			if (copy_to_user(dst, src, ofs))
				return -EFAULT;
			for (i = 0; i < n; i++) {
				ipa_stock_wlan_attrib_out(st,
					src + ofs + i * esz);
				if (copy_to_user(dst + ofs + i * esz, st,
					sizeof(st)))
					return -EFAULT;
			}
			done = ofs + n * esz;
		}
	}
	if (copy_to_user(dst + done, src + done, len - done))
		return -EFAULT;
	return 0;
}

void ipa3_stock_msg_fixup(const struct ipa_msg_meta *meta, void *payload,
	size_t len)
{
	if (READ_ONCE(uapi_stock) <= 0)
		return;

	if (ipa_stock_is_wlan_msg(meta) && len >= IPA_STOCK_SZ_WLAN_MSG) {
		u8 st_wlan[IPA_STOCK_SZ_WLAN_MSG];

		memset(st_wlan, 0, sizeof(st_wlan));
		ipa_stock_rec_out(IPA_STOCK_WLAN_MSG, st_wlan, payload);
		memcpy(payload, st_wlan, sizeof(st_wlan));
		if (len > sizeof(st_wlan))
			memset((u8 *)payload + sizeof(st_wlan), 0,
			       len - sizeof(st_wlan));
		return;
	}

	if (meta->msg_type == WLAN_CLIENT_CONNECT_EX)
		ipa_stock_wlan_msg_ex_out(payload, min_t(size_t, len,
			meta->msg_len));
}
