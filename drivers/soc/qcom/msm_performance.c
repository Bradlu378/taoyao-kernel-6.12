// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2021, The Linux Foundation. All rights reserved.
 *
 * msm_performance: userspace (QTI perf HAL) CPU frequency limits and
 * performance counters, ported from msm-5.4 to Linux 6.12.
 *
 * /sys/module/msm_performance/parameters/
 *   cpu_min_freq, cpu_max_freq	"cpu:freq cpu:freq ..." freq QoS limits
 *   inst			instructions / IPC of big and little CPUs
 *   evnt_gplaf_pid		pid whose GPU frame events are queued
 *   core_ctl_register		accepted; no core_ctl (WALT) in this kernel
 *   splh_notif, plh_log_level	accepted and checked; no RIMPS PLH here
 * /sys/module/msm_performance/events/cpu_hotplug	poll()able on CPU up
 * /sys/module/msm_performance/notify/{aggr_big_nr,aggr_top_load,
 *   top_load_cluster,curr_cap_cluster,gfx_evt}
 *
 * Differences to msm-5.4: the core_ctl (WALT) statistics behind the
 * notify/ load attributes are not available, so those read 0 and are
 * never notified; splh_notif and plh_log_level take the 5.4 input (the
 * scroll PLH "Init:" IPC/frequency table, the fps to start it, 0 to stop
 * it, the log level), but there is no RIMPS/CPUCP SCMI PLH protocol in
 * this kernel to hand it to, so the hints have no effect; CPU idle is
 * tracked with CPU PM notifiers instead of the msm idle notifier.
 */

#define pr_fmt(fmt) "msm_perf: " fmt

#include <linux/arch_topology.h>
#include <linux/circ_buf.h>
#include <linux/completion.h>
#include <linux/cpu.h>
#include <linux/cpu_pm.h>
#include <linux/cpufreq.h>
#include <linux/cpuhotplug.h>
#include <linux/cpumask.h>
#include <linux/ctype.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/perf_event.h>
#include <linux/pm_qos.h>
#include <linux/sched/topology.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/topology.h>
#include <linux/workqueue.h>
#include <soc/qcom/msm_performance.h>
#include <soc/qcom/pmu_lib.h>

#define POLL_INT 25

#define QUEUE_POOL_SIZE 512 /*2^8 always keep in 2^x */
#define INST_EV 0x08 /* 0th event*/
#define CYC_EV 0x11 /* 1st event*/
#define CPU_CYCLE_THRESHOLD 650000

static DEFINE_PER_CPU(bool, cpu_is_idle);
static DEFINE_PER_CPU(bool, cpu_is_hp);
static DEFINE_MUTEX(perfevent_lock);

enum event_idx {
	INST_EVENT,
	CYC_EVENT,
	NO_OF_EVENT
};

enum cpu_clusters {
	CLUSTER_MIN = 0,
	CLUSTER_MID = 1,
	CLUSTER_MAX_IDX = 2,
	CLUSTER_MAX
};

/* To handle cpufreq min/max request */
struct cpu_status {
	unsigned int min;
	unsigned int max;
};
static DEFINE_PER_CPU(struct cpu_status, msm_perf_cpu_stats);
static DEFINE_PER_CPU(struct freq_qos_request, qos_req_min);
static DEFINE_PER_CPU(struct freq_qos_request, qos_req_max);

static cpumask_var_t limit_mask_min;
static cpumask_var_t limit_mask_max;
static DEFINE_MUTEX(msm_perf_freq_lock);

static DECLARE_COMPLETION(gfx_evt_arrival);

struct gpu_data {
	pid_t pid;
	int ctx_id;
	unsigned int timestamp;
	ktime_t arrive_ts;
	int evt_typ;
};

static struct gpu_data gpu_circ_buff[QUEUE_POOL_SIZE];

struct queue_indicies {
	int head;
	int tail;
};
static struct queue_indicies curr_pos;

static DEFINE_SPINLOCK(gfx_circ_buff_lock);

static struct event_data {
	struct perf_event *pevent;
	u64 prev_count;
	u64 cur_delta;
	u64 cached_total_count;
} pmu_events[NO_OF_EVENT][NR_CPUS];

static bool max_cap_cpus[NR_CPUS];
static atomic_t game_status_pid;

static unsigned int aggr_big_nr;
static unsigned int aggr_top_load;
static unsigned int top_load[CLUSTER_MAX];
static unsigned int curr_cap[CLUSTER_MAX];

static bool ready_for_freq_updates;
static int msm_perf_hp_state = -1;
static bool cpu_pm_nb_registered;

static struct kobject *events_kobj;
static struct kobject *notify_kobj;

/******************************* freq limits ********************************/
static void freq_qos_remove_all_requests(void)
{
	struct freq_qos_request *req;
	unsigned int cpu;

	for_each_present_cpu(cpu) {
		req = &per_cpu(qos_req_min, cpu);
		if (freq_qos_request_active(req))
			freq_qos_remove_request(req);

		req = &per_cpu(qos_req_max, cpu);
		if (freq_qos_request_active(req))
			freq_qos_remove_request(req);
	}
}

