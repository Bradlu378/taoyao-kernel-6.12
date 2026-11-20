/* SPDX-License-Identifier: GPL-2.0 */
/*
 * drivers/staging/android/ion/ion_trace.h
 *
 * Copyright (C) 2020 Google, Inc.
 *
 * ION buffer allocation tracepoint (ion:ion_stat).
 */

#undef TRACE_SYSTEM
#define TRACE_SYSTEM ion

#if !defined(_ION_TRACE_H) || defined(TRACE_HEADER_MULTI_READ)
#define _ION_TRACE_H

#include <linux/tracepoint.h>

TRACE_EVENT(ion_stat,
	    TP_PROTO(unsigned int buffer_id, long len,
		     unsigned long total_allocated),
	    TP_ARGS(buffer_id, len, total_allocated),
	    TP_STRUCT__entry(__field(unsigned int, buffer_id)
		__field(long, len)
		__field(unsigned long, total_allocated)
	    ),
	    TP_fast_assign(__entry->buffer_id = buffer_id;
		__entry->len = len;
		__entry->total_allocated = total_allocated;
	    ),
	    TP_printk("buffer_id=%u len=%ldB total_allocated=%ldB",
		      __entry->buffer_id,
		      __entry->len,
		      __entry->total_allocated)
	    );

#endif /* _ION_TRACE_H */

/* This part must be outside protection */
#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#define TRACE_INCLUDE_FILE ion_trace
#include <trace/define_trace.h>
