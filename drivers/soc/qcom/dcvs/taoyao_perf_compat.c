// SPDX-License-Identifier: GPL-2.0-only
/*
 * Legacy msm-5.4 bus bandwidth devfreq and WALT sysctl compatibility
 * for unmodified Xiaomi SM7325 (taoyao) vendor PowerHAL configurations.
 */

#define pr_fmt(fmt) "taoyao-perf-compat: " fmt

#include <linux/bitops.h>
#include <linux/cpu.h>
#include <linux/devfreq.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/pm_qos.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/soc/qcom/taoyao_perf_compat.h>
#include <linux/sysctl.h>
#include <linux/sysfs.h>
#include <soc/qcom/dcvs.h>
#include <soc/qcom/of_common.h>

/* struct devfreq_governor and DEVFREQ_GOV_*: the devfreq-internal header */
#include "../../../devfreq/governor.h"

#define TPC_COMPATIBLE		"xiaomi,taoyao-bw-compat"
#define TPC_GOVERNOR		"bw_hwmon"
/* bus_dcvs keeps these pointers (dcvs.c qcom_dcvs_register_voter) */
#define TPC_VOTER		"taoyao-perf-compat"
#define TPC_L3_VOTER		"taoyao-perf-l3"
/* 5.4 polling_interval: devfreq_icc.c 500 ms, governor_bw_hwmon.c 10..500 */
#define TPC_POLL_DEFAULT_MS	500U
#define TPC_POLL_MIN_MS		10U
#define TPC_POLL_MAX_MS		500U
#define TPC_DDR_TYPE_LPDDR4X	7
/* Vendor post_boot baseline floor on cpu-cpu-llcc-bw (300 MHz OPP) */
#define TPC_LLCC_IDLE_MBPS	4577UL
/* SM7325 EPSS L3 frequencies for PowerHAL boosts and memlat compat nodes */
#define TPC_L3_BASE_MIN_KHZ	300000U
#define TPC_L3_BOOST_FULL_KHZ	1516800U
#define TPC_L3_BOOST_RESTR_KHZ	1190400U
#define TPC_NR_L3_CLUSTERS	3
/* Blocks Gold/Prime/Silver power collapse (>900 us) during touch/launch bursts */
#define TPC_BUSY_HYST_LAT_US	900

struct tpc_tunable_spec {
	u32 min;
	u32 max;
	u32 def;
};

struct tpc_l3_cluster {
	unsigned int			cpu;
	const char			*dir_name;
	const char			*mon_name;
	struct kobject			*dir_kobj;
	struct kobject			mon_kobj;
	bool				mon_inited;
	u32				tunable[TAOYAO_L3_NR_TUNABLES];
	DECLARE_BITMAP(written, TAOYAO_L3_NR_TUNABLES);
};

struct tpc_bus {
	struct device			*dev;
	struct devfreq			*df;
	struct devfreq_dev_profile	profile;
	enum dcvs_hw_type		hw;
	u32				width;		/* bytes, qcom,bus-width */
	unsigned long			min_mbps;	/* lowest OPP */
	unsigned long			req_mbps;	/* latest devfreq target */
	u32				floor_khz;	/* wanted vote, 0 = none */
	bool				voter;		/* registered on bus_dcvs */
	bool				synced;
	bool				warned;
	u32				tunable[TAOYAO_BW_NR_TUNABLES];
	DECLARE_BITMAP(tunable_written, TAOYAO_BW_NR_TUNABLES);
	u32				mbps_zones[TAOYAO_BW_NR_MBPS_ZONES];
	bool				mbps_zones_written;
};

/*
 * tpc_lock guards everything below and every field of struct tpc_bus but
 * the constant ones. Order: devfreq->lock, then tpc_lock, then the
 * bus_dcvs voter_lock or the bwmon list_lock.
 */
static DEFINE_MUTEX(tpc_lock);
static struct tpc_bus *tpc_buses[NUM_DCVS_HW_TYPES];
static const struct taoyao_perf_compat_ops *tpc_ops[NUM_DCVS_HW_TYPES];
static const struct taoyao_l3_memlat_ops *tpc_l3_ops;
static struct ctl_table_header *tpc_sysctl;
static struct kobject *tpc_kobj;
static struct kobject *tpc_memlat_kobj;
static struct dev_pm_qos_request tpc_cpu_hyst_qos[NR_CPUS];
static bool tpc_hyst_qos_inited;
static bool tpc_l3_voter;
static u32 tpc_l3_floor_khz;
static u32 tpc_l3_voted_khz;
static bool tpc_prefer_spread_active;
static int tpc_sched_boost;

static struct tpc_l3_cluster tpc_l3_clusters[TPC_NR_L3_CLUSTERS] = {
	{
		.cpu = 0,
		.dir_name = "c0_memlat",
		.mon_name = "cpu0-cpu-l3-lat",
		.tunable = {
			[TAOYAO_L3_MIN_FREQ] = TPC_L3_BASE_MIN_KHZ,
			[TAOYAO_L3_MAX_FREQ] = TPC_L3_BOOST_FULL_KHZ,
			[TAOYAO_L3_RATIO_CEIL] = 400U,
			[TAOYAO_L3_STALL_FLOOR] = 0U,
		},
	},
	{
		.cpu = 4,
		.dir_name = "c4_memlat",
		.mon_name = "cpu4-cpu-l3-lat",
		.tunable = {
			[TAOYAO_L3_MIN_FREQ] = TPC_L3_BASE_MIN_KHZ,
			[TAOYAO_L3_MAX_FREQ] = TPC_L3_BOOST_FULL_KHZ,
			[TAOYAO_L3_RATIO_CEIL] = 4000U,
			[TAOYAO_L3_STALL_FLOOR] = 0U,
		},
	},
	{
		.cpu = 7,
		.dir_name = "c7_memlat",
		.mon_name = "cpu7-cpu-l3-lat",
		.tunable = {
			[TAOYAO_L3_MIN_FREQ] = TPC_L3_BASE_MIN_KHZ,
			[TAOYAO_L3_MAX_FREQ] = TPC_L3_BOOST_FULL_KHZ,
			[TAOYAO_L3_RATIO_CEIL] = 20000U,
			[TAOYAO_L3_STALL_FLOOR] = 0U,
		},
	},
};

bool taoyao_perf_prefer_spread(void)
{
	return READ_ONCE(tpc_prefer_spread_active);
}
EXPORT_SYMBOL_GPL(taoyao_perf_prefer_spread);

static const char * const tpc_hw_name[NUM_DCVS_HW_TYPES] = {
	[DCVS_DDR]	= "DDR",
	[DCVS_LLCC]	= "LLCC",
};