static void freq_qos_request_cleanup(void)
{
	unsigned int cpu;

	freq_qos_remove_all_requests();
	for_each_present_cpu(cpu) {
		per_cpu(msm_perf_cpu_stats, cpu).min = 0;
		per_cpu(msm_perf_cpu_stats, cpu).max = UINT_MAX;
	}
}

/*
 * Obtain the cpufreq policy of @cpu, falling back to any online sibling CPU
 * in the same cluster when @cpu itself is offline/paused.
 */
static struct cpufreq_policy *msm_perf_get_policy(unsigned int cpu)
{
	struct cpufreq_policy *policy;
	unsigned int sib;

	policy = cpufreq_cpu_get(cpu);
	if (policy)
		return policy;

	for_each_cpu(sib, topology_cluster_cpumask(cpu)) {
		if (sib == cpu)
			continue;
		policy = cpufreq_cpu_get(sib);
		if (policy)
			return policy;
	}
	return NULL;
}

static unsigned int msm_perf_round_up_max(unsigned int cpu,
					  struct cpufreq_policy *policy,
					  unsigned int val)
{
	struct cpufreq_frequency_table *pos;
	struct cpufreq_policy *own_policy = NULL;
	unsigned int up = UINT_MAX;

	if (!IS_ENABLED(CONFIG_CPU_FREQ_ROUND_UP_MAX_CAP) || val == UINT_MAX)
		return val;

	if (!policy) {
		own_policy = msm_perf_get_policy(cpu);
		policy = own_policy;
	}
	if (!policy || !policy->freq_table) {
		if (own_policy)
			cpufreq_cpu_put(own_policy);
		return val;
	}

	cpufreq_for_each_valid_entry(pos, policy->freq_table) {
		if (pos->frequency >= val && pos->frequency < up)
			up = pos->frequency;
	}
	if (own_policy)
		cpufreq_cpu_put(own_policy);
	return up != UINT_MAX ? up : val;
}

static inline s32 msm_perf_max_qos_val(unsigned int val)
{
	return val == UINT_MAX ? FREQ_QOS_MAX_DEFAULT_VALUE :
				 (s32)min_t(unsigned int, val, S32_MAX);
}

static int msm_perf_sync_policy(struct cpufreq_policy *policy,
				bool update_min, bool update_max)
{
	unsigned int lead = cpumask_first(policy->related_cpus);
	struct freq_qos_request *req_min = &per_cpu(qos_req_min, lead);
	struct freq_qos_request *req_max = &per_cpu(qos_req_max, lead);
	unsigned int sib, min_val = 0, max_val = UINT_MAX;
	bool added_min = false;
	s32 qos_min, qos_max;
	int ret;

	for_each_cpu(sib, policy->related_cpus) {
		const struct cpu_status *st = &per_cpu(msm_perf_cpu_stats, sib);

		min_val = max(min_val, st->min);
		max_val = min(max_val, st->max);
	}

	qos_min = (s32)min_t(unsigned int, min_val, S32_MAX);
	qos_max = msm_perf_max_qos_val(msm_perf_round_up_max(lead, policy, max_val));

	if (!freq_qos_request_active(req_min)) {
		ret = freq_qos_add_request(&policy->constraints, req_min,
					   FREQ_QOS_MIN, qos_min);
		if (ret < 0)
			return ret;
		added_min = true;
	} else if (update_min) {
		freq_qos_update_request(req_min, qos_min);
	}

	if (!freq_qos_request_active(req_max)) {
		ret = freq_qos_add_request(&policy->constraints, req_max,
					   FREQ_QOS_MAX, qos_max);
		if (ret < 0) {
			if (added_min)
				freq_qos_remove_request(req_min);
			return ret;
		}
	} else if (update_max) {
		freq_qos_update_request(req_max, qos_max);
	}

	return 0;
}

static int freq_qos_request_init(void)
{
	struct cpufreq_policy *policy;
	cpumask_t visited;
	unsigned int cpu;
	int ret;

	cpumask_clear(&visited);
	for_each_present_cpu(cpu) {
		if (cpumask_test_cpu(cpu, &visited))
			continue;
		policy = msm_perf_get_policy(cpu);
		if (!policy)
			continue;

		cpumask_or(&visited, &visited, policy->related_cpus);
		ret = msm_perf_sync_policy(policy, false, false);
		cpufreq_cpu_put(policy);
		if (ret < 0) {
			pr_err("%s: Failed to add freq constraint for cpu%u (%d)\n",
			       __func__, cpu, ret);
			freq_qos_remove_all_requests();
			return ret;
		}
	}
	return 0;
}

/*
 * Parse "cpu:freq cpu:freq ..." and apply aggregated min/max freq QoS
 * constraints once per affected cpufreq policy.
 */
