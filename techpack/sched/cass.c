// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2023-2025 Sultan Alsawaf <sultan@kerneltoast.com>.
 * Copyright (C) 2026 Meddax <i@meru-ii.ru>.
 */

/* Capacity Aware Superset Scheduler placement and a busy-window clock floor on the vendor hooks */

#include <linux/cgroup.h>
#include <linux/cpufreq.h>
#include <linux/cpuidle.h>
#include <linux/kernfs.h>
#include <linux/module.h>
#include <linux/sched/clock.h>
#include <linux/seqlock.h>
#include <linux/soc/qcom/taoyao_perf_compat.h>
#include <trace/events/sched.h>
#include <trace/hooks/sched.h>

#include "kernel/sched/sched.h"

static bool enable = true;
module_param(enable, bool, 0644);
MODULE_PARM_DESC(enable, "Place CFS tasks with CASS");

static unsigned int eas_gate = 200;
module_param(eas_gate, uint, 0644);
MODULE_PARM_DESC(eas_gate, "Unboosted wakeups below this utilization keep energy aware placement");

static int newborn_util_max = -1;
module_param(newborn_util_max, int, 0644);
MODULE_PARM_DESC(newborn_util_max, "Most utilization a new task starts with, -1 = the kernel's");

static unsigned int rt_mode = 2;
module_param_named(rt, rt_mode, uint, 0644);
MODULE_PARM_DESC(rt, "RT task placement: 0 kernel, 1 CASS, 2 CASS small outside fg/rt, 3 CASS small always");

static unsigned int small_idle = 1;
module_param(small_idle, uint, 0644);
MODULE_PARM_DESC(small_idle,
		 "Smaller idle CPU first: 0 never, 1 outside latency sensitive groups, 2 always");

static bool sync_wake = true;
module_param(sync_wake, bool, 0644);
MODULE_PARM_DESC(sync_wake, "A sync wakee takes the waker's CPU when the waker is the only task there");

/* The foreground pipeline runs in a latency sensitive group, top-app / rt cgroups, or RT display/IRQ kthreads */
static inline bool cass_foreground(struct task_struct *p)
{
	struct task_group *tg;
	struct cgroup *cgrp;
	struct kernfs_node *kn;
	const char *name;

	if (rt_task(p) &&
	    (!(p->flags & PF_KTHREAD) || p->prio <= MAX_RT_PRIO - 16))
		return true;

	tg = task_group(p);
	if (tg->latency_sensitive)
		return true;

	cgrp = READ_ONCE(tg->css.cgroup);
	kn = cgrp ? READ_ONCE(cgrp->kn) : NULL;
	name = kn ? READ_ONCE(kn->name) : NULL;
	if (!name)
		return false;
	return (name[0] == 't' && !strcmp(name + 1, "op-app")) ||
	       (name[0] == 'r' && name[1] == 't' && !name[2]);
}

static unsigned int busy_window_ms = 16;
module_param(busy_window_ms, uint, 0644);
MODULE_PARM_DESC(busy_window_ms, "Clock floor from a cluster's busy share of a window, 0 off");

static unsigned int fork_busy_pct = 75;
module_param(fork_busy_pct, uint, 0644);
MODULE_PARM_DESC(fork_busy_pct,
		 "Forks while the CPUs stayed this busy (% of one CPU) for two windows start as usual, 0 off");

struct cass_busy {
	seqcount_t seq;
	u64 win_start;
	u64 busy_since;
	u64 cur;
	u64 prev;
	u64 prev2;
};

static DEFINE_PER_CPU(struct cass_busy, cass_busy);

static inline u64 cass_window_start(u64 now, u64 win)
{
	u64 rem;

	div64_u64_rem(now, win, &rem);
	return now - rem;
}