/* Bounds and defaults matching 6.12 bwmon.c and 5.4 governor_bw_hwmon.c */
static const struct tpc_tunable_spec tpc_tunable_specs[TAOYAO_BW_NR_TUNABLES] = {
	[TAOYAO_BW_GUARD_BAND_MBPS]	= {    0U,  2000U,  100U },
	[TAOYAO_BW_DECAY_RATE]		= {    0U,   100U,   90U },
	[TAOYAO_BW_IO_PERCENT]		= {    1U,   400U,   16U },
	[TAOYAO_BW_LOW_POWER_IO_PERCENT] = {   1U,   400U,   16U },
	[TAOYAO_BW_LOW_POWER_DELAY]	= {    0U,  5000U,    0U },
	[TAOYAO_BW_LOW_POWER_NOTIF_MBPS] = {   0U, 10000U,    0U },
	[TAOYAO_BW_BW_STEP]		= {   50U,  1000U,  190U },
	[TAOYAO_BW_SAMPLE_MS]		= {    1U,    50U,   50U },
	[TAOYAO_BW_WINDOW_MS]		= {    8U,  1000U,   50U },
	[TAOYAO_BW_UP_SCALE]		= {    0U,   500U,    0U },
	[TAOYAO_BW_UP_THRES]		= {    1U,   100U,   10U },
	[TAOYAO_BW_DOWN_THRES]		= {    0U,    90U,    0U },
	[TAOYAO_BW_DOWN_COUNT]		= {    0U,    90U,    3U },
	[TAOYAO_BW_HIST_MEMORY]		= {    0U,    90U,    0U },
	[TAOYAO_BW_HYST_TRIGGER_COUNT]	= {    0U,    90U,    3U },
	[TAOYAO_BW_HYST_LENGTH]		= {    0U,    90U,    0U },
	[TAOYAO_BW_IDLE_LENGTH]		= {    0U,    90U,    0U },
	[TAOYAO_BW_IDLE_MBPS]		= {    0U, 10000U,  400U },
	[TAOYAO_BW_MIN_MBPS]		= {    0U, 10000U, 1500U },
	[TAOYAO_BW_USE_AB]		= {    0U,     1U,    0U },
	[TAOYAO_BW_AB_SCALE]		= {    0U,   200U,  100U },
	[TAOYAO_BW_THROTTLE_ADJ]	= {    0U,    31U,    0U },
};

/* ------------------------------------------------------------------ */
/* bus_dcvs and bwmon                                                 */

/* registers the floor voter once bwmon is up; false: no vote possible */
static bool tpc_voter(struct tpc_bus *bus)
{
	const struct taoyao_perf_compat_ops *ops = tpc_ops[bus->hw];
	int ret;

	lockdep_assert_held(&tpc_lock);

	if (!ops)
		return false;
	if (bus->voter)
		return true;

	ret = ops->register_voter(TPC_VOTER, bus->hw, DCVS_SLOW_PATH);
	if (ret < 0) {
		dev_err_ratelimited(bus->dev,
				    "cannot register on bus_dcvs %s: %d\n",
				    tpc_hw_name[bus->hw], ret);
		return false;
	}
	bus->voter = true;
	return true;
}

static void tpc_vote(struct tpc_bus *bus)
{
	struct dcvs_freq vote = {
		.ib = bus->floor_khz,
		.ab = 0,
		.hw_type = bus->hw,
	};
	int ret;

	lockdep_assert_held(&tpc_lock);

	if (!tpc_voter(bus)) {
		if (!tpc_ops[bus->hw] && bus->floor_khz && !bus->warned) {
			bus->warned = true;
			dev_warn(bus->dev,
				 "bus_dcvs %s is not up yet: floor %u kHz kept until bwmon has probed\n",
				 tpc_hw_name[bus->hw], bus->floor_khz);
		}
		return;
	}

	/* one slot, votes[0], as bwmon votes (bwmon.c) */
	ret = tpc_ops[bus->hw]->update_votes(TPC_VOTER, &vote, BIT(0),
					     DCVS_SLOW_PATH);
	if (ret < 0)
		dev_err_ratelimited(bus->dev, "floor %u kHz on bus_dcvs %s: %d\n",
				    bus->floor_khz, tpc_hw_name[bus->hw], ret);
}

static u32 tpc_effective_l3_khz(void)
{
	u32 compat_floor = 0, compat_ceil = 0;
	int i;

	for (i = 0; i < TPC_NR_L3_CLUSTERS; i++) {
		u32 min_f = tpc_l3_clusters[i].tunable[TAOYAO_L3_MIN_FREQ];
		u32 max_f = tpc_l3_clusters[i].tunable[TAOYAO_L3_MAX_FREQ];

		if (min_f > TPC_L3_BASE_MIN_KHZ)
			compat_floor = max(compat_floor, min_f);
		compat_ceil = max(compat_ceil, max_f);
	}

	if (!compat_ceil)
		compat_ceil = TPC_L3_BOOST_FULL_KHZ;

	return min(max(tpc_l3_floor_khz, compat_floor), compat_ceil);
}

static void tpc_vote_l3(void)
{
	const struct taoyao_perf_compat_ops *ops = tpc_ops[DCVS_DDR] ?
						   tpc_ops[DCVS_DDR] :
						   tpc_ops[DCVS_LLCC];
	u32 target_khz = tpc_effective_l3_khz();
	struct dcvs_freq vote = {
		.ib = target_khz,
		.ab = 0,
		.hw_type = DCVS_L3,
	};
	int ret;

	lockdep_assert_held(&tpc_lock);

	if (!ops)
		return;

	if (!tpc_l3_voter) {
		if (!target_khz)
			return;
		ret = ops->register_voter(TPC_L3_VOTER, DCVS_L3, DCVS_SLOW_PATH);
		if (ret < 0) {
			pr_err_ratelimited("cannot register on bus_dcvs L3: %d\n",
					   ret);
			return;
		}
		tpc_l3_voter = true;
	} else if (target_khz == tpc_l3_voted_khz) {
		return;
	}

	ret = ops->update_votes(TPC_L3_VOTER, &vote, BIT(0), DCVS_SLOW_PATH);
	if (ret < 0)
		pr_err_ratelimited("floor %u kHz on bus_dcvs L3: %d\n",
				   target_khz, ret);
	else
		tpc_l3_voted_khz = target_khz;
}