static int set_cpu_freq_limit(const char *buf, bool is_max)
{
	int i;
	unsigned int val, cpu;
	const char *cp;
	struct cpu_status *i_cpu_stats;
	struct cpufreq_policy *policy;
	struct cpumask *limit_mask = is_max ? limit_mask_max : limit_mask_min;
	int ret = 0;

	mutex_lock(&msm_perf_freq_lock);

	if (!ready_for_freq_updates) {
		ret = freq_qos_request_init();
		if (ret)
			goto unlock;
		ready_for_freq_updates = true;
	}

	cp = skip_spaces(buf);
	if (!*cp) {
		ret = -EINVAL;
		goto unlock;
	}

	cpumask_clear(limit_mask);
	while (*cp) {
		int consumed = 0;

		if (sscanf(cp, "%u:%u%n", &cpu, &val, &consumed) != 2 ||
		    !consumed) {
			ret = -EINVAL;
			goto unlock;
		}
		cp += consumed;
		if (*cp && !isspace((unsigned char)*cp)) {
			ret = -EINVAL;
			goto unlock;
		}
		cp = skip_spaces(cp);

		if (cpu < nr_cpu_ids && cpu_possible(cpu)) {
			i_cpu_stats = &per_cpu(msm_perf_cpu_stats, cpu);

			if (is_max)
				i_cpu_stats->max = val;
			else
				i_cpu_stats->min = val;
			cpumask_set_cpu(cpu, limit_mask);
		}
	}

	while ((i = cpumask_first(limit_mask)) < nr_cpu_ids) {
		policy = msm_perf_get_policy(i);
		if (!policy) {
			cpumask_clear_cpu(i, limit_mask);
			continue;
		}
		cpumask_clear_cpu(i, limit_mask);
		cpumask_andnot(limit_mask, limit_mask, policy->related_cpus);
		msm_perf_sync_policy(policy, !is_max, is_max);
		cpufreq_cpu_put(policy);
	}

unlock:
	mutex_unlock(&msm_perf_freq_lock);
	return ret;
}

static int set_cpu_min_freq(const char *buf, const struct kernel_param *kp)
{
	return set_cpu_freq_limit(buf, false);
}

static int get_cpu_min_freq(char *buf, const struct kernel_param *kp)
{
	int cnt = 0, cpu;

	for_each_present_cpu(cpu) {
		cnt += scnprintf(buf + cnt, PAGE_SIZE - cnt,
				"%d:%u ", cpu,
				per_cpu(msm_perf_cpu_stats, cpu).min);
	}
	cnt += scnprintf(buf + cnt, PAGE_SIZE - cnt, "\n");
	return cnt;
}

static const struct kernel_param_ops param_ops_cpu_min_freq = {
	.set = set_cpu_min_freq,
	.get = get_cpu_min_freq,
};
module_param_cb(cpu_min_freq, &param_ops_cpu_min_freq, NULL, 0644);

static int set_cpu_max_freq(const char *buf, const struct kernel_param *kp)
{
	return set_cpu_freq_limit(buf, true);
}

static int get_cpu_max_freq(char *buf, const struct kernel_param *kp)
{
	int cnt = 0, cpu;

	for_each_present_cpu(cpu) {
		cnt += scnprintf(buf + cnt, PAGE_SIZE - cnt,
				"%d:%u ", cpu,
				per_cpu(msm_perf_cpu_stats, cpu).max);
	}
	cnt += scnprintf(buf + cnt, PAGE_SIZE - cnt, "\n");
	return cnt;
}

static const struct kernel_param_ops param_ops_cpu_max_freq = {
	.set = set_cpu_max_freq,
	.get = get_cpu_max_freq,
};
module_param_cb(cpu_max_freq, &param_ops_cpu_max_freq, NULL, 0644);

/********************************* sysfs ************************************/
static ssize_t show_cpu_hotplug(struct kobject *kobj,
					struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "\n");
}
static struct kobj_attribute cpu_hotplug_attr =
__ATTR(cpu_hotplug, 0444, show_cpu_hotplug, NULL);

static struct attribute *events_attrs[] = {
	&cpu_hotplug_attr.attr,
	NULL,
};

static struct attribute_group events_attr_group = {
	.attrs = events_attrs,
};

static ssize_t show_perf_gfx_evts(struct kobject *kobj,
			   struct kobj_attribute *attr,
			   char *buf)
{
	struct queue_indicies updated_pos;
	unsigned long flags;
	ssize_t retval = 0;
	int idx = 0, size, act_idx, ret = -1;

	ret = wait_for_completion_interruptible(&gfx_evt_arrival);
	if (ret)
		return 0;
	spin_lock_irqsave(&gfx_circ_buff_lock, flags);
	updated_pos.head = curr_pos.head;
	updated_pos.tail = curr_pos.tail;
	size = CIRC_CNT(updated_pos.head, updated_pos.tail, QUEUE_POOL_SIZE);
	curr_pos.tail = (curr_pos.tail + size) % QUEUE_POOL_SIZE;
	spin_unlock_irqrestore(&gfx_circ_buff_lock, flags);

	for (idx = 0; idx < size; idx++) {
		act_idx = (updated_pos.tail + idx) % QUEUE_POOL_SIZE;
		retval += scnprintf(buf + retval, PAGE_SIZE - retval,
			  "%d %d %u %d %lld :",
			  gpu_circ_buff[act_idx].pid,
			  gpu_circ_buff[act_idx].ctx_id,
			  gpu_circ_buff[act_idx].timestamp,
			  gpu_circ_buff[act_idx].evt_typ,
			  (long long)ktime_to_us(gpu_circ_buff[act_idx].arrive_ts));
		if (retval >= PAGE_SIZE - 1) {
			pr_err("data limit exceed\n");
			break;
		}
	}
	return retval;
}