/* Account busy time up to @now; @prev keeps the busy time of the last complete window */
static void cass_busy_update(struct cass_busy *b, u64 now, u64 win)
{
	u64 start = b->win_start;
	u64 since = b->busy_since;
	u64 end = start + win;
	u64 lo = max(since, start);

	if (!start || now < start || now - start >= 2 * win) {
		/* A whole window passed with no event, so it was all busy or all idle */
		WRITE_ONCE(b->prev, since ? win : 0);
		WRITE_ONCE(b->prev2, b->prev);
		start = cass_window_start(now, win);
		WRITE_ONCE(b->win_start, start);
		WRITE_ONCE(b->cur, since && now > start ? now - start : 0);
	} else if (now >= end) {
		u64 cur = b->cur + (since && end > lo ? end - lo : 0);

		WRITE_ONCE(b->prev2, b->prev);
		WRITE_ONCE(b->prev, min(cur, win));
		WRITE_ONCE(b->win_start, end);
		WRITE_ONCE(b->cur, since ? now - end : 0);
	} else if (since && now > lo) {
		WRITE_ONCE(b->cur, b->cur + (now - lo));
	}

	if (since)
		WRITE_ONCE(b->busy_since, now);
}

static void cass_sched_switch(void *unused, bool preempt, struct task_struct *prev,
			      struct task_struct *next, unsigned int prev_state)
{
	struct cass_busy *b = this_cpu_ptr(&cass_busy);
	u64 win = (u64)READ_ONCE(busy_window_ms) * NSEC_PER_MSEC;
	u64 now;

	if (!win || is_idle_task(prev) == is_idle_task(next))
		return;

	now = sched_clock();
	raw_write_seqcount_begin(&b->seq);
	cass_busy_update(b, now, win);
	WRITE_ONCE(b->busy_since, is_idle_task(next) ? 0 : now);
	raw_write_seqcount_end(&b->seq);
}

/* Busy time of @cpu in the last two complete windows, read from another CPU without a lock */
static void cass_busy_windows(int cpu, u64 now, u64 win, u64 *last, u64 *before)
{
	struct cass_busy *b = per_cpu_ptr(&cass_busy, cpu);
	u64 start, since, cur, prev, prev2;
	unsigned int seq;

	do {
		seq = read_seqcount_begin(&b->seq);
		start = READ_ONCE(b->win_start);
		since = READ_ONCE(b->busy_since);
		cur = READ_ONCE(b->cur);
		prev = READ_ONCE(b->prev);
		prev2 = READ_ONCE(b->prev2);
	} while (read_seqcount_retry(&b->seq, seq));

	prev = min(prev, win);
	if (!start || (now >= start && now - start >= 2 * win)) {
		*last = since ? win : 0;
		*before = *last;
	} else if (now >= start + win) {
		u64 hi = start + win, lo = max(since, start);

		*last = min(cur + (since && hi > lo ? hi - lo : 0), win);
		*before = prev;
	} else {
		*last = prev;
		*before = min(prev2, win);
	}
}

/* True when the CPUs together stayed busy for two whole windows: a stream of work, not a burst */
static bool cass_sustained(void)
{
	unsigned int pct = READ_ONCE(fork_busy_pct);
	u64 win = (u64)READ_ONCE(busy_window_ms) * NSEC_PER_MSEC;
	u64 now, last = 0, before = 0, l, b4;
	int i;

	if (!pct || !win)
		return false;

	now = sched_clock();
	for_each_online_cpu(i) {
		cass_busy_windows(i, now, win, &l, &b4);
		last += l;
		before += b4;
	}

	return last * 100 >= win * pct && before * 100 >= win * pct;
}

struct cass_cpu_cand {
	int cpu;
	unsigned int exit_lat;
	bool preemptible;
	unsigned long cap;
	unsigned long cap_max;
	unsigned long cap_no_therm;
	unsigned long cap_orig;
	unsigned long eff_util;
	unsigned long hard_util;
	unsigned long util;
};