static void tpc_sync_l3(void)
{
	unsigned long id;
	int i, ret;
	u32 val;

	lockdep_assert_held(&tpc_lock);

	if (!tpc_l3_ops)
		return;

	for (i = 0; i < TPC_NR_L3_CLUSTERS; i++) {
		struct tpc_l3_cluster *cl = &tpc_l3_clusters[i];

		for_each_set_bit(id, cl->written, TAOYAO_L3_NR_TUNABLES) {
			val = cl->tunable[id];
			ret = tpc_l3_ops->tunable(cl->cpu, id, &val, true);
			if (!ret)
				cl->tunable[id] = val;
		}
	}
}

static u32 tpc_bus_floor_khz(const struct tpc_bus *bus)
{
	unsigned long mbps = bus->req_mbps;

	if (mbps <= bus->min_mbps)
		return 0;
	/*
	 * Vendor post_boot leaves cpu-cpu-llcc-bw min_freq at 4000 (4577 MB/s,
	 * 300 MHz OPP) permanently. Treat that baseline as unpinned outside
	 * active sched_boost windows so bwmon/memlat can scale LLCC down to
	 * 150 MHz / idle while preserving 600+ MHz interaction/launch boosts.
	 */
	if (bus->hw == DCVS_LLCC && mbps <= TPC_LLCC_IDLE_MBPS &&
	    READ_ONCE(tpc_sched_boost) <= 0)
		return 0;

	return DIV_ROUND_UP_ULL((u64)mbps * SZ_1M, 1000ULL * bus->width);
}

/* applies what was stored once the bus and its bwmon are both there */
static void tpc_sync(struct tpc_bus *bus)
{
	const struct taoyao_perf_compat_ops *ops = tpc_ops[bus->hw];
	unsigned long id;
	u32 val;
	int ret;

	lockdep_assert_held(&tpc_lock);

	if (!ops || !bus->df)
		return;

	/* a registered voter starts at 0: only a floor needs a vote */
	if (bus->floor_khz)
		tpc_vote(bus);
	else
		tpc_voter(bus);

	for_each_set_bit(id, bus->tunable_written, TAOYAO_BW_NR_TUNABLES) {
		val = bus->tunable[id];
		ret = ops->tunable(bus->hw, id, &val, true);
		if (!ret)
			bus->tunable[id] = val;
		else if (ret != -EOPNOTSUPP)
			dev_err(bus->dev, "bwmon tunable %lu on %s: %d\n", id,
				tpc_hw_name[bus->hw], ret);
	}

	if (bus->mbps_zones_written && ops->mbps_zones) {
		ret = ops->mbps_zones(bus->hw, bus->mbps_zones, true);
		if (ret < 0)
			dev_err(bus->dev, "bwmon mbps_zones on %s: %d\n",
				tpc_hw_name[bus->hw], ret);
	}

	if (!bus->synced) {
		bus->synced = true;
		dev_info(bus->dev, "bwmon %s is up: %s, floor %u kHz\n",
			 tpc_hw_name[bus->hw],
			 bus->voter ? "voter on bus_dcvs" : "no bus_dcvs voter",
			 bus->floor_khz);
	}
}

/**
 * taoyao_perf_compat_bwmon_ready() - bwmon.ko has probed for a bus
 * @hw:		the bus of that bwmon
 * @ops:	the bus_dcvs and bwmon functions, from bwmon.ko
 *
 * Called at the end of a successful bwmon probe, so bus_dcvs is up (bwmon
 * has registered its own voter) and the bwmon node is on its list. The
 * module of @ops is pinned: the compat keeps calling into it.
 */
void taoyao_perf_compat_bwmon_ready(enum dcvs_hw_type hw,
				    const struct taoyao_perf_compat_ops *ops)
{
	if (hw >= NUM_DCVS_HW_TYPES || !tpc_hw_name[hw] || !ops ||
	    !ops->register_voter || !ops->update_votes || !ops->tunable)
		return;

	mutex_lock(&tpc_lock);
	if (!tpc_ops[hw] && try_module_get(ops->owner)) {
		tpc_ops[hw] = ops;
		if (tpc_buses[hw])
			tpc_sync(tpc_buses[hw]);
		tpc_vote_l3();
	}
	mutex_unlock(&tpc_lock);
}
EXPORT_SYMBOL_GPL(taoyao_perf_compat_bwmon_ready);

void taoyao_perf_compat_l3_ready(const struct taoyao_l3_memlat_ops *ops)
{
	if (!ops || !ops->tunable)
		return;

	mutex_lock(&tpc_lock);
	if (!tpc_l3_ops && try_module_get(ops->owner)) {
		tpc_l3_ops = ops;
		tpc_sync_l3();
		tpc_vote_l3();
	}
	mutex_unlock(&tpc_lock);
}
EXPORT_SYMBOL_GPL(taoyao_perf_compat_l3_ready);

/* ------------------------------------------------------------------ */
/* devfreq device and the bw_hwmon governor                           */

static int tpc_target(struct device *dev, unsigned long *freq, u32 flags)
{
	struct tpc_bus *bus = dev_get_drvdata(dev);
	struct dev_pm_opp *opp;
	u32 khz;

	opp = devfreq_recommended_opp(dev, freq, flags);
	if (IS_ERR(opp))
		return PTR_ERR(opp);
	dev_pm_opp_put(opp);

	mutex_lock(&tpc_lock);
	bus->req_mbps = *freq;
	khz = tpc_bus_floor_khz(bus);
	if (khz != bus->floor_khz) {
		bus->floor_khz = khz;
		tpc_vote(bus);
	}
	mutex_unlock(&tpc_lock);

	/* a failed vote is logged; the floor stays the one asked for */
	return 0;
}

static ssize_t tpc_tunable_show(struct device *dev, enum taoyao_bw_tunable id,
				char *buf)
{
	struct tpc_bus *bus = dev_get_drvdata(dev->parent);
	const struct taoyao_perf_compat_ops *ops;
	u32 val;

	mutex_lock(&tpc_lock);
	val = bus->tunable[id];
	ops = tpc_ops[bus->hw];
	if (ops && ops->tunable(bus->hw, id, &val, false) < 0)
		val = bus->tunable[id];
	mutex_unlock(&tpc_lock);

	return sysfs_emit(buf, "%u\n", val);
}