static struct kobj_attribute gfx_event_info_attr =
__ATTR(gfx_evt, 0444, show_perf_gfx_evts, NULL);

static ssize_t show_big_nr(struct kobject *kobj,
			   struct kobj_attribute *attr,
			   char *buf)
{
	return sysfs_emit(buf, "%u\n", aggr_big_nr);
}

static struct kobj_attribute big_nr_attr =
__ATTR(aggr_big_nr, 0444, show_big_nr, NULL);

static ssize_t show_top_load(struct kobject *kobj,
				 struct kobj_attribute *attr,
				 char *buf)
{
	return sysfs_emit(buf, "%u\n", aggr_top_load);
}

static struct kobj_attribute top_load_attr =
__ATTR(aggr_top_load, 0444, show_top_load, NULL);

static ssize_t show_top_load_cluster(struct kobject *kobj,
				 struct kobj_attribute *attr,
				 char *buf)
{
	return sysfs_emit(buf, "%u %u %u\n",
			  top_load[CLUSTER_MIN], top_load[CLUSTER_MID],
			  top_load[CLUSTER_MAX_IDX]);
}

static struct kobj_attribute cluster_top_load_attr =
__ATTR(top_load_cluster, 0444, show_top_load_cluster, NULL);

static ssize_t show_curr_cap_cluster(struct kobject *kobj,
				 struct kobj_attribute *attr,
				 char *buf)
{
	return sysfs_emit(buf, "%u %u %u\n",
			  curr_cap[CLUSTER_MIN], curr_cap[CLUSTER_MID],
			  curr_cap[CLUSTER_MAX_IDX]);
}

static struct kobj_attribute cluster_curr_cap_attr =
__ATTR(curr_cap_cluster, 0444, show_curr_cap_cluster, NULL);

static struct attribute *notify_attrs[] = {
	&big_nr_attr.attr,
	&top_load_attr.attr,
	&cluster_top_load_attr.attr,
	&cluster_curr_cap_attr.attr,
	&gfx_event_info_attr.attr,
	NULL,
};

static struct attribute_group notify_attr_group = {
	.attrs = notify_attrs,
};

/*
 * core_ctl (WALT) is not part of this kernel: keep the parameter so the
 * perf HAL can still write it, but there is nothing to register with and
 * the notify/ load statistics stay 0.
 */
static bool core_ctl_register;
static int set_core_ctl_register(const char *buf, const struct kernel_param *kp)
{
	bool old_val = core_ctl_register;
	int ret;

	ret = param_set_bool(buf, kp);
	if (ret < 0)
		return ret;

	if (core_ctl_register && !old_val)
		pr_info_once("core_ctl is not available, no load notifications\n");

	return 0;
}

static const struct kernel_param_ops param_ops_cc_register = {
	.set = set_core_ctl_register,
	.get = param_get_bool,
};
module_param_cb(core_ctl_register, &param_ops_cc_register,
		&core_ctl_register, 0644);

/***************************** PMU Data Collection **************************/
static struct perf_event_attr attr;
static void msm_perf_init_attr(void)
{
	memset(&attr, 0, sizeof(struct perf_event_attr));

	attr.type = PERF_TYPE_RAW;
	attr.size = sizeof(struct perf_event_attr);
	attr.pinned = 1;
}

static int set_event(struct event_data *ev, int cpu)
{
	struct perf_event *pevent;

	pevent = perf_event_create_kernel_counter(&attr,
				cpu, NULL, NULL, NULL);
	if (IS_ERR(pevent)) {
		pr_err("%s failed, eventId:0x%llx, cpu:%d, error code:%ld\n",
				__func__, attr.config, cpu, PTR_ERR(pevent));
		return PTR_ERR(pevent);
	}
	perf_event_enable(pevent);
	WRITE_ONCE(ev->pevent, pevent);

	return 0;
}

/* Called with perfevent_lock held */
static void free_pmu_counters(unsigned int cpu)
{
	struct perf_event *pevent;
	int i = 0;

	for (i = 0; i < NO_OF_EVENT; i++) {
		pmu_events[i][cpu].prev_count = 0;
		pmu_events[i][cpu].cur_delta = 0;
		pmu_events[i][cpu].cached_total_count = 0;
		pevent = pmu_events[i][cpu].pevent;
		if (pevent) {
			WRITE_ONCE(pmu_events[i][cpu].pevent, NULL);
			perf_event_disable(pevent);
			perf_event_release_kernel(pevent);
		}
	}
}

