// SPDX-License-Identifier: GPL-2.0-only
/**
 * Copyright Elliptic Labs
 *
 * Elliptic Labs ultrasound IO module for the Qualcomm ADSP: engine messages
 * go out as AFE set-params on ELLIPTIC_PORT_ID, the "Ultrasound Rx/Tx Port"
 * controls start/stop the AFE pseudo ports 0x8001/0x8002. Built into q6_dlkm
 * as on the Xiaomi taoyao 5.4 kernel (CONFIG_ELUS_PROXIMITY).
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/errno.h>

#include <elliptic/elliptic_data_io.h>
#include <elliptic/elliptic_device.h>

#include <dsp/apr_elliptic.h>
#include <dsp/q6afe-v2.h>

#define IO_PING_PONG_BUFFER_SIZE 512
#define AFE_MSM_RX_PSEUDOPORT_ID 0x8001
#define AFE_MSM_TX_PSEUDOPORT_ID 0x8002

int elliptic_data_io_initialize(void)
{
	return 0;
}

int elliptic_data_io_cleanup(void)
{
	return 0;
}
int elliptic_io_open_port(int portid)
{
	if (portid == ULTRASOUND_RX_PORT_ID)
		return afe_start_pseudo_port(AFE_MSM_RX_PSEUDOPORT_ID);
	else
		return afe_start_pseudo_port(AFE_MSM_TX_PSEUDOPORT_ID);
}

int elliptic_io_close_port(int portid)
{
	if (portid == ULTRASOUND_RX_PORT_ID)
		return afe_stop_pseudo_port(AFE_MSM_RX_PSEUDOPORT_ID);
	else
		return afe_stop_pseudo_port(AFE_MSM_TX_PSEUDOPORT_ID);
}

int32_t elliptic_data_io_write(uint32_t message_id, const char *data,
	size_t data_size)
{
	int32_t result = 0;

	/* msm_pcm_routing_acquire_lock(); */

	result = ultrasound_apr_set_parameter(ELLIPTIC_PORT_ID,
		message_id, (u8 *)data,
		(int32_t)data_size);

	/* msm_pcm_routing_release_lock();*/
	return result;
}

int32_t elliptic_data_io_transact(uint32_t message_id, const char *data,
	size_t data_size, char *output_data, size_t output_data_size)
{
	pr_err("%s : unimplemented\n", __func__);
	return -EINVAL;
}