static inline unsigned long cass_task_util(struct task_struct *p)
{
	return max(READ_ONCE(p->se.avg.util_avg),
		   READ_ONCE(p->se.avg.util_est) & ~UTIL_AVG_UNCHANGED);
}

static inline bool cass_fits(unsigned long util, int cpu)
{
	unsigned long cap = cpu_rq(cpu)->cpu_capacity;

	/* The biggest CPU always fits: nothing faster exists, whatever its RT/IRQ pressure */
	return util * 1280 < cap * 1024 ||
	       arch_scale_cpu_capacity(cpu) == SCHED_CAPACITY_SCALE;
}

static inline unsigned int cass_nr_runnable(const struct rq *rq)
{
	unsigned int nr = READ_ONCE(rq->nr_running);
	unsigned int delayed = READ_ONCE(rq->cfs.h_nr_delayed);

	return nr > delayed ? nr - delayed : 0;
}

static inline bool cass_idle_cpu(int cpu, struct task_struct *p)
{
	struct rq *rq = cpu_rq(cpu);
	unsigned int runnable;

	if (cpu_busy_with_softirqs(cpu))
		return false;

	if (available_idle_cpu(cpu))
		return true;

	/* A runqueue with only SCHED_IDLE tasks counts as idle for a normal task */
	runnable = cass_nr_runnable(rq);
	return runnable && runnable == READ_ONCE(rq->cfs.idle_h_nr_running) &&
	       !task_has_idle_policy(p);
}

static inline unsigned long cass_max_freq_cap(int cpu, unsigned long cap_orig)
{
	struct cpufreq_policy *policy = cpufreq_cpu_get_raw(cpu);
	unsigned int max_freq;

	if (!policy || !policy->cpuinfo.max_freq)
		return cap_orig;

	max_freq = min(READ_ONCE(policy->max), policy->cpuinfo.max_freq);
	return max_freq * cap_orig / policy->cpuinfo.max_freq;
}

static void cass_cpu_util(struct cass_cpu_cand *c, struct task_struct *p,
			  int this_cpu, bool sync, bool rt)
{
	struct rq *rq = cpu_rq(c->cpu);
	struct cfs_rq *cfs_rq = &rq->cfs;
	unsigned long est;

	c->util = READ_ONCE(cfs_rq->avg.util_avg);
	if (!rt && (c->cpu != task_cpu(p) || !READ_ONCE(p->se.avg.last_update_time)))
		c->util += READ_ONCE(p->se.avg.util_avg);

	if (sched_feat(UTIL_EST)) {
		est = READ_ONCE(cfs_rq->avg.util_est);
		if (!rt && (c->cpu != task_cpu(p) || !p->on_rq))
			est += READ_ONCE(p->se.avg.util_est) & ~UTIL_AVG_UNCHANGED;
		if (est > c->util) {
			/* Don't deduct current's util from estimated util */
			sync = false;
			c->util = est;
		}
	}

	/* A sync wake deducts current's util unless current is RT, which has no PELT */
	if (sync && c->cpu == this_cpu && !rt_task(current))
		c->util -= min(c->util, READ_ONCE(current->se.avg.util_avg));

	c->hard_util = cpu_util_rt(rq) + cpu_util_dl(rq) + cpu_util_irq(rq);
	c->cap = c->cap_max - min(c->hard_util, c->cap_max - 1);
	c->cap_no_therm = c->cap_orig - min(c->hard_util, c->cap_orig - 1);
}

/* The prime CPU is the last possible CPU when its capacity exceeds the preceding CPU */
static inline bool cass_prime_cpu(const struct cass_cpu_cand *c)
{
	unsigned int last = cpumask_last(cpu_possible_mask);
	unsigned int prev;

	if (last == 0 || last >= nr_cpu_ids || c->cpu != last)
		return false;

	prev = find_last_bit(cpumask_bits(cpu_possible_mask), last);
	return prev < last &&
	       arch_scale_cpu_capacity(prev) < SCHED_CAPACITY_SCALE;
}

