/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_SOC_QCOM_TAOYAO_PERF_COMPAT_H
#define _LINUX_SOC_QCOM_TAOYAO_PERF_COMPAT_H

#include <linux/types.h>
#include <soc/qcom/dcvs.h>

struct module;

#define TAOYAO_BW_NR_MBPS_ZONES	10

enum taoyao_bw_tunable {
	TAOYAO_BW_GUARD_BAND_MBPS,
	TAOYAO_BW_DECAY_RATE,
	TAOYAO_BW_IO_PERCENT,
	TAOYAO_BW_LOW_POWER_IO_PERCENT,
	TAOYAO_BW_LOW_POWER_DELAY,
	TAOYAO_BW_LOW_POWER_NOTIF_MBPS,
	TAOYAO_BW_BW_STEP,
	TAOYAO_BW_SAMPLE_MS,
	TAOYAO_BW_WINDOW_MS,
	TAOYAO_BW_UP_SCALE,
	TAOYAO_BW_UP_THRES,
	TAOYAO_BW_DOWN_THRES,
	TAOYAO_BW_DOWN_COUNT,
	TAOYAO_BW_HIST_MEMORY,
	TAOYAO_BW_HYST_TRIGGER_COUNT,
	TAOYAO_BW_HYST_LENGTH,
	TAOYAO_BW_IDLE_LENGTH,
	TAOYAO_BW_IDLE_MBPS,
	TAOYAO_BW_MIN_MBPS,
	TAOYAO_BW_USE_AB,
	TAOYAO_BW_AB_SCALE,
	TAOYAO_BW_THROTTLE_ADJ,
	TAOYAO_BW_NR_TUNABLES
};

enum taoyao_l3_tunable {
	TAOYAO_L3_MIN_FREQ,
	TAOYAO_L3_MAX_FREQ,
	TAOYAO_L3_RATIO_CEIL,
	TAOYAO_L3_STALL_FLOOR,
	TAOYAO_L3_NR_TUNABLES
};

struct taoyao_perf_compat_ops {
	struct module *owner;
	int (*register_voter)(const char *name, enum dcvs_hw_type hw_type,
			      enum dcvs_path_type path_type);
	int (*update_votes)(const char *name, struct dcvs_freq *votes,
			    u32 update_mask, enum dcvs_path_type path);
	int (*tunable)(enum dcvs_hw_type hw, enum taoyao_bw_tunable id,
		       u32 *val, bool set);
	int (*mbps_zones)(enum dcvs_hw_type hw, u32 *zones, bool set);
};

struct taoyao_l3_memlat_ops {
	struct module *owner;
	int (*tunable)(unsigned int cluster_cpu, enum taoyao_l3_tunable id,
		       u32 *val, bool set);
};

#if IS_ENABLED(CONFIG_TAOYAO_PERF_COMPAT)
void taoyao_perf_compat_bwmon_ready(enum dcvs_hw_type hw,
				    const struct taoyao_perf_compat_ops *ops);
void taoyao_perf_compat_l3_ready(const struct taoyao_l3_memlat_ops *ops);
bool taoyao_perf_prefer_spread(void);
#else
static inline void
taoyao_perf_compat_bwmon_ready(enum dcvs_hw_type hw,
			       const struct taoyao_perf_compat_ops *ops)
{
}
static inline void
taoyao_perf_compat_l3_ready(const struct taoyao_l3_memlat_ops *ops)
{
}
static inline bool taoyao_perf_prefer_spread(void)
{
	return false;
}
#endif

#endif /* _LINUX_SOC_QCOM_TAOYAO_PERF_COMPAT_H */