static ssize_t tpc_tunable_store(struct device *dev, enum taoyao_bw_tunable id,
				 const char *buf, size_t count)
{
	const struct tpc_tunable_spec *spec = &tpc_tunable_specs[id];
	struct tpc_bus *bus = dev_get_drvdata(dev->parent);
	const struct taoyao_perf_compat_ops *ops;
	u32 val;
	int ret, in;

	ret = kstrtoint(buf, 10, &in);
	if (ret < 0)
		return ret;
	if (in <= (int)spec->min)
		val = spec->min;
	else
		val = min((u32)in, spec->max);
	if (bus->hw == DCVS_DDR && id == TAOYAO_BW_IO_PERCENT)
		val = min(val, 68U);

	mutex_lock(&tpc_lock);
	bus->tunable[id] = val;
	__set_bit(id, bus->tunable_written);
	ops = tpc_ops[bus->hw];
	if (ops) {
		ret = ops->tunable(bus->hw, id, &val, true);
		if (!ret)
			bus->tunable[id] = val;
		else if (ret != -EOPNOTSUPP)
			dev_err_ratelimited(bus->dev,
					    "bwmon tunable %d on %s: %d\n",
					    id, tpc_hw_name[bus->hw], ret);
	}
	mutex_unlock(&tpc_lock);

	return count;
}

static ssize_t mbps_zones_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct tpc_bus *bus = dev_get_drvdata(dev->parent);
	const struct taoyao_perf_compat_ops *ops;
	u32 zones[TAOYAO_BW_NR_MBPS_ZONES];
	ssize_t len = 0;
	unsigned int i;

	mutex_lock(&tpc_lock);
	memcpy(zones, bus->mbps_zones, sizeof(zones));
	ops = tpc_ops[bus->hw];
	if (ops && ops->mbps_zones && ops->mbps_zones(bus->hw, zones, false) < 0)
		memcpy(zones, bus->mbps_zones, sizeof(zones));
	mutex_unlock(&tpc_lock);

	for (i = 0; i < TAOYAO_BW_NR_MBPS_ZONES && (i == 0 || zones[i]); i++)
		len += sysfs_emit_at(buf, len, "%u ", zones[i]);
	len += sysfs_emit_at(buf, len, "\n");

	return len;
}

static ssize_t mbps_zones_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct tpc_bus *bus = dev_get_drvdata(dev->parent);
	const struct taoyao_perf_compat_ops *ops;
	u32 zones[TAOYAO_BW_NR_MBPS_ZONES] = { 0 };
	int ret, numvals, i;
	char **strlist;

	strlist = argv_split(GFP_KERNEL, buf, &numvals);
	if (!strlist)
		return -ENOMEM;

	numvals = min(numvals, TAOYAO_BW_NR_MBPS_ZONES - 1);
	for (i = 0; i < numvals; i++) {
		ret = kstrtou32(strlist[i], 10, &zones[i]);
		if (ret < 0) {
			argv_free(strlist);
			return ret;
		}
	}
	argv_free(strlist);

	mutex_lock(&tpc_lock);
	memcpy(bus->mbps_zones, zones, sizeof(bus->mbps_zones));
	bus->mbps_zones_written = true;
	ops = tpc_ops[bus->hw];
	if (ops && ops->mbps_zones) {
		ret = ops->mbps_zones(bus->hw, bus->mbps_zones, true);
		if (ret < 0)
			dev_err_ratelimited(bus->dev,
					    "bwmon mbps_zones on %s: %d\n",
					    tpc_hw_name[bus->hw], ret);
	}
	mutex_unlock(&tpc_lock);

	return count;
}
static DEVICE_ATTR_RW(mbps_zones);

#define TPC_TUNABLE_ATTR(_name, _id)					\
static ssize_t _name##_show(struct device *dev,				\
			    struct device_attribute *attr, char *buf)	\
{									\
	return tpc_tunable_show(dev, _id, buf);				\
}									\
static ssize_t _name##_store(struct device *dev,			\
			     struct device_attribute *attr,		\
			     const char *buf, size_t count)		\
{									\
	return tpc_tunable_store(dev, _id, buf, count);			\
}									\
static DEVICE_ATTR_RW(_name)

TPC_TUNABLE_ATTR(guard_band_mbps, TAOYAO_BW_GUARD_BAND_MBPS);
TPC_TUNABLE_ATTR(decay_rate, TAOYAO_BW_DECAY_RATE);
TPC_TUNABLE_ATTR(io_percent, TAOYAO_BW_IO_PERCENT);
TPC_TUNABLE_ATTR(low_power_io_percent, TAOYAO_BW_LOW_POWER_IO_PERCENT);
TPC_TUNABLE_ATTR(low_power_delay, TAOYAO_BW_LOW_POWER_DELAY);
TPC_TUNABLE_ATTR(low_power_notif_mbps, TAOYAO_BW_LOW_POWER_NOTIF_MBPS);
TPC_TUNABLE_ATTR(bw_step, TAOYAO_BW_BW_STEP);
TPC_TUNABLE_ATTR(sample_ms, TAOYAO_BW_SAMPLE_MS);
TPC_TUNABLE_ATTR(window_ms, TAOYAO_BW_WINDOW_MS);
TPC_TUNABLE_ATTR(up_scale, TAOYAO_BW_UP_SCALE);
TPC_TUNABLE_ATTR(up_thres, TAOYAO_BW_UP_THRES);
TPC_TUNABLE_ATTR(down_thres, TAOYAO_BW_DOWN_THRES);
TPC_TUNABLE_ATTR(down_count, TAOYAO_BW_DOWN_COUNT);
TPC_TUNABLE_ATTR(hist_memory, TAOYAO_BW_HIST_MEMORY);
TPC_TUNABLE_ATTR(hyst_trigger_count, TAOYAO_BW_HYST_TRIGGER_COUNT);
TPC_TUNABLE_ATTR(hyst_length, TAOYAO_BW_HYST_LENGTH);
TPC_TUNABLE_ATTR(idle_length, TAOYAO_BW_IDLE_LENGTH);
TPC_TUNABLE_ATTR(idle_mbps, TAOYAO_BW_IDLE_MBPS);
TPC_TUNABLE_ATTR(min_mbps, TAOYAO_BW_MIN_MBPS);
TPC_TUNABLE_ATTR(use_ab, TAOYAO_BW_USE_AB);
TPC_TUNABLE_ATTR(ab_scale, TAOYAO_BW_AB_SCALE);
TPC_TUNABLE_ATTR(throttle_adj, TAOYAO_BW_THROTTLE_ADJ);

static struct attribute *tpc_bw_hwmon_attrs[] = {
	&dev_attr_guard_band_mbps.attr,
	&dev_attr_decay_rate.attr,
	&dev_attr_io_percent.attr,
	&dev_attr_low_power_io_percent.attr,
	&dev_attr_low_power_delay.attr,
	&dev_attr_low_power_notif_mbps.attr,
	&dev_attr_bw_step.attr,
	&dev_attr_sample_ms.attr,
	&dev_attr_window_ms.attr,
	&dev_attr_up_scale.attr,
	&dev_attr_up_thres.attr,
	&dev_attr_down_thres.attr,
	&dev_attr_down_count.attr,
	&dev_attr_hist_memory.attr,
	&dev_attr_hyst_trigger_count.attr,
	&dev_attr_hyst_length.attr,
	&dev_attr_idle_length.attr,
	&dev_attr_idle_mbps.attr,
	&dev_attr_min_mbps.attr,
	&dev_attr_use_ab.attr,
	&dev_attr_ab_scale.attr,
	&dev_attr_throttle_adj.attr,
	&dev_attr_mbps_zones.attr,
	NULL
};