/* Returns true if @a is a better CPU than @b */
static bool cass_cpu_better(const struct cass_cpu_cand *a,
			    const struct cass_cpu_cand *b, unsigned long p_util,
			    int this_cpu, int prev_cpu, bool sync, bool small,
			    bool rt)
{
#define cass_cmp(a, b) ({ res = (a) - (b); })
#define cass_eq(a, b) ({ res = (a) == (b); })
	long res;

	/* Prefer a CPU that @p can immediately preempt over one blocked by higher-prio RT */
	if (rt && cass_cmp(a->preemptible, b->preemptible))
		goto done;

	/* Prefer the CPU that's not overloaded */
	if (cass_cmp(b->eff_util / b->cap_max, a->eff_util / a->cap_max))
		goto done;

	/* Prefer the CPU that's less overloaded if they're both overloaded */
	if (b->eff_util > b->cap_max && a->eff_util > a->cap_max &&
	    cass_cmp(b->eff_util * SCHED_CAPACITY_SCALE / b->cap_max,
		     a->eff_util * SCHED_CAPACITY_SCALE / a->cap_max))
		goto done;

	/* Prefer the CPU that fits the task */
	if (cass_cmp(cass_fits(p_util, a->cpu), cass_fits(p_util, b->cpu)))
		goto done;

	/* Prefer an idle CPU over a busy CPU when both fit the task */
	if (cass_cmp(!!a->exit_lat, !!b->exit_lat))
		goto done;

	/*
	 * Keep prime in reserve when small placement is requested or when
	 * comparing against another big (Gold) CPU, while allowing !small
	 * tasks to take an idle prime CPU ahead of Silver when Gold is busy.
	 */
	if ((small || min(a->cap_orig, b->cap_orig) > arch_scale_cpu_capacity(0)) &&
	    cass_cmp(cass_prime_cpu(b), cass_prime_cpu(a)))
		goto done;

	/* Prefer the smaller idle CPU for a task that fits it, sync wakes aside */
	if (small && a->exit_lat && b->exit_lat &&
	    cass_fits(p_util, a->cpu) &&
	    !(sync && (a->cpu == this_cpu || b->cpu == this_cpu)) &&
	    cass_cmp(b->cap_orig, a->cap_orig))
		goto done;

	/* Prefer a higher-capacity idle CPU for latency-sensitive / foreground tasks */
	if (!small && a->exit_lat && b->exit_lat && cass_cmp(a->cap, b->cap))
		goto done;

	/* Keep cache-hot prev_cpu over an equal-capacity idle sibling on PELT noise */
	if (a->exit_lat && b->exit_lat && a->cap_orig == b->cap_orig &&
	    (a->cpu == prev_cpu || b->cpu == prev_cpu) &&
	    abs((long)a->util - (long)b->util) < 32) {
		res = (a->cpu == prev_cpu) ? 1 : -1;
		goto done;
	}

	/* Prefer the CPU with lower relative utilization */
	if (cass_cmp(b->util, a->util))
		goto done;

	/* Prefer the current CPU for sync wakes */
	if (sync && (cass_eq(a->cpu, this_cpu) || !cass_cmp(b->cpu, this_cpu)))
		goto done;

	/* Prefer the CPU with higher capacity */
	if (cass_cmp(a->cap, b->cap))
		goto done;

	/* Prefer the CPU with lower idle exit latency */
	if (cass_cmp(b->exit_lat, a->exit_lat))
		goto done;

	/* Prefer the previous CPU; all CPUs here share one LLC, so no cache tiebreak */
	if (cass_eq(a->cpu, prev_cpu) || !cass_cmp(b->cpu, prev_cpu))
		goto done;

done:
	/* @a is a better CPU than @b if @res is positive */
	return res > 0;
#undef cass_cmp
#undef cass_eq
}

