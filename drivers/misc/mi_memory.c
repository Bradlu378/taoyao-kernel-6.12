// SPDX-License-Identifier: GPL-2.0
/*
 * Xiaomi mi_memory sysfs and /proc/mv interface for UFS and LPDDR telemetry:
 *
 *   /sys/devices/virtual/mi_memory/mi_memory_device/ufshcd0/
 *       dump_device_desc         UFS device descriptor fields
 *       dump_health_desc         UFS health descriptor summary
 *       dump_string_desc_serial  UTF-16BE hex serial number descriptor
 *       show_hba                 UFSHCD state and UIC error counters
 *       err_state                non-zero if controller/UIC errors occurred
 *       err_reason               latched controller/UIC error summary
 *   /sys/devices/virtual/mi_memory/mi_memory_device/ddr/
 *       ddr_size                 RAM capacity class in GB
 *       ddr_id                   SMEM LPDDR MR5 manufacturer ID
 *       ddr_vendor               LPDDR vendor name
 *   /proc/mv                     compact DDR and UFS hardware summary
 */

#define pr_fmt(fmt) "mi_memory: " fmt

#include <linux/bits.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/hwid.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/semaphore.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/qcom/smem.h>
#include <linux/spinlock.h>
#include <linux/stddef.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>
#include <scsi/scsi_host.h>
#include <ufs/ufs.h>
#include <ufs/ufshcd.h>

#define MI_UFS_COMPATIBLE	"qcom,ufshc"
/* one byte more than a descriptor can be, see dump_string_desc_serial */
#define MI_DESC_BUF_SIZE	(QUERY_DESC_MAX_SIZE + 1)

/* ---------------------------------------------------------------------- */
/* UFS host                                                               */

struct mi_ufs {
	struct device *dev;
	struct ufs_hba *hba;
};

/*
 * Find the bound UFS host controller. On success its device is referenced
 * and locked, so ufs_qcom can not be unbound while the hba is used.
 */
static int mi_ufs_get(struct mi_ufs *ufs)
{
	struct platform_device *pdev = NULL;
	struct device_node *np;

	for_each_compatible_node(np, NULL, MI_UFS_COMPATIBLE) {
		if (!of_device_is_available(np))
			continue;
		pdev = of_find_device_by_node(np);
		of_node_put(np);
		break;
	}
	if (!pdev)
		return -ENODEV;

	device_lock(&pdev->dev);
	ufs->hba = pdev->dev.driver ? dev_get_drvdata(&pdev->dev) : NULL;
	if (!ufs->hba) {
		device_unlock(&pdev->dev);
		put_device(&pdev->dev);
		return -ENODEV;
	}
	ufs->dev = &pdev->dev;
	return 0;
}

static void mi_ufs_put(struct mi_ufs *ufs)
{
	device_unlock(ufs->dev);
	put_device(ufs->dev);
}

/*
 * Read a whole descriptor into buf (at least QUERY_DESC_MAX_SIZE bytes),
 * as ufs_sysfs_read_desc_param() does: serialised with the error handler
 * by host_sem, with the UFS device runtime resumed.
 */
static int mi_ufs_read_desc(struct ufs_hba *hba, enum desc_idn idn,
			    u8 index, u8 *buf)
{
	int ret;

	down(&hba->host_sem);
	if (hba->shutting_down || !hba->ufs_device_wlun) {
		ret = -EBUSY;
		goto out;
	}
	ufshcd_rpm_get_sync(hba);
	ret = ufshcd_read_desc_param(hba, idn, index, 0, buf,
				     QUERY_DESC_MAX_SIZE);
	ufshcd_rpm_put_sync(hba);
out:
	up(&hba->host_sem);
	return ret;
}

/*
 * Read the descriptor of the bound UFS host; buf must hold
 * MI_DESC_BUF_SIZE bytes and is zeroed first.
 */
static int mi_read_desc(enum desc_idn idn, u8 index, u8 *buf)
{
	struct mi_ufs ufs;
	int ret;

	memset(buf, 0, MI_DESC_BUF_SIZE);
	ret = mi_ufs_get(&ufs);
	if (ret)
		return ret;
	ret = mi_ufs_read_desc(ufs.hba, idn, index, buf);
	mi_ufs_put(&ufs);
	return ret;
}

/*
 * ASCII copy of a string descriptor, at most max characters, as the stock
 * ufs_get_string_desc(..., ascii) gives it: UTF-16BE, non-printable
 * characters shown as spaces (like ufshcd_read_string_desc()).
 */