/* Called with perfevent_lock held */
static int restart_events(unsigned int cpu, bool cpu_up)
{
	int ret = 0;

	if (IS_ENABLED(CONFIG_QCOM_PMU_LIB))
		return 0;

	msm_perf_init_attr();

	if (cpu_up) {
		/* create Instruction event */
		attr.config = INST_EV;
		ret = set_event(&pmu_events[INST_EVENT][cpu], cpu);
		if (ret < 0)
			return ret;
		/* create cycle event */
		attr.config = CYC_EV;
		ret = set_event(&pmu_events[CYC_EVENT][cpu], cpu);
		if (ret < 0) {
			free_pmu_counters(cpu);
			return ret;
		}
	} else {
		free_pmu_counters(cpu);
	}

	return 0;
}

/* Called with cpus_read_lock() held */
static void init_pmu_counter(void)
{
	unsigned long min_cpu_capacity = ULONG_MAX;
	unsigned long capacity;
	int cpu;

	if (!IS_ENABLED(CONFIG_QCOM_PMU_LIB)) {
		mutex_lock(&perfevent_lock);
		/* Create events per online CPU, hotplug creates the others */
		for_each_online_cpu(cpu)
			restart_events(cpu, true);
		mutex_unlock(&perfevent_lock);
	}

	/* find capacity per cpu */
	for_each_possible_cpu(cpu) {
		capacity = arch_scale_cpu_capacity(cpu);
		if (capacity < min_cpu_capacity)
			min_cpu_capacity = capacity;
	}

	/* determine cpu index for maximum capacity cpus */
	for_each_possible_cpu(cpu) {
		if (arch_scale_cpu_capacity(cpu) > min_cpu_capacity)
			max_cap_cpus[cpu] = true;
	}
}

static void msm_perf_read_event(struct event_data *event, int cpu, u32 ev_id)
{
	u64 ev_count = 0;
	u64 total, enabled, running;

	if (IS_ENABLED(CONFIG_QCOM_PMU_LIB)) {
		if (qcom_pmu_read(cpu, ev_id, &total))
			return;
		mutex_lock(&perfevent_lock);
		ev_count = total - event->prev_count;
		event->prev_count = total;
		event->cur_delta = ev_count;
		mutex_unlock(&perfevent_lock);
		return;
	}

	mutex_lock(&perfevent_lock);
	if (!event->pevent) {
		mutex_unlock(&perfevent_lock);
		return;
	}

	cpu = event->pevent->cpu;
	if (!READ_ONCE(per_cpu(cpu_is_idle, cpu)) &&
	    !READ_ONCE(per_cpu(cpu_is_hp, cpu))) {
		total = perf_event_read_value(event->pevent, &enabled, &running);
		event->cached_total_count = total;
	} else {
		total = event->cached_total_count;
	}

	ev_count = total - event->prev_count;
	event->prev_count = total;
	event->cur_delta = ev_count;
	mutex_unlock(&perfevent_lock);
}

static int get_cpu_total_instruction(char *buf, const struct kernel_param *kp)
{
	u64 instruction = 0;
	u64 cycles = 0;
	u64 total_inst_big = 0;
	u64 total_inst_little = 0;
	u64 ipc_big = 0;
	u64 ipc_little = 0;
	int cnt = 0, cpu;

	for_each_possible_cpu(cpu) {
		/* Read Instruction event */
		msm_perf_read_event(&pmu_events[INST_EVENT][cpu], cpu, INST_EV);
		/* Read Cycle event */
		msm_perf_read_event(&pmu_events[CYC_EVENT][cpu], cpu, CYC_EV);
		instruction = pmu_events[INST_EVENT][cpu].cur_delta;
		cycles = pmu_events[CYC_EVENT][cpu].cur_delta;
		/* collecting max inst and ipc for max cap and min cap cpus */
		if (max_cap_cpus[cpu]) {
			if (cycles && cycles >= CPU_CYCLE_THRESHOLD)
				ipc_big = max(ipc_big,
					      div64_u64(instruction * 100, cycles));
			total_inst_big += instruction;
		} else {
			if (cycles)
				ipc_little = max(ipc_little,
						 div64_u64(instruction * 100, cycles));
			total_inst_little += instruction;
		}
	}

	cnt += scnprintf(buf, PAGE_SIZE, "%llu:%llu:%llu:%llu\n",
			total_inst_big, ipc_big,
			total_inst_little, ipc_little);

	return cnt;
}

static const struct kernel_param_ops param_ops_cpu_total_instruction = {
	.set = NULL,
	.get = get_cpu_total_instruction,
};
module_param_cb(inst, &param_ops_cpu_total_instruction, NULL, 0444);