static int cass_best_cpu(struct task_struct *p, int prev_cpu, bool sync,
			 unsigned long p_util, bool rt)
{
	/* Initialize @best so an empty active intersection falls back cleanly */
	struct cass_cpu_cand cands[2] = { { .cpu = -1 } }, *best = cands;
	const struct cpufreq_policy *last_pol = NULL;
	unsigned long cluster_cap_orig = 0, cluster_cap_pol = 0, cluster_min_cap = 0;
	int this_cpu = raw_smp_processor_id();
	unsigned long uc_min, uc_max, eff_min, fit_util;
	bool cluster_is_prime = false;
	bool has_idle = false, small;
	int cidx = 0, cpu;

	uc_max = uclamp_eff_value(p, UCLAMP_MAX);
	uc_min = min(uclamp_eff_value(p, UCLAMP_MIN), uc_max);
	p_util = min(p_util, uc_max);
	eff_min = uc_min * 960 / SCHED_CAPACITY_SCALE;
	fit_util = max(p_util, eff_min * 1024 / 1280);

	/* The foreground pipeline and active spread boosts take the faster idle CPU */
	if (rt) {
		unsigned int rm = READ_ONCE(rt_mode);

		small = rm == 3 ||
			(rm == 2 && !cass_foreground(p) &&
			 !taoyao_perf_prefer_spread());
	} else {
		unsigned int sm = READ_ONCE(small_idle);

		small = !p->in_iowait &&
			(sm == 2 ||
			 (sm && !cass_foreground(p) &&
			  !taoyao_perf_prefer_spread()));
	}

	/* The waker sleeps next, so its big CPU frees up without an idle exit or a migration */
	if (sync && !rt && READ_ONCE(sync_wake) && in_task() &&
	    cass_nr_runnable(cpu_rq(this_cpu)) == 1 && !rt_task(current) &&
	    cpumask_test_cpu(this_cpu, p->cpus_ptr) &&
	    cpumask_test_cpu(this_cpu, cpu_active_mask) &&
	    arch_scale_cpu_capacity(this_cpu) * 1024 >=
	    SCHED_CAPACITY_SCALE * 800 &&
	    eff_min <= cass_max_freq_cap(this_cpu, arch_scale_cpu_capacity(this_cpu)) &&
	    cass_fits(fit_util, this_cpu))
		return this_cpu;

	/* Not preemptible here, so idle_get_state() needs no rcu_read_lock() */
	for_each_cpu_and(cpu, p->cpus_ptr, cpu_active_mask) {
		struct cass_cpu_cand *curr = &cands[cidx];
		struct cpuidle_state *idle_state;
		struct cpufreq_policy *pol = cpufreq_cpu_get_raw(cpu);
		struct rq *rq = cpu_rq(cpu);
		unsigned long hw;

		if (pol != last_pol || !pol) {
			last_pol = pol;
			cluster_cap_orig = arch_scale_cpu_capacity(cpu);
			if (pol && pol->cpuinfo.max_freq) {
				unsigned int max_f = min(READ_ONCE(pol->max),
							 pol->cpuinfo.max_freq);

				cluster_cap_pol = max_f * cluster_cap_orig /
						  pol->cpuinfo.max_freq;
				cluster_min_cap = READ_ONCE(pol->min) * cluster_cap_orig /
						  pol->cpuinfo.max_freq;
			} else {
				cluster_cap_pol = cluster_cap_orig;
				cluster_min_cap = 0;
			}
			curr->cpu = cpu;
			cluster_is_prime = cass_prime_cpu(curr);
		}

		curr->cap_orig = cluster_cap_orig;
		hw = READ_ONCE(rq->avg_hw.load_avg);
		curr->cap_max = min(cluster_cap_pol,
				    curr->cap_orig - min(hw, curr->cap_orig - 1));

		/* Prefer the CPU that more closely meets the uclamp minimum */
		if (curr->cap_max < eff_min && curr->cap_max < best->cap_max)
			continue;

		/* For sync wakes the waker's CPU counts as idle if current is its only task */
		curr->cpu = cpu;
		if ((sync && cpu == this_cpu && cass_nr_runnable(rq) == 1) ||
		    cass_idle_cpu(cpu, p)) {
			/* Idle fitting CPUs win unless @p is boosted past floor or it is prime */
			if (!has_idle &&
			    uc_min <= cluster_min_cap &&
			    !cluster_is_prime &&
			    cass_fits(fit_util, cpu)) {
				best = curr;
				has_idle = true;
			}

			/* Nonzero exit latency indicates this CPU is idle */
			curr->exit_lat = 1;
			idle_state = idle_get_state(rq);
			if (idle_state)
				curr->exit_lat += idle_state->exit_latency;
		} else {
			/* Skip non-idle CPUs if there's an idle fitting candidate */
			if (has_idle)
				continue;

			curr->exit_lat = 0;
		}

		curr->preemptible = !rt || curr->exit_lat > 0 ||
				    READ_ONCE(rq->rt.highest_prio.curr) > p->prio;

		cass_cpu_util(curr, p, this_cpu, sync, rt);

		/* Actual CPU utilization tells whether a throttled CPU is overloaded */
		curr->eff_util = curr->util + curr->hard_util;

		/* Relative util without thermal pressure: throttled CPUs get no higher P-states */
		curr->util = curr->util * SCHED_CAPACITY_SCALE / curr->cap_no_therm;

		if (best == curr ||
		    cass_cpu_better(curr, best, fit_util, this_cpu, prev_cpu,
				    sync, small, rt)) {
			best = curr;
			cidx ^= 1;
		}
	}

	return best->cpu >= 0 ? best->cpu : prev_cpu;
}