/* <devfreq>/bw_hwmon/, the group name of the 5.4 governor */
static const struct attribute_group tpc_bw_hwmon_group = {
	.name	= TPC_GOVERNOR,
	.attrs	= tpc_bw_hwmon_attrs,
};

/* min_freq (PM QoS) alone sets the floor: the core raises 0 to it */
static int tpc_gov_get_target_freq(struct devfreq *df, unsigned long *freq)
{
	*freq = 0;
	return 0;
}

static int tpc_gov_event(struct devfreq *df, unsigned int event, void *data)
{
	int ret;

	switch (event) {
	case DEVFREQ_GOV_START:
		/* only the compat devices, whose data and target are ours */
		if (df->profile->target != tpc_target)
			return -EINVAL;
		ret = sysfs_create_group(&df->dev.kobj, &tpc_bw_hwmon_group);
		if (ret)
			return ret;
		mutex_lock(&df->lock);
		ret = update_devfreq(df);
		mutex_unlock(&df->lock);
		if (ret)
			dev_warn(&df->dev, "first update: %d\n", ret);
		return 0;
	case DEVFREQ_GOV_STOP:
		/* after device_del() the group is gone with the kobject */
		if (df->dev.kobj.sd)
			sysfs_remove_group(&df->dev.kobj, &tpc_bw_hwmon_group);
		return 0;
	case DEVFREQ_GOV_UPDATE_INTERVAL:
		if (df->profile->target != tpc_target)
			return -EINVAL;
		/*
		 * polling_interval: kept in the 5.4 range, nothing polls. Not
		 * devfreq_update_interval(): it would queue df->work, which
		 * only devfreq_monitor_start() sets up and this never calls.
		 */
		mutex_lock(&df->lock);
		df->profile->polling_ms = clamp(*(unsigned int *)data,
						TPC_POLL_MIN_MS, TPC_POLL_MAX_MS);
		mutex_unlock(&df->lock);
		return 0;
	default:
		return 0;
	}
}

static struct devfreq_governor tpc_governor = {
	.name		= TPC_GOVERNOR,
	/* <devfreq>/polling_interval, which the ROM post_boot writes */
	.attrs		= DEVFREQ_GOV_ATTR_POLLING_INTERVAL,
	.flags		= DEVFREQ_GOV_FLAG_IMMUTABLE,
	.get_target_freq = tpc_gov_get_target_freq,
	.event_handler	= tpc_gov_event,
};

static int tpc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct dev_pm_opp *opp;
	struct tpc_bus *bus;
	struct devfreq *df;
	unsigned long freq;
	unsigned int i;
	u32 hw, supported;
	int ret, ddr;

	if (of_property_read_u32(np, QCOM_DCVS_HW_PROP, &hw) ||
	    hw >= NUM_DCVS_HW_TYPES || !tpc_hw_name[hw]) {
		dev_err(dev, QCOM_DCVS_HW_PROP " must be DDR (0) or LLCC (1)\n");
		return -EINVAL;
	}

	bus = devm_kzalloc(dev, sizeof(*bus), GFP_KERNEL);
	if (!bus)
		return -ENOMEM;
	bus->dev = dev;
	bus->hw = hw;
	if (of_property_read_u32(np, QCOM_DCVS_WIDTH_PROP, &bus->width) ||
	    !bus->width) {
		dev_err(dev, "no " QCOM_DCVS_WIDTH_PROP "\n");
		return -EINVAL;
	}
	for (i = 0; i < TAOYAO_BW_NR_TUNABLES; i++)
		bus->tunable[i] = tpc_tunable_specs[i].def;

	/* Select LPDDR4X vs LPDDR5 OPP table from /memory ddr_device_type */
	if (hw == DCVS_DDR) {
		ddr = of_fdt_get_ddrtype();
		if (ddr < 0 || ddr > 31) {
			dev_warn(dev, "no ddr_device_type in /memory (%d), using the LPDDR4X table\n",
				 ddr);
			ddr = TPC_DDR_TYPE_LPDDR4X;
		}
		supported = BIT(ddr);
		ret = devm_pm_opp_set_supported_hw(dev, &supported, 1);
		if (ret < 0)
			return dev_err_probe(dev, ret, "OPP supported-hw\n");
	}

	ret = devm_pm_opp_of_add_table(dev);
	if (ret < 0)
		return dev_err_probe(dev, ret, "OPP table\n");

	freq = 0;
	opp = dev_pm_opp_find_freq_ceil(dev, &freq);
	if (IS_ERR(opp))
		return dev_err_probe(dev, PTR_ERR(opp), "empty OPP table\n");
	dev_pm_opp_put(opp);

	bus->min_mbps = freq;
	/* an exact level, or devfreq_update_status() cannot find it */
	bus->profile.initial_freq = freq;
	bus->profile.target = tpc_target;
	/* only shown: no monitor is started (tpc_gov_event) */
	bus->profile.polling_ms = TPC_POLL_DEFAULT_MS;
	platform_set_drvdata(pdev, bus);

	mutex_lock(&tpc_lock);
	if (tpc_buses[hw]) {
		mutex_unlock(&tpc_lock);
		dev_err(dev, "a second node for bus %s\n", tpc_hw_name[hw]);
		return -EBUSY;
	}
	tpc_buses[hw] = bus;
	mutex_unlock(&tpc_lock);

	/* named after dev: .../soc:qcom,cpu-cpu-llcc-bw/devfreq/soc:qcom,... */
	df = devm_devfreq_add_device(dev, &bus->profile, TPC_GOVERNOR, NULL);
	if (IS_ERR(df)) {
		mutex_lock(&tpc_lock);
		tpc_buses[hw] = NULL;
		mutex_unlock(&tpc_lock);
		return dev_err_probe(dev, PTR_ERR(df), "devfreq\n");
	}

	mutex_lock(&tpc_lock);
	bus->df = df;
	tpc_sync(bus);
	mutex_unlock(&tpc_lock);

	dev_info(dev, "5.4 power HAL node: %d levels from %lu MB/s, floors go to bus_dcvs %s\n",
		 dev_pm_opp_get_opp_count(dev), bus->min_mbps, tpc_hw_name[hw]);
	return 0;
}

