/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Byte-offset translation tables between Xiaomi factory IPAv3 UAPI structs
 * and standard SM7325 msm-5.4 IPAv3 UAPI structs:
 *  - struct ipa_rule_attrib: the stock one ends with __u32 padding2 where the
 *    native one has the 16-byte fld_val_eq (152 vs 164 bytes), so every
 *    record holding one is 12 bytes shorter and its members after the
 *    attrib sit 12 bytes lower;
 *  - struct ipa_hdr_proc_ctx_add: the stock one stops before
 *    generic_params_v2 (48 vs 68 bytes);
 *  - struct ipa_ioc_get_ep_info: the stock one stops before teth_prot
 *    (24 vs 32 bytes, and so a different ioctl number);
 *  - struct ipa_wlan_hdr_attrib_val: the stock union u has no __u16 member,
 *    so it sits at offset 5 instead of 6;
 *  - enum ipa_vlan_ifaces: stock ETH, RNDIS, ECM are 0, 1, 2.
 * The stock sizes below are the values of the Xiaomi headers, the same on
 * arm64 and arm; each is checked here against the native layout and, in the
 * host unit test, against the stock header itself.
 *
 * Layout code only (memcpy, memset, offsetof): the host unit test compiles
 * this file unchanged. The includer provides <linux/msm_ipa.h>, the string
 * functions and size_t.
 */
#ifndef _IPA_UAPI_STOCK_XLAT_H_
#define _IPA_UAPI_STOCK_XLAT_H_

#define IPA_STOCK_ASSERT(e) _Static_assert(e, #e)

/*
 * One record in both layouts. Bytes [0, head) are the same; the stock bytes
 * [st_tail, st_tail + tail_len) are the native bytes [nat_tail, nat_tail +
 * tail_len). Native bytes outside these two runs exist only natively and are
 * zero on the way in. Stock bytes outside them exist only in the stock
 * layout (padding) and keep their value on the way out.
 */
struct ipa_stock_map {
	__u16 st_size;
	__u16 nat_size;
	__u16 head;
	__u16 st_tail;
	__u16 nat_tail;
	__u16 tail_len;
};

/* struct ipa_rule_attrib: the first 148 bytes are the same */
#define IPA_STOCK_ATTRIB_HEAD	offsetof(struct ipa_rule_attrib, fld_val_eq)
/* the stock attrib ends there with __u32 padding2 */
#define IPA_STOCK_ATTRIB_SIZE	(IPA_STOCK_ATTRIB_HEAD + sizeof(__u32))
#define IPA_STOCK_ATTRIB_GROWTH	\
	(sizeof(struct ipa_rule_attrib) - IPA_STOCK_ATTRIB_SIZE)
IPA_STOCK_ASSERT(IPA_STOCK_ATTRIB_HEAD == 148);
IPA_STOCK_ASSERT(sizeof(struct ipa_rule_attrib) == 164);
IPA_STOCK_ASSERT(IPA_STOCK_ATTRIB_GROWTH == 12);

/* records holding a struct ipa_rule_attrib: id, type, attrib member, stock size */
#define IPA_STOCK_ATTRIB_RECORDS(X)					\
	X(RT_RULE_ADD,		ipa_rt_rule_add,	rule.attrib,	180) \
	X(RT_RULE_ADD_EXT,	ipa_rt_rule_add_ext,	rule.attrib,	184) \
	X(RT_RULE_MDFY,		ipa_rt_rule_mdfy,	rule.attrib,	176) \
	X(FLT_RULE_ADD,		ipa_flt_rule_add,	rule.attrib,	372) \
	X(FLT_RULE_MDFY,	ipa_flt_rule_mdfy,	rule.attrib,	368) \
	X(RT_RULE_ADD_V2,	ipa_rt_rule_add_v2,	rule.attrib,	184) \
	X(RT_RULE_ADD_EXT_V2,	ipa_rt_rule_add_ext_v2,	rule.attrib,	188) \
	X(RT_RULE_MDFY_V2,	ipa_rt_rule_mdfy_v2,	rule.attrib,	180) \
	X(FLT_RULE_ADD_V2,	ipa_flt_rule_add_v2,	rule.attrib,	376) \
	X(FLT_RULE_MDFY_V2,	ipa_flt_rule_mdfy_v2,	rule.attrib,	372) \
	X(GENERATE_FLT_EQ,	ipa_ioc_generate_flt_eq, attrib,	340) \
	X(TX_INTF_PROP,		ipa_ioc_tx_intf_prop,	attrib,		200) \
	X(RX_INTF_PROP,		ipa_ioc_rx_intf_prop,	attrib,		164)