static void mi_string_desc_ascii(const u8 *sdesc, char *out, size_t max)
{
	size_t i, n = 0;

	if (sdesc[QUERY_DESC_LENGTH_OFFSET] > QUERY_DESC_HDR_SIZE)
		n = (sdesc[QUERY_DESC_LENGTH_OFFSET] - QUERY_DESC_HDR_SIZE) / 2;
	n = min(n, max);
	for (i = 0; i < n; i++) {
		u16 c = get_unaligned_be16(sdesc + QUERY_DESC_HDR_SIZE + 2 * i);

		if (!c)
			break;
		out[i] = (c >= 0x20 && c <= 0x7e) ? c : ' ';
	}
	out[i] = '\0';
}

/* ---------------------------------------------------------------------- */
/* ufshcd0                                                                */

struct mi_desc_field {
	const char *name;
	u8 offset;
	u8 size;
};

/* UFS 3.1 device descriptor field map */
static const struct mi_desc_field mi_device_desc_fields[] = {
	{ "bLength", 0x00, 1 },
	{ "bDescriptorType", 0x01, 1 },
	{ "bDevice", 0x02, 1 },
	{ "bDeviceClass", 0x03, 1 },
	{ "bDeviceSubClass", 0x04, 1 },
	{ "bProtocol", 0x05, 1 },
	{ "bNumberLU", 0x06, 1 },
	{ "bNumberWLU", 0x07, 1 },
	{ "bBootEnable", 0x08, 1 },
	{ "bDescrAccessEn", 0x09, 1 },
	{ "bInitPowerMode", 0x0a, 1 },
	{ "bHighPriorityLUN", 0x0b, 1 },
	{ "bSecureRemovalType", 0x0c, 1 },
	{ "bSecurityLU", 0x0d, 1 },
	{ "Reserved", 0x0e, 1 },
	{ "bInitActiveICCLevel", 0x0f, 1 },
	{ "wSpecVersion", 0x10, 2 },
	{ "wManufactureDate", 0x12, 2 },
	{ "iManufactureName", 0x14, 1 },
	{ "iProductName", 0x15, 1 },
	{ "iSerialNumber", 0x16, 1 },
	{ "iOemID", 0x17, 1 },
	{ "wManufactureID", 0x18, 2 },
	{ "bUD0BaseOffset", 0x1a, 1 },
	{ "bUDConfigPLength", 0x1b, 1 },
	{ "bDeviceRTTCap", 0x1c, 1 },
	{ "wPeriodicRTCUpdate", 0x1d, 2 },
	{ "bUFSFeaturesSupport", 0x1f, 1 },
	{ "bFFUTimeout", 0x20, 1 },
	{ "bQueueDepth", 0x21, 1 },
	{ "wDeviceVersion", 0x22, 2 },
	{ "bNumSecureWpArea", 0x24, 1 },
	{ "dPSAMaxDataSize", 0x25, 4 },
	{ "bPSAStateTimeout", 0x29, 1 },
	{ "iProductRevisionLevel", 0x2a, 1 },
};

static const struct mi_desc_field mi_health_desc_fields[] = {
	{ "bLength", 0x00, 1 },
	{ "bDescriptorType", 0x01, 1 },
	{ "bPreEOLInfo", 0x02, 1 },
	{ "bDeviceLifeTimeEstA", 0x03, 1 },
	{ "bDeviceLifeTimeEstB", 0x04, 1 },
};

/* Format descriptor fields using legacy Device Descriptor prefix */
static int mi_emit_desc(char *buf, const u8 *desc,
			const struct mi_desc_field *f, size_t n)
{
	int len = 0;
	size_t i;

	for (i = 0; i < n; i++) {
		const u8 *p = desc + f[i].offset;
		u32 v;

		switch (f[i].size) {
		case 4:
			v = get_unaligned_be32(p);
			break;
		case 2:
			v = get_unaligned_be16(p);
			break;
		default:
			v = *p;
			break;
		}
		len += sysfs_emit_at(buf, len,
				     "Device Descriptor[Byte offset 0x%x]: %s = 0x%x\n",
				     f[i].offset, f[i].name, v);
	}
	return len;
}