static const struct of_device_id tpc_match[] = {
	{ .compatible = TPC_COMPATIBLE },
	{ }
};

static struct platform_driver tpc_driver = {
	.probe	= tpc_probe,
	.driver	= {
		.name			= "taoyao-perf-compat",
		.of_match_table		= tpc_match,
		/* the voter and the stored values are global */
		.suppress_bind_attrs	= true,
	},
};

/* ------------------------------------------------------------------ */
/* /sys/kernel/taoyao/perf_compat readiness indicator                 */

static ssize_t perf_compat_show(struct kobject *kobj,
				struct kobj_attribute *attr, char *buf)
{
	bool ready;

	mutex_lock(&tpc_lock);
	ready = tpc_sysctl &&
		tpc_ops[DCVS_DDR] && tpc_ops[DCVS_LLCC] &&
		tpc_buses[DCVS_DDR] && tpc_buses[DCVS_DDR]->df &&
		tpc_buses[DCVS_DDR]->synced && tpc_buses[DCVS_DDR]->voter &&
		tpc_buses[DCVS_LLCC] && tpc_buses[DCVS_LLCC]->df &&
		tpc_buses[DCVS_LLCC]->synced && tpc_buses[DCVS_LLCC]->voter;
	mutex_unlock(&tpc_lock);

	return sysfs_emit(buf, "%d\n", ready ? 1 : 0);
}

static struct kobj_attribute tpc_perf_compat_attr = __ATTR_RO(perf_compat);

static const struct attribute * const tpc_sysfs_attrs[] = {
	&tpc_perf_compat_attr.attr,
	NULL,
};

/* ------------------------------------------------------------------ */
/* /proc/sys/kernel WALT stubs                                        */

/*
 * Legacy msm-5.4 WALT / scheduler sysctl stubs consumed by SM7325 vendor
 * PowerHAL boost configurations (perfd / powerhint.json).
 */
static int tpc_sched_prefer_spread;
static int tpc_sched_busy_hyst_ns;
static int tpc_sched_busy_hyst_enable_cpus;
static int tpc_sched_min_task_util_for_boost = 51;
static int tpc_sched_min_task_util_for_coloc = 35;
static int tpc_sched_upmigrate[2] = { 95, 85 };
static int tpc_sched_downmigrate[2] = { 85, 75 };
static int tpc_sched_group_upmigrate = 100;
static int tpc_sched_group_downmigrate = 95;
static unsigned int tpc_sched_coloc_downmigrate_ns;
static int tpc_sched_coloc_busy_hyst_enable_cpus = 112;
static int tpc_sched_sync_hint_enable = 1;
static unsigned int tpc_sched_ravg_window_nr_ticks = 4;
static int tpc_walt_rtg_cfs_boost_prio = 99;
static int tpc_sched_force_lb_enable = 1;
static int tpc_sched_min_granularity_ns = 3000000;
static int tpc_sched_walt_rotate_big_tasks;
static int tpc_sched_asymcap_boost = 1;

static const int tpc_neg_three = -3;
static const int tpc_three = 3;
static const int tpc_255 = 255;
static const int tpc_1024 = 1024;
static const int tpc_ns_per_sec = NSEC_PER_SEC;
static const int tpc_cfs_boost_prio_min = 99;
static const int tpc_cfs_boost_prio_max = 119;
static const int tpc_min_granularity_min = 100000;

static int tpc_prefer_spread_handler(const struct ctl_table *table, int write,
				     void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dointvec_minmax(table, write, buffer, lenp, ppos);

	if (ret || !write)
		return ret;

	mutex_lock(&tpc_lock);
	WRITE_ONCE(tpc_prefer_spread_active,
		   READ_ONCE(tpc_sched_prefer_spread) > 0 ||
		   READ_ONCE(tpc_sched_boost) > 0);
	mutex_unlock(&tpc_lock);
	return 0;
}

static void tpc_update_busy_hyst_qos_locked(void)
{
	unsigned int enable_cpus;
	bool hyst_active;
	int cpu;

	lockdep_assert_held(&tpc_lock);

	if (!tpc_hyst_qos_inited)
		return;

	hyst_active = READ_ONCE(tpc_sched_busy_hyst_ns) > 0;
	enable_cpus = (unsigned int)READ_ONCE(tpc_sched_busy_hyst_enable_cpus);

	for_each_possible_cpu(cpu) {
		struct dev_pm_qos_request *req = &tpc_cpu_hyst_qos[cpu];
		bool want = hyst_active &&
			    cpu < BITS_PER_TYPE(unsigned int) &&
			    (enable_cpus & BIT(cpu));
		s32 lat = want ? TPC_BUSY_HYST_LAT_US :
				 PM_QOS_RESUME_LATENCY_NO_CONSTRAINT;

		if (dev_pm_qos_request_active(req)) {
			dev_pm_qos_update_request(req, lat);
		} else if (want) {
			struct device *cpu_dev = get_cpu_device(cpu);

			if (cpu_dev)
				dev_pm_qos_add_request(cpu_dev, req,
						       DEV_PM_QOS_RESUME_LATENCY,
						       lat);
		}
	}
}

static int tpc_busy_hyst_handler(const struct ctl_table *table, int write,
				 void *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dointvec_minmax(table, write, buffer, lenp, ppos);

	if (ret || !write)
		return ret;

	mutex_lock(&tpc_lock);
	tpc_update_busy_hyst_qos_locked();
	mutex_unlock(&tpc_lock);
	return 0;
}

static int tpc_sched_boost_handler(const struct ctl_table *table, int write,
				   void *buffer, size_t *lenp, loff_t *ppos)
{
	struct tpc_bus *llcc;
	int boost, ret;
	u32 l3_khz, llcc_khz;

	ret = proc_dointvec_minmax(table, write, buffer, lenp, ppos);
	if (ret || !write)
		return ret;

	mutex_lock(&tpc_lock);
	boost = READ_ONCE(tpc_sched_boost);
	WRITE_ONCE(tpc_prefer_spread_active,
		   READ_ONCE(tpc_sched_prefer_spread) > 0 || boost > 0);

	if (boost == 1)
		l3_khz = TPC_L3_BOOST_FULL_KHZ;
	else if (boost >= 2)
		l3_khz = TPC_L3_BOOST_RESTR_KHZ;
	else
		l3_khz = 0;

	if (l3_khz != tpc_l3_floor_khz) {
		tpc_l3_floor_khz = l3_khz;
		tpc_vote_l3();
	}

	llcc = tpc_buses[DCVS_LLCC];
	if (llcc && llcc->df) {
		llcc_khz = tpc_bus_floor_khz(llcc);
		if (llcc_khz != llcc->floor_khz) {
			llcc->floor_khz = llcc_khz;
			tpc_vote(llcc);
		}
	}
	mutex_unlock(&tpc_lock);
	return 0;
}