/*
 * records whose stock form is the start of the native one: id, type, first
 * member the stock record lacks, stock size
 */
#define IPA_STOCK_PREFIX_RECORDS(X)					\
	X(HDR_PROC_CTX_ADD,	ipa_hdr_proc_ctx_add,	generic_params_v2, 48) \
	X(GET_EP_INFO,		ipa_ioc_get_ep_info,	teth_prot,	24) \
	X(WLAN_MSG,		ipa_wlan_msg,		if_index,	38)

/* the stock struct ipa_wlan_hdr_attrib_val */
#define IPA_STOCK_WLAN_ATTRIB_U		5
#define IPA_STOCK_WLAN_ATTRIB_SIZE	12

#define IPA_STOCK_X_ID(id, type, m, sz) IPA_STOCK_##id,
enum ipa_stock_rec {
	IPA_STOCK_ATTRIB_RECORDS(IPA_STOCK_X_ID)
	IPA_STOCK_PREFIX_RECORDS(IPA_STOCK_X_ID)
	IPA_STOCK_WLAN_HDR_ATTRIB,
	IPA_STOCK_REC_NUM
};
#undef IPA_STOCK_X_ID

/* stock sizes as constants (IPA_STOCK_SZ_<id>) */
#define IPA_STOCK_X_SZ(id, type, m, sz) IPA_STOCK_SZ_##id = (sz),
enum {
	IPA_STOCK_ATTRIB_RECORDS(IPA_STOCK_X_SZ)
	IPA_STOCK_PREFIX_RECORDS(IPA_STOCK_X_SZ)
	IPA_STOCK_SZ_WLAN_HDR_ATTRIB = IPA_STOCK_WLAN_ATTRIB_SIZE
};
#undef IPA_STOCK_X_SZ

/* native type of each record (ipa_stock_nat_<id>) */
#define IPA_STOCK_X_TYPE(id, type, m, sz) typedef struct type ipa_stock_nat_##id;
IPA_STOCK_ATTRIB_RECORDS(IPA_STOCK_X_TYPE)
IPA_STOCK_PREFIX_RECORDS(IPA_STOCK_X_TYPE)
#undef IPA_STOCK_X_TYPE
typedef struct ipa_wlan_hdr_attrib_val ipa_stock_nat_WLAN_HDR_ATTRIB;

#define IPA_STOCK_X_CHECK_ATTRIB(id, type, m, sz)			\
	IPA_STOCK_ASSERT(__builtin_types_compatible_p(			\
		__typeof__(((struct type *)0)->m), struct ipa_rule_attrib)); \
	IPA_STOCK_ASSERT((sz) + IPA_STOCK_ATTRIB_GROWTH == sizeof(struct type));
IPA_STOCK_ATTRIB_RECORDS(IPA_STOCK_X_CHECK_ATTRIB)
#undef IPA_STOCK_X_CHECK_ATTRIB

#define IPA_STOCK_X_CHECK_PREFIX(id, type, m, sz)			\
	IPA_STOCK_ASSERT(offsetof(struct type, m) == (sz));
IPA_STOCK_PREFIX_RECORDS(IPA_STOCK_X_CHECK_PREFIX)
#undef IPA_STOCK_X_CHECK_PREFIX