static void cpu_hotplug_notify_fn(struct work_struct *work)
{
	struct cpufreq_policy *policy;
	cpumask_t visited;
	unsigned int cpu;

	mutex_lock(&msm_perf_freq_lock);
	if (ready_for_freq_updates) {
		cpumask_clear(&visited);
		for_each_present_cpu(cpu) {
			if (cpumask_test_cpu(cpu, &visited))
				continue;
			policy = msm_perf_get_policy(cpu);
			if (!policy)
				continue;
			cpumask_or(&visited, &visited, policy->related_cpus);
			msm_perf_sync_policy(policy, true, true);
			cpufreq_cpu_put(policy);
		}
	}
	mutex_unlock(&msm_perf_freq_lock);

	if (events_kobj)
		sysfs_notify(events_kobj, NULL, "cpu_hotplug");
}
static DECLARE_WORK(cpu_hotplug_notify_work, cpu_hotplug_notify_fn);

static int hotplug_notify_down(unsigned int cpu)
{
	mutex_lock(&perfevent_lock);
	WRITE_ONCE(per_cpu(cpu_is_hp, cpu), true);
	restart_events(cpu, false);
	mutex_unlock(&perfevent_lock);

	return 0;
}

static int hotplug_notify_up(unsigned int cpu)
{
	mutex_lock(&perfevent_lock);
	restart_events(cpu, true);
	WRITE_ONCE(per_cpu(cpu_is_hp, cpu), false);
	mutex_unlock(&perfevent_lock);

	schedule_work(&cpu_hotplug_notify_work);

	return 0;
}

/* Runs on the CPU entering / leaving a power collapse idle state, irqs off */
static void msm_perf_idle_read_events(unsigned int cpu)
{
	struct perf_event *pevent;
	int i;

	for (i = 0; i < NO_OF_EVENT; i++) {
		pevent = READ_ONCE(pmu_events[i][cpu].pevent);
		if (pevent)
			perf_event_read_local(pevent,
				&pmu_events[i][cpu].cached_total_count,
				NULL, NULL);
	}
}

static int msm_perf_cpu_pm_notify(struct notifier_block *nb,
				  unsigned long action, void *data)
{
	unsigned int cpu = smp_processor_id();

	switch (action) {
	case CPU_PM_ENTER:
		__this_cpu_write(cpu_is_idle, true);
		if (!READ_ONCE(per_cpu(cpu_is_hp, cpu)))
			msm_perf_idle_read_events(cpu);
		break;
	case CPU_PM_ENTER_FAILED:
	case CPU_PM_EXIT:
		__this_cpu_write(cpu_is_idle, false);
		break;
	default:
		break;
	}

	return NOTIFY_OK;
}

static struct notifier_block msm_perf_event_idle_nb = {
	.notifier_call = msm_perf_cpu_pm_notify,
};

/******************************* GFX events *********************************/
void msm_perf_events_update(enum evt_update_t update_typ,
			enum gfx_evt_t evt_typ, pid_t pid,
			uint32_t ctx_id, uint32_t timestamp, bool end_of_frame)
{
	unsigned long flags;
	int idx = 0;

	if (update_typ != MSM_PERF_GFX)
		return;

	if (pid != atomic_read(&game_status_pid) || (timestamp == 0)
		|| !(end_of_frame))
		return;

	spin_lock_irqsave(&gfx_circ_buff_lock, flags);
	idx = curr_pos.head;
	curr_pos.head = ((curr_pos.head + 1) % QUEUE_POOL_SIZE);
	gpu_circ_buff[idx].pid = pid;
	gpu_circ_buff[idx].ctx_id = ctx_id;
	gpu_circ_buff[idx].timestamp = timestamp;
	gpu_circ_buff[idx].evt_typ = evt_typ;
	gpu_circ_buff[idx].arrive_ts = ktime_get();
	spin_unlock_irqrestore(&gfx_circ_buff_lock, flags);

	if (evt_typ == MSM_PERF_QUEUE || evt_typ == MSM_PERF_RETIRED)
		complete(&gfx_evt_arrival);
}
EXPORT_SYMBOL(msm_perf_events_update);

static int set_game_start_pid(const char *buf, const struct kernel_param *kp)
{
	long usr_val = 0;
	int ret;

	ret = kstrtol(buf, 0, &usr_val);
	if (ret) {
		pr_err("kstrtol failed, ret=%d\n", ret);
		return ret;
	}
	atomic_set(&game_status_pid, usr_val);
	return 0;
}

static int get_game_start_pid(char *buf, const struct kernel_param *kp)
{
	long usr_val  = atomic_read(&game_status_pid);

	return scnprintf(buf, PAGE_SIZE, "%ld\n", usr_val);
}

static const struct kernel_param_ops param_ops_game_start_pid = {
	.set = set_game_start_pid,
	.get = get_game_start_pid,
};
module_param_cb(evnt_gplaf_pid, &param_ops_game_start_pid, NULL, 0644);

