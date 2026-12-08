// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2019-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2023-2025, Qualcomm Innovation Center, Inc. All rights reserved.
 */
#define pr_fmt(fmt)	"UCSI: %s: " fmt, __func__

#include <clocksource/arm_arch_timer.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/ipc_logging.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/soc/qcom/qti_pmic_glink.h>
#include <linux/spinlock.h>
#include <linux/usb/typec.h>
#include <linux/usb/ucsi_glink.h>

#include "drivers/usb/typec/ucsi/ucsi.h"

/* PPM specific definitions */
#define MSG_OWNER_UC			32779
#define MSG_TYPE_REQ_RESP		1
#define UCSI_V1_BUF_SIZE		48
/*
 * For UCSI v2.0, MSG_IN and MSG_OUT size got increased from 16 to 256 bytes
 * thereby increasing the total buffer size to 528 bytes.
 */
#define UCSI_V2_BUF_SIZE		528
#define UCSI_BUF_SIZE			UCSI_V2_BUF_SIZE

#define UC_NOTIFY_RECEIVER_UCSI		0x0
#define UC_UCSI_READ_BUF_REQ		0x11
#define UC_UCSI_WRITE_BUF_REQ		0x12
#define UC_UCSI_USBC_NOTIFY_IND		0x13
/*
 * Xiaomi charger firmware: "smart interchange" asks the phone to take the
 * given power and data roles (e.g. sink and device when it is plugged into
 * another phone). Bit 0 of the notification is the power role (1: source),
 * bit 1 the data role (1: host), as in the taoyao msm-5.4 ucsi_glink driver.
 */
#define UC_UCSI_NOTIFY_SWAP_ROLE	0x14
#define UCSI_SWAP_CMD_PR(data)		((u32)(data) & 0x1)
#define UCSI_SWAP_CMD_DR(data)		(((u32)(data) >> 1) & 0x1)
#define UCSI_SWAP_ROLE_DELAY_MS		100

/* Generic definitions */
#define CMD_PENDING			1
#define UCSI_LOG_BUF_SIZE		256
#define NUM_LOG_PAGES			10
#define UCSI_WAIT_TIME_MS		5000
#define UCSI_INIT_RETRIES		3
#define UCSI_INIT_CHECK_MS		1000