IPA_STOCK_ASSERT(offsetof(struct ipa_wlan_hdr_attrib_val, offset) ==
	IPA_STOCK_WLAN_ATTRIB_U - 1);
IPA_STOCK_ASSERT(offsetof(struct ipa_wlan_hdr_attrib_val, u) ==
	IPA_STOCK_WLAN_ATTRIB_U + 1);
IPA_STOCK_ASSERT(sizeof(((struct ipa_wlan_hdr_attrib_val *)0)->u) == 6);
IPA_STOCK_ASSERT(sizeof(struct ipa_wlan_hdr_attrib_val) ==
	IPA_STOCK_WLAN_ATTRIB_SIZE);

#define IPA_STOCK_X_MAP_ATTRIB(id, type, m, sz)				\
	[IPA_STOCK_##id] = {						\
		.st_size = (sz),					\
		.nat_size = sizeof(struct type),			\
		.head = offsetof(struct type, m) + IPA_STOCK_ATTRIB_HEAD, \
		.st_tail = offsetof(struct type, m) + IPA_STOCK_ATTRIB_SIZE, \
		.nat_tail = offsetof(struct type, m) +			\
			sizeof(struct ipa_rule_attrib),			\
		.tail_len = sizeof(struct type) - offsetof(struct type, m) - \
			sizeof(struct ipa_rule_attrib),			\
	},
#define IPA_STOCK_X_MAP_PREFIX(id, type, m, sz)				\
	[IPA_STOCK_##id] = {						\
		.st_size = (sz),					\
		.nat_size = sizeof(struct type),			\
		.head = (sz),						\
		.st_tail = (sz),					\
		.nat_tail = (sz),					\
		.tail_len = 0,						\
	},
static const struct ipa_stock_map ipa_stock_maps[IPA_STOCK_REC_NUM] = {
	IPA_STOCK_ATTRIB_RECORDS(IPA_STOCK_X_MAP_ATTRIB)
	IPA_STOCK_PREFIX_RECORDS(IPA_STOCK_X_MAP_PREFIX)
	[IPA_STOCK_WLAN_HDR_ATTRIB] = {
		.st_size = IPA_STOCK_WLAN_ATTRIB_SIZE,
		.nat_size = sizeof(struct ipa_wlan_hdr_attrib_val),
		.head = IPA_STOCK_WLAN_ATTRIB_U,
		.st_tail = IPA_STOCK_WLAN_ATTRIB_U,
		.nat_tail = offsetof(struct ipa_wlan_hdr_attrib_val, u),
		.tail_len = sizeof(((struct ipa_wlan_hdr_attrib_val *)0)->u),
	},
};
#undef IPA_STOCK_X_MAP_ATTRIB
#undef IPA_STOCK_X_MAP_PREFIX

/* stock record -> native record; all nat_size bytes of @nat are written */
static inline void ipa_stock_rec_in(enum ipa_stock_rec rec, void *nat,
	const void *st)
{
	const struct ipa_stock_map *m = &ipa_stock_maps[rec];

	memset(nat, 0, m->nat_size);
	memcpy(nat, st, m->head);
	memcpy((__u8 *)nat + m->nat_tail, (const __u8 *)st + m->st_tail,
		m->tail_len);
}

/* native record -> stock record; the stock-only bytes of @st are kept */
static inline void ipa_stock_rec_out(enum ipa_stock_rec rec, void *st,
	const void *nat)
{
	const struct ipa_stock_map *m = &ipa_stock_maps[rec];

	memcpy(st, nat, m->head);
	memcpy((__u8 *)st + m->st_tail, (const __u8 *)nat + m->nat_tail,
		m->tail_len);
}

/*
 * @n stock records, back to back, -> @n native records @nat_stride bytes
 * apart (nat_size, or the driver's larger internal record)
 */