static ssize_t dump_device_desc_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	u8 *desc = kmalloc(MI_DESC_BUF_SIZE, GFP_KERNEL);
	ssize_t ret;

	if (!desc || mi_read_desc(QUERY_DESC_IDN_DEVICE, 0, desc))
		ret = sysfs_emit(buf, "get desc info fail\n");
	else
		ret = mi_emit_desc(buf, desc, mi_device_desc_fields,
				   ARRAY_SIZE(mi_device_desc_fields));
	kfree(desc);
	return ret;
}
static DEVICE_ATTR_RO(dump_device_desc);

static ssize_t dump_health_desc_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	u8 *desc = kmalloc(MI_DESC_BUF_SIZE, GFP_KERNEL);
	ssize_t ret;

	if (!desc || mi_read_desc(QUERY_DESC_IDN_HEALTH, 0, desc))
		ret = sysfs_emit(buf, "get health info fail\n");
	else
		ret = mi_emit_desc(buf, desc, mi_health_desc_fields,
				   ARRAY_SIZE(mi_health_desc_fields));
	kfree(desc);
	return ret;
}
static DEVICE_ATTR_RO(dump_health_desc);

static ssize_t dump_string_desc_serial_show(struct device *dev,
					    struct device_attribute *attr,
					    char *buf)
{
	u8 *desc = kmalloc(MI_DESC_BUF_SIZE, GFP_KERNEL);
	u8 *sdesc = kmalloc(MI_DESC_BUF_SIZE, GFP_KERNEL);
	int len, i;

	len = sysfs_emit(buf, "serial:");
	if (desc && sdesc && !mi_read_desc(QUERY_DESC_IDN_DEVICE, 0, desc) &&
	    !mi_read_desc(QUERY_DESC_IDN_STRING, desc[DEVICE_DESC_PARAM_SN],
			  sdesc) &&
	    sdesc[QUERY_DESC_LENGTH_OFFSET] >= 3) {
		/* Emit UTF-16BE code units following the 2-byte header */
		for (i = 0; ; i += 2) {
			len += sysfs_emit_at(buf, len, "%02x%02x",
					     sdesc[i + 2], sdesc[i + 3]);
			if (i + 4 >= sdesc[QUERY_DESC_LENGTH_OFFSET])
				break;
		}
	}
	len += sysfs_emit_at(buf, len, "\n");
	kfree(sdesc);
	kfree(desc);
	return len;
}
static DEVICE_ATTR_RO(dump_string_desc_serial);

/*
 * Count the error bits of the values the 6.12 core keeps for one UIC error
 * type (its last UFS_EVENT_HIST_LENGTH errors). The stock kernel declared
 * per-bit counters but never incremented them.
 */
static void mi_ufs_count_bits(struct ufs_hba *hba, enum ufs_event_type id,
			      u32 *bits, unsigned int nbits)
{
	const struct ufs_event_hist *e = &hba->ufs_stats.event[id];
	unsigned long flags;
	unsigned int i, b;

	spin_lock_irqsave(hba->host->host_lock, flags);
	for (i = 0; i < UFS_EVENT_HIST_LENGTH; i++) {
		if (!e->tstamp[i])
			continue;
		for (b = 0; b < nbits; b++)
			if (e->val[i] & BIT(b))
				bits[b]++;
	}
	spin_unlock_irqrestore(hba->host->host_lock, flags);
}

static const char * const mi_dl_err_names[] = {
	"dl_nac_received_err_cnt",
	"dl_tcx_replay_timer_expired_err_cnt",
	"dl_afcx_request_timer_expired_err_cnt",
	"dl_fcx_protection_timer_expired_err_cnt",
	"dl_crc_err_cnt",
	"dll_rx_buffer_overflow_err_cnt",
	"dl_max_frame_length_exceeded_err_cnt",
	"dl_wrong_sequence_number_err_cnt",
	"dl_afc_frame_syntax_err_cnt",
	"dl_nac_frame_syntax_err_cnt",
	"dl_eof_syntax_err_cnt",
	"dl_frame_syntax_err_cnt",
	"dl_bad_ctrl_symbol_type_err_cnt",
	"dl_pa_init_err_cnt",
	"dl_pa_error_ind_received",
};