static void cass_select_task_rq_fair(void *unused, struct task_struct *p,
				     int prev_cpu, int sd_flag, int wake_flags,
				     int *new_cpu)
{
	unsigned long p_util;
	bool sync;

	if (!READ_ONCE(enable))
		return;

	/* Let fair.c place execve() tasks across capacity groups */
	if (sd_flag & SD_BALANCE_EXEC)
		return;

	if ((wake_flags & WF_CURRENT_CPU) ||
	    unlikely(!cpumask_intersects(p->cpus_ptr, cpu_active_mask)))
		return;

	p_util = cass_task_util(p);

	/* Light unboosted background wakeups stay with energy aware placement while it runs */
	if ((wake_flags & WF_TTWU) && !p->in_iowait &&
	    sched_energy_enabled() &&
	    !READ_ONCE(this_rq()->rd->overutilized) &&
	    min(p_util, uclamp_eff_value(p, UCLAMP_MAX)) < READ_ONCE(eas_gate) &&
	    !uclamp_eff_value(p, UCLAMP_MIN) && !cass_foreground(p) &&
	    !taoyao_perf_prefer_spread())
		return;

	/* A fork inside a stream of work is placed the kernel's way */
	if ((sd_flag & SD_BALANCE_FORK) && cass_sustained())
		return;

	sync = (wake_flags & WF_SYNC) && !(current->flags & PF_EXITING);
	*new_cpu = cass_best_cpu(p, prev_cpu, sync, p_util, false);
}

static void cass_select_task_rq_rt(void *unused, struct task_struct *p,
				   int prev_cpu, int sd_flag, int wake_flags,
				   int *new_cpu)
{
	bool sync;

	if (!READ_ONCE(rt_mode))
		return;

	/* Only wakeups and forks pick a CPU; RT tasks have no PELT util of their own */
	if ((wake_flags & WF_CURRENT_CPU) ||
	    !(wake_flags & (WF_TTWU | WF_FORK)) ||
	    unlikely(!cpumask_intersects(p->cpus_ptr, cpu_active_mask)))
		return;

	sync = (wake_flags & WF_SYNC) && !(current->flags & PF_EXITING);
	*new_cpu = cass_best_cpu(p, prev_cpu, sync, 0, true);
}