/* 5.4 proc_douintvec_ravg_window: 2, 3, 4, 5 or 8 ticks, else -EINVAL */
static int tpc_ravg_window_handler(const struct ctl_table *table, int write,
				   void *buffer, size_t *lenp, loff_t *ppos)
{
	struct ctl_table t = *table;
	unsigned int val = READ_ONCE(tpc_sched_ravg_window_nr_ticks);
	int ret;

	t.data = &val;
	ret = proc_douintvec(&t, write, buffer, lenp, ppos);
	if (ret || !write)
		return ret;

	switch (val) {
	case 2: case 3: case 4: case 5: case 8:
		WRITE_ONCE(tpc_sched_ravg_window_nr_ticks, val);
		return 0;
	default:
		return -EINVAL;
	}
}

#define TPC_INT(_name, _data, _min, _max) {				\
	.procname	= _name,					\
	.data		= &(_data),					\
	.maxlen		= sizeof(int),					\
	.mode		= 0644,						\
	.proc_handler	= proc_dointvec_minmax,				\
	.extra1		= (void *)(_min),				\
	.extra2		= (void *)(_max),				\
}

static struct ctl_table tpc_walt_table[] = {
	{
		.procname	= "sched_prefer_spread",
		.data		= &tpc_sched_prefer_spread,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= tpc_prefer_spread_handler,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_FOUR,
	},
	{
		.procname	= "sched_busy_hyst_ns",
		.data		= &tpc_sched_busy_hyst_ns,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= tpc_busy_hyst_handler,
		.extra1		= SYSCTL_ZERO,
		.extra2		= (void *)&tpc_ns_per_sec,
	},
	{
		.procname	= "sched_busy_hysteresis_enable_cpus",
		.data		= &tpc_sched_busy_hyst_enable_cpus,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= tpc_busy_hyst_handler,
		.extra1		= SYSCTL_ZERO,
		.extra2		= (void *)&tpc_255,
	},
	TPC_INT("sched_min_task_util_for_boost",
		tpc_sched_min_task_util_for_boost, SYSCTL_ZERO,
		SYSCTL_ONE_THOUSAND),
	TPC_INT("sched_min_task_util_for_colocation",
		tpc_sched_min_task_util_for_coloc, SYSCTL_ZERO,
		SYSCTL_ONE_THOUSAND),
	{
		.procname	= "sched_boost",
		.data		= &tpc_sched_boost,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= tpc_sched_boost_handler,
		.extra1		= (void *)&tpc_neg_three,
		.extra2		= (void *)&tpc_three,
	},
	{
		.procname	= "sched_upmigrate",
		.data		= &tpc_sched_upmigrate,
		.maxlen		= sizeof(tpc_sched_upmigrate),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= (void *)&tpc_1024,
	},
	{
		.procname	= "sched_downmigrate",
		.data		= &tpc_sched_downmigrate,
		.maxlen		= sizeof(tpc_sched_downmigrate),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= (void *)&tpc_1024,
	},
	TPC_INT("sched_group_upmigrate", tpc_sched_group_upmigrate,
		SYSCTL_ZERO, &tpc_1024),
	TPC_INT("sched_group_downmigrate", tpc_sched_group_downmigrate,
		SYSCTL_ZERO, &tpc_1024),
	{
		.procname	= "sched_coloc_downmigrate_ns",
		.data		= &tpc_sched_coloc_downmigrate_ns,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= proc_douintvec_minmax,
	},
	TPC_INT("sched_coloc_busy_hysteresis_enable_cpus",
		tpc_sched_coloc_busy_hyst_enable_cpus, SYSCTL_ZERO, &tpc_255),
	{
		.procname	= "sched_sync_hint_enable",
		.data		= &tpc_sched_sync_hint_enable,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
	{
		.procname	= "sched_ravg_window_nr_ticks",
		.data		= &tpc_sched_ravg_window_nr_ticks,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= tpc_ravg_window_handler,
	},
	TPC_INT("walt_rtg_cfs_boost_prio", tpc_walt_rtg_cfs_boost_prio,
		&tpc_cfs_boost_prio_min, &tpc_cfs_boost_prio_max),
	TPC_INT("sched_force_lb_enable", tpc_sched_force_lb_enable,
		SYSCTL_ZERO, SYSCTL_ONE),
	TPC_INT("sched_min_granularity_ns", tpc_sched_min_granularity_ns,
		&tpc_min_granularity_min, &tpc_ns_per_sec),
	TPC_INT("sched_walt_rotate_big_tasks", tpc_sched_walt_rotate_big_tasks,
		SYSCTL_ZERO, SYSCTL_ONE),
	TPC_INT("sched_asymcap_boost", tpc_sched_asymcap_boost,
		SYSCTL_ZERO, SYSCTL_ONE),
};

/* ------------------------------------------------------------------ */
/* /sys/devices/system/cpu/memlat/c{0,4,7}_memlat/cpu{0,4,7}-cpu-l3-lat */

static ssize_t tpc_l3_attr_show(struct kobject *kobj,
				enum taoyao_l3_tunable id, char *buf)
{
	struct tpc_l3_cluster *cl = container_of(kobj, struct tpc_l3_cluster,
						 mon_kobj);
	u32 val;

	mutex_lock(&tpc_lock);
	val = cl->tunable[id];
	if (tpc_l3_ops)
		tpc_l3_ops->tunable(cl->cpu, id, &val, false);
	mutex_unlock(&tpc_lock);