static ssize_t show_hba_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	u32 dl_bits[ARRAY_SIZE(mi_dl_err_names)] = { 0 };
	u32 pa_bits[5] = { 0 };	/* lanes 0-3, bit 4: line reset */
	struct ufs_hba *hba;
	struct mi_ufs ufs;
	unsigned int i;
	int len = 0;

	if (mi_ufs_get(&ufs))
		return -ENODEV;
	hba = ufs.hba;

	len += sysfs_emit_at(buf, len, "hba->outstanding_tasks = 0x%x\n",
			     (u32)READ_ONCE(hba->outstanding_tasks));
	len += sysfs_emit_at(buf, len, "hba->outstanding_reqs = 0x%x\n",
			     (u32)READ_ONCE(hba->outstanding_reqs));
	len += sysfs_emit_at(buf, len, "hba->capabilities = 0x%x\n",
			     hba->capabilities);
	len += sysfs_emit_at(buf, len, "hba->nutrs = %d\n", hba->nutrs);
	len += sysfs_emit_at(buf, len, "hba->nutmrs = %d\n", hba->nutmrs);
	len += sysfs_emit_at(buf, len, "hba->ufs_version = 0x%x\n",
			     hba->ufs_version);
	len += sysfs_emit_at(buf, len, "hba->irq = 0x%x\n", hba->irq);
	len += sysfs_emit_at(buf, len, "hba->auto_bkops_enabled = %d\n",
			     hba->auto_bkops_enabled);
	len += sysfs_emit_at(buf, len, "hba->ufshcd_state = 0x%x\n",
			     READ_ONCE(hba->ufshcd_state));
	len += sysfs_emit_at(buf, len, "hba->clk_gating.state = 0x%x\n",
			     READ_ONCE(hba->clk_gating.state));
	len += sysfs_emit_at(buf, len, "hba->eh_flags = 0x%x\n",
			     READ_ONCE(hba->eh_flags));
	len += sysfs_emit_at(buf, len, "hba->intr_mask = 0x%x\n",
			     hba->intr_mask);
	len += sysfs_emit_at(buf, len, "hba->ee_ctrl_mask = 0x%x\n",
			     hba->ee_ctrl_mask);
	len += sysfs_emit_at(buf, len, "hba->errors = 0x%x\n",
			     READ_ONCE(hba->errors));
	len += sysfs_emit_at(buf, len, "hba->uic_error = 0x%x\n",
			     READ_ONCE(hba->uic_error));
	len += sysfs_emit_at(buf, len, "hba->saved_err = 0x%x\n",
			     READ_ONCE(hba->saved_err));
	len += sysfs_emit_at(buf, len, "hba->saved_uic_err = 0x%x\n",
			     READ_ONCE(hba->saved_uic_err));
	/* Retained at zero for sysfs field layout compatibility */
	len += sysfs_emit_at(buf, len, "power_mode_change_cnt = %d\n", 0);
	len += sysfs_emit_at(buf, len, "hibern8_exit_cnt = %d\n",
			     READ_ONCE(hba->ufs_stats.hibern8_exit_cnt));

	mi_ufs_count_bits(hba, UFS_EVT_PA_ERR, pa_bits, ARRAY_SIZE(pa_bits));
	len += sysfs_emit_at(buf, len, "pa_err_cnt_total = %d\n",
			     (u32)READ_ONCE(hba->ufs_stats.event[UFS_EVT_PA_ERR].cnt));
	len += sysfs_emit_at(buf, len, "pa_lane_0_err_cnt = %d\n", pa_bits[0]);
	len += sysfs_emit_at(buf, len, "pa_lane_1_err_cnt = %d\n", pa_bits[1]);
	len += sysfs_emit_at(buf, len, "pa_line_reset_err_cnt = %d\n",
			     pa_bits[4]);

	mi_ufs_count_bits(hba, UFS_EVT_DL_ERR, dl_bits, ARRAY_SIZE(dl_bits));
	len += sysfs_emit_at(buf, len, "dl_err_cnt_total = %d\n",
			     (u32)READ_ONCE(hba->ufs_stats.event[UFS_EVT_DL_ERR].cnt));
	for (i = 0; i < ARRAY_SIZE(mi_dl_err_names); i++)
		len += sysfs_emit_at(buf, len, "%s = %d\n",
				     mi_dl_err_names[i], dl_bits[i]);

	len += sysfs_emit_at(buf, len, "dme_err_cnt = %d\n",
			     (u32)READ_ONCE(hba->ufs_stats.event[UFS_EVT_DME_ERR].cnt));

	mi_ufs_put(&ufs);
	return len;
}
static DEVICE_ATTR_RO(show_hba);