static inline void ipa_stock_array_in(enum ipa_stock_rec rec, void *nat,
	size_t nat_stride, const void *st, size_t n)
{
	size_t st_size = ipa_stock_maps[rec].st_size;
	size_t i;

	for (i = 0; i < n; i++)
		ipa_stock_rec_in(rec, (__u8 *)nat + i * nat_stride,
			(const __u8 *)st + i * st_size);
}

static inline void ipa_stock_array_out(enum ipa_stock_rec rec, void *st,
	const void *nat, size_t nat_stride, size_t n)
{
	size_t st_size = ipa_stock_maps[rec].st_size;
	size_t i;

	for (i = 0; i < n; i++)
		ipa_stock_rec_out(rec, (__u8 *)st + i * st_size,
			(const __u8 *)nat + i * nat_stride);
}

/* enum ipa_vlan_ifaces: stock value -> native value, -1 if not stock */
#define IPA_STOCK_VLAN_IF_NUM 3
static inline int ipa_stock_vlan_iface_in(__u32 st)
{
	static const __u8 nat[IPA_STOCK_VLAN_IF_NUM] = {
		IPA_VLAN_IF_ETH, IPA_VLAN_IF_RNDIS, IPA_VLAN_IF_ECM
	};

	return st < IPA_STOCK_VLAN_IF_NUM ? nat[st] : -1;
}

/* native value -> stock value, -1 if the stock layout has no such iface */
static inline int ipa_stock_vlan_iface_out(__u32 nat)
{
	switch (nat) {
	case IPA_VLAN_IF_ETH:
		return 0;
	case IPA_VLAN_IF_RNDIS:
		return 1;
	case IPA_VLAN_IF_ECM:
		return 2;
	default:
		return -1;
	}
}

/*
 * WLAN_CLIENT_CONNECT_EX payload (struct ipa_wlan_msg_ex): how many of
 * num_of_attribs records lie inside its @len bytes
 */
#define IPA_STOCK_WLAN_MSG_EX_ATTRIBS offsetof(struct ipa_wlan_msg_ex, attribs)
static inline size_t ipa_stock_wlan_msg_ex_attribs(const void *payload,
	size_t len)
{
	const struct ipa_wlan_msg_ex *msg = payload;
	size_t n;

	if (len < IPA_STOCK_WLAN_MSG_EX_ATTRIBS)
		return 0;
	n = (len - IPA_STOCK_WLAN_MSG_EX_ATTRIBS) /
		sizeof(struct ipa_wlan_hdr_attrib_val);
	return n < msg->num_of_attribs ? n : msg->num_of_attribs;
}

/* one native attrib record -> stock record in @st (stock padding zeroed) */
static inline void ipa_stock_wlan_attrib_out(void *st, const void *nat)
{
	memset(st, 0, IPA_STOCK_WLAN_ATTRIB_SIZE);
	ipa_stock_rec_out(IPA_STOCK_WLAN_HDR_ATTRIB, st, nat);
}

/* translate a native WLAN_CLIENT_CONNECT_EX payload in place */
static inline void ipa_stock_wlan_msg_ex_out(void *payload, size_t len)
{
	size_t n = ipa_stock_wlan_msg_ex_attribs(payload, len);
	__u8 *a = (__u8 *)payload + IPA_STOCK_WLAN_MSG_EX_ATTRIBS;
	__u8 nat[sizeof(struct ipa_wlan_hdr_attrib_val)];
	size_t i;

	for (i = 0; i < n; i++, a += sizeof(nat)) {
		memcpy(nat, a, sizeof(nat));
		ipa_stock_wlan_attrib_out(a, nat);
	}
}

/* true when @meta carries a native 42-byte struct ipa_wlan_msg */
static inline int ipa_stock_is_wlan_msg(const struct ipa_msg_meta *meta)
{
	return meta->msg_type < IPA_WLAN_EVENT_MAX &&
	       meta->msg_type != WLAN_CLIENT_CONNECT_EX &&
	       meta->msg_len == sizeof(struct ipa_wlan_msg);
}

#endif /* _IPA_UAPI_STOCK_XLAT_H_ */