#define ucsi_dbg(fmt, ...) \
	do { \
		ipc_log_string(ucsi_ipc_log, fmt, ##__VA_ARGS__); \
		pr_debug(fmt, ##__VA_ARGS__); \
	} while (0)

struct ucsi_read_buf_req_msg {
	struct pmic_glink_hdr	hdr;
};

struct ucsi_read_buf_resp_msg {
	struct pmic_glink_hdr	hdr;
	u8			buf[UCSI_BUF_SIZE];
	u32			ret_code;
};

struct ucsi_write_buf_req_msg {
	struct pmic_glink_hdr	hdr;
	u8			buf[UCSI_BUF_SIZE];
	u32			reserved;
};

struct ucsi_write_buf_resp_msg {
	struct pmic_glink_hdr	hdr;
	u32			ret_code;
};

struct ucsi_notify_ind_msg {
	struct pmic_glink_hdr	hdr;
	u32			notification;
	u32			receiver;
	u32			reserved;
};

struct ucsi_dev {
	struct device			*dev;
	struct ucsi			*ucsi;
	struct pmic_glink_client	*client;
	struct dentry			*debugfs_dir;
	struct completion		read_ack;
	struct completion		write_ack;
	struct completion		sync_write_ack;
	struct mutex			read_lock;
	struct mutex			write_lock;
	struct mutex			state_lock;
	struct ucsi_read_buf_resp_msg	rx_buf;
	struct ucsi_write_buf_req_msg	tx_buf;
	u16				ucsi_version;
	unsigned long			flags;
	atomic_t			rx_valid;
	atomic_t			tx_failed;
	struct work_struct		setup_work;
	struct work_struct		unregister_work;
	struct delayed_work		init_check_work;
	unsigned int			init_retries;
	atomic_t			state;
	bool				remoteproc_timestamp_en;
	struct work_struct		notify_work;
	spinlock_t			constat_lock;
	struct ucsi_glink_constat_info	constat_info;
	/* Held while a role swap uses udev->ucsi, and while it is torn down */
	struct mutex			swap_lock;
	struct work_struct		swap_role_work;
	u32				swap_role_req;
};

struct remoteproc_ts {
	u32	hh;
	u32	mm;
	u32	ss;
	u32	dec;
};

static void *ucsi_ipc_log;

/*
 * Connector status notifier, as exported by the msm-5.4 ucsi_glink driver
 * that the FSA4480 USB-C audio switch driver listens to. The last status is
 * kept so that a client registering after the PPM reported a connected
 * accessory (e.g. a headset plugged in at boot) still learns about it.
 */
static BLOCKING_NOTIFIER_HEAD(ucsi_glink_notifier);
static DEFINE_MUTEX(ucsi_glink_constat_mutex);
static struct ucsi_glink_constat_info ucsi_glink_last_constat;
static bool ucsi_glink_last_constat_valid;

int register_ucsi_glink_notifier(struct notifier_block *nb)
{
	struct ucsi_glink_constat_info info;
	int rc;

	mutex_lock(&ucsi_glink_constat_mutex);
	rc = blocking_notifier_chain_register(&ucsi_glink_notifier, nb);
	if (!rc && ucsi_glink_last_constat_valid) {
		info = ucsi_glink_last_constat;
		nb->notifier_call(nb, 0, &info);
	}
	mutex_unlock(&ucsi_glink_constat_mutex);

	return rc;
}
EXPORT_SYMBOL_GPL(register_ucsi_glink_notifier);

int unregister_ucsi_glink_notifier(struct notifier_block *nb)
{
	return blocking_notifier_chain_unregister(&ucsi_glink_notifier, nb);
}
EXPORT_SYMBOL_GPL(unregister_ucsi_glink_notifier);

static void ucsi_qti_notify_work(struct work_struct *work)
{
	struct ucsi_dev *udev = container_of(work, struct ucsi_dev,
			notify_work);
	struct ucsi_glink_constat_info info;
	unsigned long flags;

	spin_lock_irqsave(&udev->constat_lock, flags);
	info = udev->constat_info;
	spin_unlock_irqrestore(&udev->constat_lock, flags);

	mutex_lock(&ucsi_glink_constat_mutex);
	ucsi_glink_last_constat = info;
	ucsi_glink_last_constat_valid = true;
	blocking_notifier_call_chain(&ucsi_glink_notifier, 0, &info);
	mutex_unlock(&ucsi_glink_constat_mutex);
}

/* Called by the UCSI core, holding the connector lock, after every GET_CONNECTOR_STATUS */
static void ucsi_qti_connector_status(struct ucsi_connector *con)
{
	struct ucsi_dev *udev = ucsi_get_drvdata(con->ucsi);
	struct ucsi_glink_constat_info info = {
		.acc = TYPEC_ACCESSORY_NONE,
	};
	u16 status_flags = con->status.flags;
	u8 partner_flags = UCSI_CONSTAT_PARTNER_FLAGS(status_flags);
	unsigned long flags;

	if (!udev)
		return;

	info.connect = !!(status_flags & UCSI_CONSTAT_CONNECTED);
	info.partner_change = !!(con->status.change &
				 UCSI_CONSTAT_PARTNER_CHANGE);

	if (info.connect) {
		switch (UCSI_CONSTAT_PARTNER_TYPE(status_flags)) {
		case UCSI_CONSTAT_PARTNER_TYPE_AUDIO:
			info.acc = TYPEC_ACCESSORY_AUDIO;
			break;
		case UCSI_CONSTAT_PARTNER_TYPE_DEBUG:
			info.acc = TYPEC_ACCESSORY_DEBUG;
			break;
		case UCSI_CONSTAT_PARTNER_TYPE_UFP:
		case UCSI_CONSTAT_PARTNER_TYPE_CABLE:
		case UCSI_CONSTAT_PARTNER_TYPE_CABLE_AND_UFP:
		case UCSI_CONSTAT_PARTNER_TYPE_DFP:
			info.partner_usb = true;
			break;
		default:
			break;
		}

		if (partner_flags & UCSI_CONSTAT_PARTNER_FLAG_USB)
			info.partner_usb = true;
		if (partner_flags & UCSI_CONSTAT_PARTNER_FLAG_ALT_MODE)
			info.partner_alternate_mode = true;
	}

	ucsi_dbg("con%d: connect %d acc %d usb %d altmode %d partner_change %d\n",
		 con->num, info.connect, info.acc, info.partner_usb,
		 info.partner_alternate_mode, info.partner_change);

	spin_lock_irqsave(&udev->constat_lock, flags);
	udev->constat_info = info;
	spin_unlock_irqrestore(&udev->constat_lock, flags);

	schedule_work(&udev->notify_work);
}

static char *offset_to_name(unsigned int offset)
{
	char *type;

	switch (offset) {
	case UCSI_VERSION:
		type = "VER:";
		break;
	case UCSI_CCI:
		type = "CCI:";
		break;
	case UCSI_CONTROL:
		type = "CONTROL:";
		break;
	case UCSI_MESSAGE_IN:
		type = "MSG_IN:";
		break;
	case UCSI_MESSAGE_OUT:
		type = "MSG_OUT:";
		break;
	default:
		type = "UNKNOWN:";
		break;
	}

	return type;
}

#define CLK_FREQ_KHZ		19200

static void get_remoteproc_timestamp(struct remoteproc_ts *ts)
{
	u64 us = (arch_timer_read_counter() * 1000 / CLK_FREQ_KHZ);
	u64 ss = div64_u64(us, 1000000);

	ts->dec = (u32)(us - (ss * 1000000llu));
	ts->hh = (u32)div64_u64(ss, 3600);
	ts->mm = (u32)(div64_u64(ss, 60) - (ts->hh * 60));
	ts->ss = (u32)(ss - (ts->hh * 3600 + ts->mm * 60));
}

static void ucsi_log(struct ucsi_dev *udev, const char *prefix,
			unsigned int offset, u8 *buf, size_t len)
{
	char str[UCSI_LOG_BUF_SIZE] = { 0 };
	u32 i, pos = 0;
	struct remoteproc_ts ts;

	for (i = 0; i < len && pos < sizeof(str) - 1; i++)
		pos += scnprintf(str + pos, sizeof(str) - pos, "%02x ", buf[i]);

	str[pos] = '\0';

	if (udev->remoteproc_timestamp_en) {
		get_remoteproc_timestamp(&ts);
		ucsi_dbg("%s %s %s (%02u:%02u:%02u.%06u)\n", prefix, offset_to_name(offset),
				str, ts.hh, ts.mm, ts.ss, ts.dec);
	} else {
		ucsi_dbg("%s %s %s\n", prefix, offset_to_name(offset), str);
	}
}

static size_t ucsi_get_max_len(struct ucsi_dev *udev, bool tx)
{
	if (udev->ucsi_version && udev->ucsi_version <= UCSI_VERSION_1_2)
		return sizeof(struct pmic_glink_hdr) + UCSI_V1_BUF_SIZE +
		       sizeof(u32);

	if (tx)
		return sizeof(struct ucsi_write_buf_req_msg);

	return sizeof(struct ucsi_read_buf_resp_msg);
}

static int handle_ucsi_read_ack(struct ucsi_dev *udev, void *data, size_t len)
{
	size_t max_len = ucsi_get_max_len(udev, false);
	size_t v1_len = sizeof(struct pmic_glink_hdr) + UCSI_V1_BUF_SIZE +
			sizeof(u32);
	u32 ret_code;

	if (len < sizeof(struct pmic_glink_hdr) + sizeof(u32) || len > max_len) {
		pr_err("Incorrect received length %zu expected %zu\n", len,
			max_len);
		atomic_set(&udev->rx_valid, 0);
		complete(&udev->read_ack);
		return -EINVAL;
	}

	memset(&udev->rx_buf, 0, sizeof(udev->rx_buf));
	if (len == v1_len) {
		memcpy(&udev->rx_buf, data,
		       sizeof(struct pmic_glink_hdr) + UCSI_V1_BUF_SIZE);
		memcpy(&ret_code,
		       (const u8 *)data + sizeof(struct pmic_glink_hdr) + UCSI_V1_BUF_SIZE,
		       sizeof(ret_code));
		udev->rx_buf.ret_code = ret_code;
	} else {
		memcpy(&udev->rx_buf, data, len);
	}

	if (udev->rx_buf.ret_code) {
		pr_err("ret_code: %u\n", udev->rx_buf.ret_code);
		atomic_set(&udev->rx_valid, 0);
		complete(&udev->read_ack);
		return -EINVAL;
	}

	pr_debug("read ack\n");
	atomic_set(&udev->rx_valid, 1);
	complete(&udev->read_ack);

	return 0;
}

static int handle_ucsi_write_ack(struct ucsi_dev *udev, void *data, size_t len)
{
	struct ucsi_write_buf_resp_msg *msg_ptr;

	if (len != sizeof(*msg_ptr)) {
		pr_err("Incorrect received length %zu expected %zu\n", len,
			sizeof(*msg_ptr));
		atomic_set(&udev->tx_failed, 1);
		complete(&udev->write_ack);
		return -EINVAL;
	}

	msg_ptr = data;
	if (msg_ptr->ret_code) {
		pr_err("ret_code: %u\n", msg_ptr->ret_code);
		atomic_set(&udev->tx_failed, 1);
		complete(&udev->write_ack);
		return -EINVAL;
	}

	pr_debug("write ack\n");
	atomic_set(&udev->tx_failed, 0);
	complete(&udev->write_ack);

	return 0;
}

static int handle_ucsi_notify(struct ucsi_dev *udev, void *data, size_t len)
{
	struct ucsi_notify_ind_msg *msg_ptr;
	struct ucsi_connector *con;
	u32 cci;
	u8 con_num;

	if (len != sizeof(*msg_ptr)) {
		pr_err("Incorrect received length %zu expected %zu\n", len,
			sizeof(*msg_ptr));
		return -EINVAL;
	}

	mutex_lock(&udev->state_lock);
	if (atomic_read(&udev->state) == PMIC_GLINK_STATE_DOWN) {
		pr_err("glink state is down\n");
		mutex_unlock(&udev->state_lock);
		return -ENOTCONN;
	}

	if (!udev->ucsi) {
		pr_err("ucsi is NULL\n");
		mutex_unlock(&udev->state_lock);
		return -ENODEV;
	}

	msg_ptr = data;
	cci = msg_ptr->notification;
	ucsi_log(udev, "notify:", UCSI_CCI, (u8 *)&cci, sizeof(cci));

	if (test_bit(CMD_PENDING, &udev->flags) &&
	    (cci & (UCSI_CCI_ACK_COMPLETE | UCSI_CCI_COMMAND_COMPLETE |
		    UCSI_CCI_CANCEL_COMPLETE))) {
		pr_debug("received ack\n");
		complete(&udev->sync_write_ack);
	}

	con_num = UCSI_CCI_CONNECTOR(cci);
	pr_debug("con_num: %u num_connectors: %u\n", con_num,
		udev->ucsi->cap.num_connectors);

	if (con_num && con_num <= udev->ucsi->cap.num_connectors &&
		udev->ucsi->connector) {
		con = &udev->ucsi->connector[con_num - 1];
		if (con && con->ucsi)
			ucsi_connector_change(udev->ucsi, con_num);
	}
	mutex_unlock(&udev->state_lock);

	return 0;
}

static int handle_ucsi_notify_swap_role(struct ucsi_dev *udev, void *data,
					size_t len)
{
	struct ucsi_notify_ind_msg *msg_ptr = data;
	u32 req;

	if (len != sizeof(*msg_ptr)) {
		pr_err("Incorrect received length %zu expected %zu\n", len,
			sizeof(*msg_ptr));
		return -EINVAL;
	}

	req = msg_ptr->notification;
	pr_info("MI SMART INTERCHG, cmd = 0x%08x, target_pr = %u, target_dr = %u\n",
		req, UCSI_SWAP_CMD_PR(req), UCSI_SWAP_CMD_DR(req));

	WRITE_ONCE(udev->swap_role_req, req);
	schedule_work(&udev->swap_role_work);

	return 0;
}

/* Execute power role swap prior to data role swap */
static void ucsi_qti_swap_role_work(struct work_struct *work)
{
	struct ucsi_dev *udev = container_of(work, struct ucsi_dev,
			swap_role_work);
	u32 req = READ_ONCE(udev->swap_role_req);
	u64 pr_cmd, dr_cmd;
	struct ucsi *ucsi;
	int ret;

	pr_cmd = UCSI_SET_PDR | UCSI_CONNECTOR_NUMBER(1) |
		 UCSI_SET_PDR_ROLE(UCSI_SWAP_CMD_PR(req) ? TYPEC_SOURCE : TYPEC_SINK) |
		 UCSI_SET_PDR_ACCEPT_ROLE_SWAPS;
	dr_cmd = UCSI_SET_UOR | UCSI_CONNECTOR_NUMBER(1) |
		 UCSI_SET_UOR_ROLE(UCSI_SWAP_CMD_DR(req) ? TYPEC_HOST : TYPEC_DEVICE) |
		 UCSI_SET_UOR_ACCEPT_ROLE_SWAPS;

	mutex_lock(&udev->swap_lock);

	/* The PPM must be up; state_lock is not held over the commands, their acks need it */
	mutex_lock(&udev->state_lock);
	ucsi = udev->ucsi;
	if (atomic_read(&udev->state) != PMIC_GLINK_STATE_UP ||
	    IS_ERR_OR_NULL(ucsi) || !ucsi->connector)
		ucsi = NULL;
	mutex_unlock(&udev->state_lock);
	if (!ucsi) {
		pr_err("MI SMART INTERCHG, UCSI is not ready\n");
		goto out;
	}

	ret = ucsi_send_command(ucsi, pr_cmd, NULL, 0);
	if (ret < 0) {
		pr_err("MI SMART INTERCHG, power role swap failed: %d\n", ret);
		goto out;
	}
	pr_info("MI SMART INTERCHG, swapped power role to %s\n",
		UCSI_SWAP_CMD_PR(req) ? "source" : "sink");

	msleep(UCSI_SWAP_ROLE_DELAY_MS);

	ret = ucsi_send_command(ucsi, dr_cmd, NULL, 0);
	if (ret < 0) {
		pr_err("MI SMART INTERCHG, data role swap failed: %d\n", ret);
		goto out;
	}
	pr_info("MI SMART INTERCHG, swapped data role to %s\n",
		UCSI_SWAP_CMD_DR(req) ? "host" : "device");

out:
	mutex_unlock(&udev->swap_lock);
}

static int ucsi_callback(void *priv, void *data, size_t len)
{
	struct pmic_glink_hdr *hdr = data;
	struct ucsi_dev *udev = priv;
	struct remoteproc_ts ts;

	if (udev->remoteproc_timestamp_en) {
		get_remoteproc_timestamp(&ts);
		ucsi_dbg("owner: %u type: %u opcode: %u len:%zu (%02u:%02u:%02u.%06u)\n",
			hdr->owner, hdr->type, hdr->opcode, len, ts.hh, ts.mm,
			ts.ss, ts.dec);
	} else {
		ucsi_dbg("owner: %u type: %u opcode: %u len:%zu\n", hdr->owner,
			hdr->type, hdr->opcode, len);
	}

	if (hdr->opcode == UC_UCSI_READ_BUF_REQ)
		handle_ucsi_read_ack(udev, data, len);
	else if (hdr->opcode == UC_UCSI_WRITE_BUF_REQ)
		handle_ucsi_write_ack(udev, data, len);
	else if (hdr->opcode == UC_UCSI_USBC_NOTIFY_IND)
		handle_ucsi_notify(udev, data, len);
	else if (hdr->opcode == UC_UCSI_NOTIFY_SWAP_ROLE)
		handle_ucsi_notify_swap_role(udev, data, len);
	else
		pr_err("Unknown message opcode: %d\n", hdr->opcode);

	return 0;
}

static bool validate_ucsi_msg(struct ucsi_dev *udev, unsigned int offset,
				size_t len)
{
	size_t max_len = UCSI_V2_BUF_SIZE;

	if (udev->ucsi_version && udev->ucsi_version <= UCSI_VERSION_1_2)
		max_len = UCSI_V1_BUF_SIZE;

	pr_debug("offset %u len %zu max_len: %zu\n", offset, len, max_len);

	if (len > max_len || offset > max_len - len) {
		pr_err("Incorrect length %zu or offset %u\n", len, offset);
		return false;
	}

	return true;
}

static int ucsi_qti_glink_write(struct ucsi_dev *udev, unsigned int offset,
			       const void *val, size_t val_len, bool sync)
{
	struct ucsi_write_buf_req_msg *ucsi_buf;
	size_t tx_len;
	int rc;

	if (!validate_ucsi_msg(udev, offset, val_len))
		return -EINVAL;

	ucsi_log(udev, sync ? "sync_write:" : "async_write:", offset,
			(u8 *)val, val_len);

	if (atomic_read(&udev->state) == PMIC_GLINK_STATE_DOWN)
		return 0;

	mutex_lock(&udev->write_lock);
	ucsi_buf = &udev->tx_buf;
	memset(ucsi_buf, 0, sizeof(*ucsi_buf));
	ucsi_buf->hdr.owner = MSG_OWNER_UC;
	ucsi_buf->hdr.type = MSG_TYPE_REQ_RESP;
	ucsi_buf->hdr.opcode = UC_UCSI_WRITE_BUF_REQ;
	memcpy(&ucsi_buf->buf[offset], val, val_len);
	tx_len = ucsi_get_max_len(udev, true);

	pr_debug("%s write\n", sync ? "sync" : "async");
	atomic_set(&udev->tx_failed, 0);
	reinit_completion(&udev->write_ack);

	if (sync) {
		set_bit(CMD_PENDING, &udev->flags);
		reinit_completion(&udev->sync_write_ack);
	}

	rc = pmic_glink_write(udev->client, ucsi_buf, tx_len);
	if (rc < 0) {
		pr_err("Error in sending message rc=%d\n", rc);
		goto out;
	}

	rc = wait_for_completion_timeout(&udev->write_ack,
				msecs_to_jiffies(UCSI_WAIT_TIME_MS));
	if (!rc) {
		pr_err("timed out\n");
		rc = -ETIMEDOUT;
		goto out;
	}

	if (atomic_read(&udev->tx_failed)) {
		rc = -EIO;
		goto out;
	}
	rc = 0;

	if (sync) {
		rc = wait_for_completion_timeout(&udev->sync_write_ack,
					msecs_to_jiffies(UCSI_WAIT_TIME_MS));
		if (!rc) {
			pr_err("timed out for sync_write_ack\n");
			rc = -ETIMEDOUT;
			goto out;
		} else {
			rc = 0;
		}
	}

out:
	if (sync)
		clear_bit(CMD_PENDING, &udev->flags);

	mutex_unlock(&udev->write_lock);
	return rc;
}

static int ucsi_qti_async_control(struct ucsi *ucsi, u64 command)
{
	struct ucsi_dev *udev = ucsi_get_drvdata(ucsi);

	return ucsi_qti_glink_write(udev, UCSI_CONTROL, &command,
				sizeof(command), false);
}


static int ucsi_qti_sync_control(struct ucsi *ucsi, u64 command)
{
	struct ucsi_dev *udev = ucsi_get_drvdata(ucsi);

	return ucsi_qti_glink_write(udev, UCSI_CONTROL, &command,
				sizeof(command), true);
}

static int ucsi_qti_read(struct ucsi_dev *udev, unsigned int offset,
			       void *val, size_t val_len)
{
	struct ucsi_read_buf_req_msg ucsi_buf = { { 0 } };
	int rc;

	if (!validate_ucsi_msg(udev, offset, val_len))
		return -EINVAL;

	if (atomic_read(&udev->state) == PMIC_GLINK_STATE_DOWN) {
		memset(val, 0, val_len);
		return 0;
	}

	ucsi_buf.hdr.owner = MSG_OWNER_UC;
	ucsi_buf.hdr.type = MSG_TYPE_REQ_RESP;
	ucsi_buf.hdr.opcode = UC_UCSI_READ_BUF_REQ;

	mutex_lock(&udev->read_lock);

	pr_debug("read offset %s len %zu\n", offset_to_name(offset), val_len);
	reinit_completion(&udev->read_ack);
	rc = pmic_glink_write(udev->client, &ucsi_buf,
					sizeof(ucsi_buf));
	if (rc < 0) {
		pr_err("Error in sending message rc=%d\n", rc);
		goto out;
	}

	rc = wait_for_completion_timeout(&udev->read_ack,
				msecs_to_jiffies(UCSI_WAIT_TIME_MS));
	if (!rc) {
		pr_err("timed out\n");
		rc = -ETIMEDOUT;
		goto out;
	} else {
		rc = 0;
	}

	if (!atomic_read(&udev->rx_valid)) {
		rc = -ENODATA;
		goto out;
	}

	memcpy((u8 *)val, &udev->rx_buf.buf[offset], val_len);
	atomic_set(&udev->rx_valid, 0);
	ucsi_log(udev, "read:", offset, (u8 *)val, val_len);

out:
	mutex_unlock(&udev->read_lock);

	return rc;
}

static int ucsi_qti_read_version(struct ucsi *ucsi, u16 *version)
{
	struct ucsi_dev *udev = ucsi_get_drvdata(ucsi);

	return ucsi_qti_read(udev, UCSI_VERSION, version, sizeof(*version));
}

static int ucsi_qti_read_cci(struct ucsi *ucsi, u32 *cci)
{
	struct ucsi_dev *udev = ucsi_get_drvdata(ucsi);

	return ucsi_qti_read(udev, UCSI_CCI, cci, sizeof(*cci));
}

static int ucsi_qti_read_message_in(struct ucsi *ucsi, void *val,
					size_t val_len)
{
	struct ucsi_dev *udev = ucsi_get_drvdata(ucsi);

	return ucsi_qti_read(udev, UCSI_MESSAGE_IN, val, val_len);
}

static const struct ucsi_operations ucsi_qti_ops = {
	.read_version = ucsi_qti_read_version,
	.read_cci = ucsi_qti_read_cci,
	.poll_cci = ucsi_qti_read_cci,
	.read_message_in = ucsi_qti_read_message_in,
	.sync_control = ucsi_qti_sync_control,
	.async_control = ucsi_qti_async_control,
	.connector_status = ucsi_qti_connector_status,
};

static int ucsi_setup(struct ucsi_dev *udev)
{
	int rc;

	mutex_lock(&udev->state_lock);
	if (atomic_read(&udev->state) != PMIC_GLINK_STATE_UP) {
		mutex_unlock(&udev->state_lock);
		return -ENOTCONN;
	}

	if (udev->ucsi) {
		dev_err(udev->dev, "ucsi is not NULL\n");
		mutex_unlock(&udev->state_lock);
		return -EINVAL;
	}

	udev->ucsi = ucsi_create(udev->dev, &ucsi_qti_ops);
	if (IS_ERR(udev->ucsi)) {
		rc = PTR_ERR(udev->ucsi);
		dev_err(udev->dev, "ucsi_create failed rc=%d\n", rc);
		udev->ucsi = NULL;
		mutex_unlock(&udev->state_lock);
		return rc;
	}

	ucsi_set_drvdata(udev->ucsi, udev);

	if (of_property_read_bool(udev->dev->of_node, "qcom,no-port-psy"))
		udev->ucsi->quirks |= UCSI_NO_PORT_PSY;
	if (udev->ucsi_version <= UCSI_VERSION_1_2)
		udev->ucsi->quirks |= UCSI_NO_PARTNER_PDOS |
				      UCSI_DELAY_DEVICE_PDOS |
				      UCSI_QTI_PPM_V1;

	rc = ucsi_register(udev->ucsi);
	if (rc) {
		dev_err(udev->dev, "ucsi_register failed rc=%d\n", rc);
		ucsi_destroy(udev->ucsi);
		udev->ucsi = NULL;
		mutex_unlock(&udev->state_lock);
		return rc;
	}

	if (atomic_read(&udev->state) == PMIC_GLINK_STATE_UP)
		schedule_delayed_work(&udev->init_check_work,
				      msecs_to_jiffies(UCSI_INIT_CHECK_MS));
	mutex_unlock(&udev->state_lock);
	return 0;
}

static void ucsi_qti_setup_work(struct work_struct *work)
{
	struct ucsi_dev *udev = container_of(work, struct ucsi_dev,
			setup_work);

	ucsi_setup(udev);
}

static void ucsi_qti_unregister_work(struct work_struct *work)
{
	struct ucsi_dev *udev = container_of(work, struct ucsi_dev,
			unregister_work);

	mutex_lock(&udev->swap_lock);
	mutex_lock(&udev->state_lock);
	if (!udev->ucsi) {
		dev_dbg(udev->dev, "ucsi is NULL\n");
		mutex_unlock(&udev->state_lock);
		mutex_unlock(&udev->swap_lock);
		return;
	}

	ucsi_unregister(udev->ucsi);
	ucsi_destroy(udev->ucsi);
	udev->ucsi = NULL;
	mutex_unlock(&udev->state_lock);
	mutex_unlock(&udev->swap_lock);
}

/* ucsi_register() only queues the PPM init, and a failed init leaves no port until the next boot */
static void ucsi_qti_init_check_work(struct work_struct *work)
{
	struct ucsi_dev *udev = container_of(to_delayed_work(work),
			struct ucsi_dev, init_check_work);
	struct ucsi *ucsi;

	mutex_lock(&udev->swap_lock);
	mutex_lock(&udev->state_lock);
	ucsi = udev->ucsi;
	if (!ucsi || atomic_read(&udev->state) != PMIC_GLINK_STATE_UP) {
		mutex_unlock(&udev->state_lock);
		mutex_unlock(&udev->swap_lock);
		return;
	}

	if (delayed_work_pending(&ucsi->work) || work_busy(&ucsi->work.work)) {
		schedule_delayed_work(&udev->init_check_work,
				      msecs_to_jiffies(UCSI_INIT_CHECK_MS));
		mutex_unlock(&udev->state_lock);
		mutex_unlock(&udev->swap_lock);
		return;
	}

	if (ucsi->connector) {
		mutex_unlock(&udev->state_lock);
		mutex_unlock(&udev->swap_lock);
		return;
	}

	if (udev->init_retries >= UCSI_INIT_RETRIES) {
		dev_err(udev->dev, "PPM init failed after %u retries\n",
			udev->init_retries);
		mutex_unlock(&udev->state_lock);
		mutex_unlock(&udev->swap_lock);
		return;
	}

	udev->init_retries++;
	dev_warn(udev->dev, "PPM init failed, registering UCSI again (%u/%u)\n",
		 udev->init_retries, UCSI_INIT_RETRIES);

	ucsi_unregister(ucsi);
	ucsi_destroy(ucsi);
	udev->ucsi = NULL;
	mutex_unlock(&udev->state_lock);
	mutex_unlock(&udev->swap_lock);

	if (atomic_read(&udev->state) == PMIC_GLINK_STATE_UP)
		ucsi_setup(udev);
}

static void ucsi_qti_state_cb(void *priv, enum pmic_glink_state state)
{
	struct ucsi_dev *udev = priv;

	dev_dbg(udev->dev, "state: %d\n", state);

	mutex_lock(&udev->state_lock);
	atomic_set(&udev->state, state);
	mutex_unlock(&udev->state_lock);

	switch (state) {
	case PMIC_GLINK_STATE_DOWN:
		cancel_delayed_work_sync(&udev->init_check_work);
		cancel_work_sync(&udev->setup_work);
		schedule_work(&udev->unregister_work);
		break;
	case PMIC_GLINK_STATE_UP:
		cancel_work_sync(&udev->unregister_work);
		udev->init_retries = 0;
		schedule_work(&udev->setup_work);
		break;
	default:
		break;
	}
}

static int ucsi_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct pmic_glink_client_data client_data;
	struct ucsi_dev *udev;
	u16 version = 0;
	int rc;

	udev = devm_kzalloc(dev, sizeof(*udev), GFP_KERNEL);
	if (!udev)
		return -ENOMEM;

	INIT_WORK(&udev->setup_work, ucsi_qti_setup_work);
	INIT_WORK(&udev->unregister_work, ucsi_qti_unregister_work);
	INIT_DELAYED_WORK(&udev->init_check_work, ucsi_qti_init_check_work);
	INIT_WORK(&udev->notify_work, ucsi_qti_notify_work);
	INIT_WORK(&udev->swap_role_work, ucsi_qti_swap_role_work);
	mutex_init(&udev->swap_lock);
	spin_lock_init(&udev->constat_lock);
	mutex_init(&udev->read_lock);
	mutex_init(&udev->write_lock);
	mutex_init(&udev->state_lock);
	init_completion(&udev->read_ack);
	init_completion(&udev->write_ack);
	init_completion(&udev->sync_write_ack);
	atomic_set(&udev->rx_valid, 0);
	atomic_set(&udev->state, PMIC_GLINK_STATE_UP);

	memset(&client_data, 0, sizeof(client_data));
	client_data.id = MSG_OWNER_UC;
	client_data.name = "ucsi";
	client_data.msg_cb = ucsi_callback;
	client_data.priv = udev;
	client_data.state_cb = ucsi_qti_state_cb;

	udev->dev = dev;
	platform_set_drvdata(pdev, udev);

	udev->client = pmic_glink_register_client(dev, &client_data);
	if (IS_ERR(udev->client)) {
		rc = PTR_ERR(udev->client);
		if (rc != -EPROBE_DEFER)
			dev_err(dev, "Error in registering with pmic_glink rc=%d\n",
				rc);
		return rc;
	}

	rc = ucsi_qti_read(udev, UCSI_VERSION, &version, sizeof(version));
	if (rc < 0)  {
		dev_err(dev, "Error reading version rc=%d\n", rc);
		pmic_glink_unregister_client(udev->client);
		cancel_delayed_work_sync(&udev->init_check_work);
		cancel_work_sync(&udev->setup_work);
		cancel_work_sync(&udev->unregister_work);
		cancel_work_sync(&udev->notify_work);
		cancel_work_sync(&udev->swap_role_work);
		return rc;
	}

	if (version == 0 || version > UCSI_VERSION_2_1) {
		dev_err(dev, "UCSI version %x not supported\n", version);
		pmic_glink_unregister_client(udev->client);
		cancel_delayed_work_sync(&udev->init_check_work);
		cancel_work_sync(&udev->setup_work);
		cancel_work_sync(&udev->unregister_work);
		cancel_work_sync(&udev->notify_work);
		cancel_work_sync(&udev->swap_role_work);
		return -ENODEV;
	}

	dev_info(dev, "UCSI version: %x\n", version);
	udev->ucsi_version = version;

	ucsi_ipc_log = ipc_log_context_create(NUM_LOG_PAGES, "ucsi", 0);
	if (!ucsi_ipc_log)
		dev_warn(dev, "Error in creating ipc_log_context\n");

	udev->debugfs_dir = debugfs_create_dir("ucsi_glink", NULL);
	if (IS_ERR(udev->debugfs_dir)) {
		dev_err(dev, "Failed to create ucsi_glink directory: %ld\n",
			PTR_ERR(udev->debugfs_dir));
		udev->debugfs_dir = NULL;
	} else {
		debugfs_create_bool("remoteproc_timestamp_en", 0600,
				udev->debugfs_dir,
				&udev->remoteproc_timestamp_en);
	}

	rc = ucsi_setup(udev);
	if (rc) {
		debugfs_remove_recursive(udev->debugfs_dir);
		pmic_glink_unregister_client(udev->client);
		/* after the client is gone no glink message can queue work again */
		cancel_delayed_work_sync(&udev->init_check_work);
		cancel_work_sync(&udev->setup_work);
		cancel_work_sync(&udev->unregister_work);
		cancel_work_sync(&udev->notify_work);
		cancel_work_sync(&udev->swap_role_work);
		ipc_log_context_destroy(ucsi_ipc_log);
		ucsi_ipc_log = NULL;
	}

	return rc;
}

static void ucsi_remove(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ucsi_dev *udev = dev_get_drvdata(dev);
	int rc;

	cancel_work_sync(&udev->setup_work);
	cancel_delayed_work_sync(&udev->init_check_work);
	cancel_work_sync(&udev->unregister_work);
	debugfs_remove_recursive(udev->debugfs_dir);
	mutex_lock(&udev->swap_lock);
	mutex_lock(&udev->state_lock);
	if (udev->ucsi) {
		ucsi_unregister(udev->ucsi);
		ucsi_destroy(udev->ucsi);
		udev->ucsi = NULL;
	}
	mutex_unlock(&udev->state_lock);
	mutex_unlock(&udev->swap_lock);

	rc = pmic_glink_unregister_client(udev->client);
	if (rc < 0)
		dev_err(dev, "pmic_glink_unregister_client failed rc=%d\n",
			rc);
	/* No more glink state or message callbacks can queue work now */
	cancel_delayed_work_sync(&udev->init_check_work);
	cancel_work_sync(&udev->setup_work);
	cancel_work_sync(&udev->unregister_work);
	cancel_work_sync(&udev->notify_work);
	cancel_work_sync(&udev->swap_role_work);

	mutex_lock(&ucsi_glink_constat_mutex);
	ucsi_glink_last_constat_valid = false;
	mutex_unlock(&ucsi_glink_constat_mutex);

	ipc_log_context_destroy(ucsi_ipc_log);
	ucsi_ipc_log = NULL;
}

static const struct of_device_id ucsi_match_table[] = {
	{.compatible = "qcom,ucsi-glink"},
	{},
};

static struct platform_driver ucsi_driver = {
	.driver	= {
		.name = "ucsi_glink",
		.of_match_table = ucsi_match_table,
	},
	.probe	= ucsi_probe,
	.remove	= ucsi_remove,
};

module_platform_driver(ucsi_driver);

MODULE_DESCRIPTION("QTI UCSI Glink driver");
MODULE_LICENSE("GPL");