/* PELT forgets the work of ended tasks, so a CPU's busy share keeps a floor under the clock */
static void cass_cpu_util_cfs_boost(void *unused, int cpu, unsigned long *ret)
{
	u64 win = (u64)READ_ONCE(busy_window_ms) * NSEC_PER_MSEC;
	struct cfs_rq *cfs_rq = &cpu_rq(cpu)->cfs;
	unsigned long util, cap = arch_scale_cpu_capacity(cpu);
	u64 busy, before;

	if (!win || !READ_ONCE(cfs_rq->h_nr_runnable))
		return;

	/* The kernel's own value first, as cpu_util(cpu, NULL, -1, 1) gives it */
	util = max(READ_ONCE(cfs_rq->avg.util_avg), READ_ONCE(cfs_rq->avg.runnable_avg));
	if (sched_feat(UTIL_EST))
		util = max_t(unsigned long, util, READ_ONCE(cfs_rq->avg.util_est));
	util = min(util, cap);

	cass_busy_windows(cpu, sched_clock(), win, &busy, &before);
	busy = min(busy, win);

	/*
	 * Busy share times capacity at the current clock = the work this CPU did,
	 * scaled by 1.125x so >90%-busy short-task bursts step up to Fmax while <90% never latches.
	 * Keeping this per-CPU preserves migrate_util ranking in find_busiest_queue() while
	 * sugov_next_freq_shared() still takes the cluster maximum in O(N) instead of O(N^2).
	 */
	busy = div64_u64(busy * cap * READ_ONCE(per_cpu(arch_freq_scale, cpu)),
			 win * (SCHED_CAPACITY_SCALE + (SCHED_CAPACITY_SCALE >> 3)));
	*ret = max_t(unsigned long, util, min_t(unsigned long, busy, cap));
}

static void cass_post_init_entity_util_avg(void *unused, struct sched_entity *se)
{
	int max = READ_ONCE(newborn_util_max);

	if (max < 0 || !entity_is_task(se))
		return;
	max = min(max, (int)SCHED_CAPACITY_SCALE);
	if (se->avg.util_avg <= max || cass_sustained())
		return;

	se->avg.util_avg = max;
	se->avg.runnable_avg = max;
}

static int __init sched_cass_init(void)
{
	int cpu, ret;

	for_each_possible_cpu(cpu)
		seqcount_init(&per_cpu(cass_busy, cpu).seq);

	ret = register_trace_sched_switch(cass_sched_switch, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_rvh_select_task_rq_fair(cass_select_task_rq_fair, NULL);
	if (ret) {
		unregister_trace_sched_switch(cass_sched_switch, NULL);
		tracepoint_synchronize_unregister();
		return ret;
	}

	/*
	 * ACK restricted vendor hooks (DECLARE_RESTRICTED_HOOK) have no
	 * unregister API; once a callback is bound, returning an error from
	 * module_init would free module text under a live rvh pointer.
	 */
	ret = register_trace_android_rvh_select_task_rq_rt(cass_select_task_rq_rt, NULL);
	if (ret)
		pr_warn("cass: failed to register select_task_rq_rt hook: %d\n", ret);

	ret = register_trace_android_rvh_cpu_util_cfs_boost(cass_cpu_util_cfs_boost, NULL);
	if (ret)
		pr_warn("cass: failed to register cpu_util_cfs_boost hook: %d\n", ret);

	ret = register_trace_android_rvh_post_init_entity_util_avg(cass_post_init_entity_util_avg,
								   NULL);
	if (ret)
		pr_warn("cass: failed to register post_init_entity_util_avg hook: %d\n", ret);

	return 0;
}
module_init(sched_cass_init);

MODULE_DESCRIPTION("Capacity Aware Superset Scheduler task placement");
MODULE_LICENSE("GPL");