/********************************** PLH ************************************/
/* Retain validated perf HAL PLH parameters in sysfs when RIMPS SCMI is absent. */
#define INIT "Init"
#define PLH_MIN_LOG_LEVEL			0
#define PLH_MAX_LOG_LEVEL			0xF
#define SPLH_FPS_MAX_CNT			8
#define SPLH_IPC_FREQ_VTBL_MAX_CNT		5 /* ipc freq pair */
#define SPLH_INIT_IPC_FREQ_TBL_PARAMS	\
			(2 + SPLH_FPS_MAX_CNT * (1 + (2 * SPLH_IPC_FREQ_VTBL_MAX_CNT)))

static int splh_notif, splh_init_done, plh_log_level;

static void plh_no_backend_once(void)
{
	pr_debug_once("no RIMPS PLH in this kernel: scroll PLH hints are ignored\n");
}

static int set_plh_log_level(const char *buf, const struct kernel_param *kp)
{
	int ret;

	ret = param_set_int(buf, kp); /* Updates plh_log_level */
	if (ret < 0) {
		pr_err("getting new plh_log_level failed, ret=%d\n", ret);
		return ret;
	}

	plh_log_level = clamp(plh_log_level, PLH_MIN_LOG_LEVEL,
			      PLH_MAX_LOG_LEVEL);
	plh_no_backend_once();
	return 0;
}

static const struct kernel_param_ops param_ops_plh_log_level = {
	.set = set_plh_log_level,
	.get = param_get_int,
};
module_param_cb(plh_log_level, &param_ops_plh_log_level, &plh_log_level, 0644);

/* the 5.4 parser of "Init:nfps:fps0,ipc0,freq0,...:fps1,..." */
static int init_splh_notif(const char *buf)
{
	int i, j;
	u16 tmp[SPLH_INIT_IPC_FREQ_TBL_PARAMS] = {0};
	u16 *ptmp = tmp, ntokens, nfps, n_ipc_freq_pair, tmp_valid_len = 0;
	const char *cp, *cp1;

	if (buf == NULL)
		return -EINVAL;

	cp = buf;
	ntokens = 0;
	while ((cp = strpbrk(cp + 1, ":")))
		ntokens++;

	/* format of cmd nfps, n_ipc_freq_pair, <fps0, <ipc0, freq0>,...>,... */
	cp = buf;
	if (sscanf(cp, INIT ":%hu", &nfps)) {
		if ((nfps != ntokens-1) || (nfps == 0) || (nfps > SPLH_FPS_MAX_CNT))
			return -EINVAL;

		cp = strnchr(cp, strlen(cp), ':');	/* skip INIT */
		cp++;
		cp = strnchr(cp, strlen(cp), ':');	/* skip nfps */
		if (!cp)
			return -EINVAL;

		*ptmp++ = nfps;		/* nfps is first cmd param */
		tmp_valid_len++;
		cp1 = cp;
		ntokens = 0;
		/* get count of nfps * n_ipc_freq_pair * <ipc freq pair values> */
		while ((cp1 = strpbrk(cp1 + 1, ",")))
			ntokens++;

		if (ntokens % (2 * nfps)) /* ipc freq pair values should be multiple of nfps */
			return -EINVAL;

		n_ipc_freq_pair = ntokens / (2 * nfps); /* ipc_freq pair values for each FPS */
		if ((n_ipc_freq_pair == 0) || (n_ipc_freq_pair > SPLH_IPC_FREQ_VTBL_MAX_CNT))
			return -EINVAL;

		*ptmp++ = n_ipc_freq_pair; /* n_ipc_freq_pair is second cmd param */
		tmp_valid_len++;
		cp1 = cp;
		for (i = 0; i < nfps; i++) {
			if (sscanf(cp1, ":%hu", ptmp) != 1)
				return -EINVAL;

			ptmp++;		/* increment after storing FPS val */
			tmp_valid_len++;
			cp1 = strnchr(cp1, strlen(cp1), ','); /* move to ,ipc */
			if (!cp1)
				return -EINVAL;

			for (j = 0; j < 2 * n_ipc_freq_pair; j++) {
				if (sscanf(cp1, ",%hu", ptmp) != 1)
					return -EINVAL;

				ptmp++;	/* increment after storing ipc or freq */
				tmp_valid_len++;
				cp1++;
				if (j != (2 * n_ipc_freq_pair - 1)) {
					cp1 = strnchr(cp1, strlen(cp1), ','); /* move to next */
					if (!cp1)
						return -EINVAL;

				}
			}

			if (i != (nfps - 1)) {
				cp1 = strnchr(cp1, strlen(cp1), ':'); /* move to next FPS val */
				if (!cp1)
					return -EINVAL;

			}

		}
	} else {
		return -EINVAL;
	}

	pr_debug("nfps=%hu n_ipc_freq_pair=%hu last_freq_val=%hu len=%hu\n",
		 nfps, n_ipc_freq_pair, *--ptmp, tmp_valid_len);
	plh_no_backend_once();
	splh_init_done = 1;
	return 0;
}

