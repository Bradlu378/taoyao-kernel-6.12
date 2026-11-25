/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright 2020 Mi
 * Copyright (C) 2021 XiaoMi, Inc.
 *
 * "Qdsp voice model Data" of the Xiaomi taoyao msm-5.4 q6_dlkm.ko: the
 * audio HAL hands a voice model buffer to the ADSP (AFE_PORT_SEND_DATA_CMD).
 */
#ifndef __MODEL_LOADER_H__
#define __MODEL_LOADER_H__

#include <linux/types.h>

struct qdsp_data_state {
	int voice_model_state;
};

/* the 64-bit layout the stock HAL writes into the bytes control */
struct model_info {
	void *data;
	uint32_t len;
};

struct voice_sound_model {
	dma_addr_t  phys;
	void  *data;
	size_t  size; /* size of buffer */
	void  *dma_buf;
	uint32_t  mem_map_handle;
};

unsigned int send_data_add_component_controls(void *component);

#endif /* __MODEL_LOADER_H__ */
