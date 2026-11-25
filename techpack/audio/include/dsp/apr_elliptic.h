/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Elliptic Labs ultrasound virtual proximity sensor: APR/AFE interface.
 *
 * Ported from the Xiaomi taoyao 5.4 kernel (techpack/audio/include/dsp/
 * apr_elliptic.h, CONFIG_ELUS_PROXIMITY). Built into q6_dlkm.
 */
#ifndef __APR_ELLIPTIC_H__
#define __APR_ELLIPTIC_H__

#include <linux/types.h>
#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <dsp/apr_audio-v2.h>
#include <elliptic/elliptic_data_io.h>

#define ELLIPTIC_SET_PARAMS_SIZE			114
#define ELLIPTIC_ULTRASOUND_MODULE_TX			0x0F010201
#define ELLIPTIC_ULTRASOUND_MODULE_RX			0x0FF10202
#define ULTRASOUND_OPCODE				0x0FF10204

/* This need to be updated for all platforms */
#define ELLIPTIC_PORT_ID				AFE_PORT_ID_TX_CODEC_DMA_TX_4

/** Sequence of Elliptic Labs Ultrasound module parameters */
struct afe_ultrasound_set_params_t {
	uint32_t  payload[ELLIPTIC_SET_PARAMS_SIZE];
} __packed;

/** Elliptic APR public  */

int32_t ultrasound_apr_set_parameter(int32_t port_id, uint32_t param_id,
	u8 *user_params, int32_t length);

int32_t elliptic_process_apr_payload(uint32_t *payload, uint32_t apr_payload_size);

int elliptic_notify_gain_change_msg(int component_id, int gaindb);

int elliptic_set_hall_state(int state);

typedef struct afe_ultrasound_state {
	atomic_t us_apr_state;
	void **ptr_apr;
	atomic_t *ptr_status;
	atomic_t *ptr_state;
	wait_queue_head_t *ptr_wait;
	struct mutex *ptr_afe_apr_lock;
	int timeout_ms;
} afe_ultrasound_state_t;

/* AFE state shared with q6afe.c (defined there, like on 5.4) */
extern afe_ultrasound_state_t elus_afe;

#endif /* __APR_ELLIPTIC_H__ */