static ssize_t err_state_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct mi_ufs ufs;
	u32 err = 0;

	if (!mi_ufs_get(&ufs)) {
		err = READ_ONCE(ufs.hba->saved_err) |
		      READ_ONCE(ufs.hba->saved_uic_err);
		mi_ufs_put(&ufs);
	}
	return sysfs_emit(buf, "%d\n", err ? 1 : 0);
}
static DEVICE_ATTR_RO(err_state);

static ssize_t err_reason_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct mi_ufs ufs;
	u32 saved_err = 0, saved_uic = 0;

	if (!mi_ufs_get(&ufs)) {
		saved_err = READ_ONCE(ufs.hba->saved_err);
		saved_uic = READ_ONCE(ufs.hba->saved_uic_err);
		mi_ufs_put(&ufs);
	}
	if (!saved_err && !saved_uic)
		return sysfs_emit(buf, "\n");
	return sysfs_emit(buf, "saved_err=0x%x saved_uic_err=0x%x\n",
			  saved_err, saved_uic);
}
static DEVICE_ATTR_RO(err_reason);

static struct attribute *mi_ufshcd_attrs[] = {
	&dev_attr_dump_health_desc.attr,
	&dev_attr_dump_string_desc_serial.attr,
	&dev_attr_dump_device_desc.attr,
	&dev_attr_show_hba.attr,
	&dev_attr_err_state.attr,
	&dev_attr_err_reason.attr,
	NULL
};

static const struct attribute_group mi_ufshcd_group = {
	.name = "ufshcd0",
	.attrs = mi_ufshcd_attrs,
};

/* ---------------------------------------------------------------------- */
/* ddr                                                                    */

/* LPDDR manufacturer id (MR5) the Xiaomi bootloader puts in SMEM */
static u8 mi_ddr_id(void)
{
	const struct project_info *info;
	size_t size = 0;

	BUILD_BUG_ON(offsetof(struct project_info, ddr_id) != 0x44);

	info = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_ID_VENDOR1, &size);
	if (IS_ERR_OR_NULL(info) ||
	    size < offsetofend(struct project_info, ddr_id)) {
		pr_err_ratelimited("Error fetching DDR manufacturer id from SMEM!\n");
		return 0;
	}
	return READ_ONCE(info->ddr_id);
}

static const char *mi_ddr_vendor_name(u8 id)
{
	switch (id) {
	case 0x01:
		return "SAMSUNG";
	case 0x03:
		return "ELPIDA";
	case 0x05:
		return "NANYA";
	case 0x06:
		return "HYNIX";
	case 0x0e:
		return "INTEL";
	case 0xff:
		return "MICRON";
	default:
		return "UNKNOWN";
	}
}

/* Map managed DRAM pages to physical LPDDR capacity class in GB. */
static unsigned int mi_ddr_size(void)
{
	unsigned long gb = DIV_ROUND_UP(totalram_pages(),
					SZ_1G >> PAGE_SHIFT);

	if (gb == 17 || gb == 18)
		return 18;
	if (gb > 12)
		return 16;
	if (gb > 10)
		return 12;
	if (gb > 8)
		return 10;
	if (gb > 6)
		return 8;
	if (gb > 4)
		return 6;
	if (gb == 4)
		return 4;
	if (gb > 2)
		return 3;
	return gb == 2 ? 2 : 0;
}

static ssize_t ddr_size_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", mi_ddr_size());
}
static DEVICE_ATTR_RO(ddr_size);

static ssize_t ddr_id_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0x%02x\n", mi_ddr_id());
}
static DEVICE_ATTR_RO(ddr_id);

static ssize_t ddr_vendor_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", mi_ddr_vendor_name(mi_ddr_id()));
}
static DEVICE_ATTR_RO(ddr_vendor);

static struct attribute *mi_ddr_attrs[] = {
	&dev_attr_ddr_size.attr,
	&dev_attr_ddr_id.attr,
	&dev_attr_ddr_vendor.attr,
	NULL
};

static const struct attribute_group mi_ddr_group = {
	.name = "ddr",
	.attrs = mi_ddr_attrs,
};

static const struct attribute_group *mi_memory_groups[] = {
	&mi_ufshcd_group,
	&mi_ddr_group,
	NULL
};

/* ---------------------------------------------------------------------- */
/* /proc/mv                                                               */

static DEFINE_MUTEX(mi_mv_lock);
static struct {
	bool valid;
	u16 manfid;
	unsigned int size_gb;
	char product[16];
	char rev[8];
} mi_mv;

