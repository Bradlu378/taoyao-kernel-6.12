// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#include <linux/kernel.h>
#include <linux/printk.h>
#include <linux/time.h>
#include <linux/timekeeping.h>

#include "mi_disp_print.h"

#define DISP_NAME "mi_disp"

void mi_disp_printk(const char *level, const char *format, ...)
{
	struct va_format vaf;
	va_list args;

	va_start(args, format);
	vaf.fmt = format;
	vaf.va = &args;

	/* the level is a KERN_* prefix that printk parses from the output */
	printk("%s[" DISP_NAME ":%ps] %pV", level,
			__builtin_return_address(0), &vaf);

	va_end(args);
}

void mi_disp_printk_utc(const char *level, const char *format, ...)
{
	struct timespec64 ts;
	struct tm tm;
	struct va_format vaf;
	va_list args;

	ktime_get_real_ts64(&ts);
	time64_to_tm(ts.tv_sec, 0, &tm);

	va_start(args, format);
	vaf.fmt = format;
	vaf.va = &args;

	printk("%s[" DISP_NAME ":%ps][%ld-%02d-%02d %02d:%02d:%02d.%06ld] %pV",
			level, __builtin_return_address(0),
			tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
			tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000,
			&vaf);

	va_end(args);
}