	return sysfs_emit(buf, "%u\n", val);
}

static ssize_t tpc_l3_attr_store(struct kobject *kobj,
				 enum taoyao_l3_tunable id,
				 const char *buf, size_t count)
{
	struct tpc_l3_cluster *cl = container_of(kobj, struct tpc_l3_cluster,
						 mon_kobj);
	u32 val;
	int ret;

	ret = kstrtou32(buf, 10, &val);
	if (ret)
		return ret;

	switch (id) {
	case TAOYAO_L3_MIN_FREQ:
		val = clamp(val, TPC_L3_BASE_MIN_KHZ, TPC_L3_BOOST_FULL_KHZ);
		break;
	case TAOYAO_L3_MAX_FREQ:
		val = clamp(val, TPC_L3_BASE_MIN_KHZ, TPC_L3_BOOST_FULL_KHZ);
		break;
	case TAOYAO_L3_RATIO_CEIL:
		val = clamp(val, 1U, 20000000U);
		break;
	case TAOYAO_L3_STALL_FLOOR:
		val = min(val, 100U);
		break;
	default:
		return -EINVAL;
	}

	mutex_lock(&tpc_lock);
	if (id == TAOYAO_L3_MIN_FREQ &&
	    val > cl->tunable[TAOYAO_L3_MAX_FREQ])
		val = cl->tunable[TAOYAO_L3_MAX_FREQ];
	else if (id == TAOYAO_L3_MAX_FREQ &&
		 val < cl->tunable[TAOYAO_L3_MIN_FREQ])
		val = cl->tunable[TAOYAO_L3_MIN_FREQ];

	if (tpc_l3_ops)
		tpc_l3_ops->tunable(cl->cpu, id, &val, true);

	cl->tunable[id] = val;
	__set_bit(id, cl->written);

	if (id == TAOYAO_L3_MIN_FREQ || id == TAOYAO_L3_MAX_FREQ)
		tpc_vote_l3();
	mutex_unlock(&tpc_lock);

	return count;
}

#define TPC_L3_ATTR(_name, _id)						\
static ssize_t tpc_l3_##_name##_show(struct kobject *kobj,		\
				     struct kobj_attribute *attr,	\
				     char *buf)				\
{									\
	return tpc_l3_attr_show(kobj, (_id), buf);			\
}									\
static ssize_t tpc_l3_##_name##_store(struct kobject *kobj,		\
				      struct kobj_attribute *attr,	\
				      const char *buf, size_t count)	\
{									\
	return tpc_l3_attr_store(kobj, (_id), buf, count);		\
}									\
static struct kobj_attribute tpc_l3_attr_##_name =			\
	__ATTR(_name, 0644, tpc_l3_##_name##_show, tpc_l3_##_name##_store)

TPC_L3_ATTR(min_freq, TAOYAO_L3_MIN_FREQ);
TPC_L3_ATTR(max_freq, TAOYAO_L3_MAX_FREQ);
TPC_L3_ATTR(ratio_ceil, TAOYAO_L3_RATIO_CEIL);
TPC_L3_ATTR(stall_floor, TAOYAO_L3_STALL_FLOOR);

static struct attribute *tpc_l3_mon_attrs[] = {
	&tpc_l3_attr_min_freq.attr,
	&tpc_l3_attr_max_freq.attr,
	&tpc_l3_attr_ratio_ceil.attr,
	&tpc_l3_attr_stall_floor.attr,
	NULL,
};
ATTRIBUTE_GROUPS(tpc_l3_mon);

static void tpc_l3_mon_release(struct kobject *kobj)
{
}

static const struct kobj_type tpc_l3_mon_ktype = {
	.release = tpc_l3_mon_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = tpc_l3_mon_groups,
};

static void __init tpc_init_l3_sysfs(void)
{
	struct device *cpu_root;
	int i, ret;

	cpu_root = bus_get_dev_root(&cpu_subsys);
	if (!cpu_root)
		return;

	tpc_memlat_kobj = kobject_create_and_add("memlat", &cpu_root->kobj);
	put_device(cpu_root);
	if (!tpc_memlat_kobj) {
		pr_err("cannot create /sys/devices/system/cpu/memlat\n");
		return;
	}

	for (i = 0; i < TPC_NR_L3_CLUSTERS; i++) {
		struct tpc_l3_cluster *cl = &tpc_l3_clusters[i];

		cl->dir_kobj = kobject_create_and_add(cl->dir_name,
						      tpc_memlat_kobj);
		if (!cl->dir_kobj) {
			pr_err("cannot create %s kobject\n", cl->dir_name);
			continue;
		}
		ret = kobject_init_and_add(&cl->mon_kobj, &tpc_l3_mon_ktype,
					   cl->dir_kobj, "%s", cl->mon_name);
		if (ret) {
			pr_err("cannot create %s/%s: %d\n", cl->dir_name,
			       cl->mon_name, ret);
			kobject_put(&cl->mon_kobj);
			continue;
		}
		cl->mon_inited = true;
	}
}

/* ------------------------------------------------------------------ */

static bool __init tpc_dt_has_node(void)
{
	struct device_node *np;

	for_each_compatible_node(np, NULL, TPC_COMPATIBLE) {
		if (of_device_is_available(np)) {
			of_node_put(np);
			return true;
		}
	}
	return false;
}

/*
 * device_initcall: devfreq (its class and core governors) is up at
 * subsys_initcall and the DT platform devices exist since
 * arch_initcall_sync. The governor goes first, or devfreq_add_device()
 * would look for a module named governor_bw_hwmon. Errors are logged and
 * never stop the boot.
 */
static int __init tpc_init(void)
{
	struct ctl_table_header *hdr;
	int cpu, ret;

	if (!tpc_dt_has_node())
		return 0;

	for_each_possible_cpu(cpu) {
		struct device *cpu_dev = get_cpu_device(cpu);

		if (cpu_dev)
			dev_pm_qos_add_request(cpu_dev, &tpc_cpu_hyst_qos[cpu],
					       DEV_PM_QOS_RESUME_LATENCY,
					       PM_QOS_RESUME_LATENCY_NO_CONSTRAINT);
	}
	mutex_lock(&tpc_lock);
	tpc_hyst_qos_inited = true;
	tpc_update_busy_hyst_qos_locked();
	mutex_unlock(&tpc_lock);

	tpc_init_l3_sysfs();

	tpc_kobj = kobject_create_and_add("taoyao", kernel_kobj);
	if (!tpc_kobj) {
		pr_err("cannot create /sys/kernel/taoyao\n");
	} else {
		ret = sysfs_create_files(tpc_kobj, tpc_sysfs_attrs);
		if (ret) {
			pr_err("cannot create /sys/kernel/taoyao attributes: %d\n",
			       ret);
			kobject_put(tpc_kobj);
			tpc_kobj = NULL;
		}
	}

	hdr = register_sysctl("kernel", tpc_walt_table);
	if (!hdr)
		pr_err("cannot register the /proc/sys/kernel WALT stubs\n");
	mutex_lock(&tpc_lock);
	tpc_sysctl = hdr;
	mutex_unlock(&tpc_lock);

	ret = devfreq_add_governor(&tpc_governor);
	if (ret) {
		pr_err("cannot add the %s devfreq governor: %d\n",
		       TPC_GOVERNOR, ret);
		return 0;
	}

	ret = platform_driver_register(&tpc_driver);
	if (ret)
		pr_err("cannot register the driver: %d\n", ret);

	return 0;
}
device_initcall(tpc_init);