static int set_splh_notif(const char *buf, const struct kernel_param *kp)
{
	int ret;

	if (strnstr(buf, INIT, sizeof(INIT)) != NULL) {
		splh_init_done = 0;
		ret = init_splh_notif(buf);
		if (ret < 0)
			pr_err("splh ipc freq tbl init failed, ret=%d\n", ret);

		return ret;
	}

	if (!splh_init_done) {
		pr_err_ratelimited("splh ipc freq tbl not initialized\n");
		return -EINVAL;
	}

	/* splh_notif is the fps to start scroll PLH with, 0 stops it */
	return param_set_int(buf, kp);
}

static const struct kernel_param_ops param_ops_splh_notification = {
	.set = set_splh_notif,
	.get = param_get_int,
};
module_param_cb(splh_notif, &param_ops_splh_notification, &splh_notif, 0644);

/******************************** init/exit *********************************/
static struct kobject *msm_perf_module_kobj(void)
{
#ifdef MODULE
	return kobject_get(&THIS_MODULE->mkobj.kobj);
#else
	return kset_find_obj(module_kset, KBUILD_MODNAME);
#endif
}

static struct kobject *msm_perf_create_group(const char *name,
					     const struct attribute_group *grp)
{
	struct kobject *module_kobj, *kobj;
	int ret;

	module_kobj = msm_perf_module_kobj();
	if (!module_kobj) {
		pr_err("Couldn't find module kobject\n");
		return NULL;
	}

	kobj = kobject_create_and_add(name, module_kobj);
	kobject_put(module_kobj);
	if (!kobj) {
		pr_err("Failed to add %s kobject\n", name);
		return NULL;
	}

	ret = sysfs_create_group(kobj, grp);
	if (ret) {
		pr_err("Failed to create %s sysfs: %d\n", name, ret);
		kobject_put(kobj);
		return NULL;
	}

	return kobj;
}

static int __init msm_performance_init(void)
{
	unsigned int cpu;
	int ret;

	if (!zalloc_cpumask_var(&limit_mask_min, GFP_KERNEL))
		return -ENOMEM;

	if (!zalloc_cpumask_var(&limit_mask_max, GFP_KERNEL)) {
		free_cpumask_var(limit_mask_min);
		return -ENOMEM;
	}

	for_each_possible_cpu(cpu)
		per_cpu(msm_perf_cpu_stats, cpu).max = UINT_MAX;

	events_kobj = msm_perf_create_group("events", &events_attr_group);
	notify_kobj = msm_perf_create_group("notify", &notify_attr_group);

	cpus_read_lock();
	for_each_possible_cpu(cpu) {
		if (!cpumask_test_cpu(cpu, cpu_online_mask))
			per_cpu(cpu_is_hp, cpu) = true;
	}

	init_pmu_counter();

	ret = cpuhp_setup_state_nocalls_cpuslocked(CPUHP_AP_ONLINE_DYN,
		"msm_performance_cpu_hotplug",
		hotplug_notify_up,
		hotplug_notify_down);
	if (ret < 0)
		pr_err("cpu hotplug state setup failed: %d\n", ret);
	else
		msm_perf_hp_state = ret;
	cpus_read_unlock();

	if (!IS_ENABLED(CONFIG_QCOM_PMU_LIB)) {
		ret = cpu_pm_register_notifier(&msm_perf_event_idle_nb);
		if (ret)
			pr_err("cpu pm notifier registration failed: %d\n", ret);
		else
			cpu_pm_nb_registered = true;
	}

	/* the freq limits and gfx events work without the optional parts */
	return 0;
}
module_init(msm_performance_init);

static void __exit msm_performance_exit(void)
{
	unsigned int cpu;

	if (cpu_pm_nb_registered)
		cpu_pm_unregister_notifier(&msm_perf_event_idle_nb);

	if (msm_perf_hp_state >= 0)
		cpuhp_remove_state_nocalls(msm_perf_hp_state);

	cpus_read_lock();
	mutex_lock(&perfevent_lock);
	for_each_possible_cpu(cpu) {
		WRITE_ONCE(per_cpu(cpu_is_hp, cpu), true);
		free_pmu_counters(cpu);
	}
	mutex_unlock(&perfevent_lock);
	cpus_read_unlock();

	cancel_work_sync(&cpu_hotplug_notify_work);

	if (notify_kobj) {
		sysfs_remove_group(notify_kobj, &notify_attr_group);
		kobject_put(notify_kobj);
	}
	if (events_kobj) {
		sysfs_remove_group(events_kobj, &events_attr_group);
		kobject_put(events_kobj);
	}

	mutex_lock(&msm_perf_freq_lock);
	freq_qos_request_cleanup();
	ready_for_freq_updates = false;
	mutex_unlock(&msm_perf_freq_lock);

	free_cpumask_var(limit_mask_max);
	free_cpumask_var(limit_mask_min);
}
module_exit(msm_performance_exit);

#if IS_ENABLED(CONFIG_QCOM_PMU_LIB)
MODULE_SOFTDEP("pre: qcom-pmu-lib");
#endif
MODULE_DESCRIPTION("QTI msm_performance: userspace CPU frequency limits and counters");
MODULE_LICENSE("GPL v2");