/* Map UFS qTotalRawDeviceCapacity (512B units) to capacity class in GB */
static unsigned int mi_ufs_size_class(u64 raw_capacity)
{
	/* capacity is in 512-byte units: >> 21 gives GiB */
	u64 gib = (raw_capacity >> 21) & GENMASK_ULL(33, 0);

	if (gib >= 513 && gib <= 1024)
		return 1024;
	if (gib >= 257)
		return 512;
	if (gib >= 129)
		return 256;
	if (gib >= 65)
		return 128;
	if (gib >= 33)
		return 64;
	if (gib >= 17)
		return 32;
	if (gib >= 9)
		return 8;
	pr_info("mv unkonwn ufs size %llu\n", gib);
	return 0;
}

/* Populate cached UFS identity fields on first /proc/mv read */
static void mi_mv_fill(void)
{
	u8 *desc = kmalloc(MI_DESC_BUF_SIZE, GFP_KERNEL);
	u8 *sdesc = kmalloc(MI_DESC_BUF_SIZE, GFP_KERNEL);

	if (!desc || !sdesc)
		goto out;

	if (mi_read_desc(QUERY_DESC_IDN_DEVICE, 0, desc))
		goto out;
	mi_mv.manfid = get_unaligned_be16(desc + DEVICE_DESC_PARAM_MANF_ID);

	if (!mi_read_desc(QUERY_DESC_IDN_STRING,
			  desc[DEVICE_DESC_PARAM_PRDCT_NAME], sdesc))
		mi_string_desc_ascii(sdesc, mi_mv.product, 15);
	if (!mi_read_desc(QUERY_DESC_IDN_STRING,
			  desc[DEVICE_DESC_PARAM_PRDCT_REV], sdesc))
		mi_string_desc_ascii(sdesc, mi_mv.rev, 5);

	if (mi_read_desc(QUERY_DESC_IDN_GEOMETRY, 0, desc))
		goto out;
	mi_mv.size_gb = mi_ufs_size_class(get_unaligned_be64(desc +
						GEOMETRY_DESC_PARAM_DEV_CAP));
	mi_mv.valid = true;
out:
	kfree(sdesc);
	kfree(desc);
}

static int mi_mv_show(struct seq_file *m, void *v)
{
	mutex_lock(&mi_mv_lock);
	if (!mi_mv.valid)
		mi_mv_fill();
	seq_printf(m, "D: 0x%02x %d\n", mi_ddr_id(), mi_ddr_size());
	seq_printf(m, "U: 0x%04x %d %s %s\n", mi_mv.manfid, mi_mv.size_gb,
		   mi_mv.product, mi_mv.rev);
	mutex_unlock(&mi_mv_lock);
	return 0;
}

/* ---------------------------------------------------------------------- */

static const struct class mi_memory_class = {
	.name = "mi_memory",
};

static struct device *mi_memory_dev;
static struct proc_dir_entry *mi_mv_entry;
static bool mi_class_registered;

/*
 * Never fails: first stage init stops at the first module whose init
 * returns an error, and a missing information node must not cost the boot.
 */
static int __init mi_memory_init(void)
{
	int ret;

	ret = class_register(&mi_memory_class);
	if (ret) {
		pr_err("%s: mi memory info class creation failed (err = %d)\n",
		       __func__, ret);
	} else {
		mi_class_registered = true;
		mi_memory_dev = device_create_with_groups(&mi_memory_class,
							  NULL, 0, NULL,
							  mi_memory_groups,
							  "mi_memory_device");
		if (IS_ERR(mi_memory_dev)) {
			pr_err("%s: mi memory info device creation failed (err = %ld)\n",
			       __func__, PTR_ERR(mi_memory_dev));
			mi_memory_dev = NULL;
		}
	}

	mi_mv_entry = proc_create_single("mv", 0444, NULL, mi_mv_show);
	if (!mi_mv_entry)
		pr_err("%s: /proc/mv creation failed\n", __func__);

	return 0;
}
module_init(mi_memory_init);

static void __exit mi_memory_exit(void)
{
	proc_remove(mi_mv_entry);
	if (mi_memory_dev)
		device_unregister(mi_memory_dev);
	if (mi_class_registered)
		class_unregister(&mi_memory_class);
}
module_exit(mi_memory_exit);

MODULE_DESCRIPTION("Xiaomi memory (UFS/DDR) information, read-only");
MODULE_LICENSE("GPL v2");
