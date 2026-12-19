/*
 *  Burst-Oriented Response Enhancer (BORE) CPU Scheduler
 *  Copyright (C) 2021-2025 Masahito Suzuki <firelzrd@gmail.com>
 */
#include <linux/math64.h>
#include <linux/string.h>
#include <linux/sched/bore.h>
#include "sched.h"

#ifdef CONFIG_SCHED_BORE
DEFINE_STATIC_KEY_TRUE(sched_bore_key);
int  __read_mostly sched_bore                   = 1;
int  __read_mostly sched_burst_inherit_type     = 2;
int  __read_mostly sched_burst_smoothness       = 1;
int  __read_mostly sched_burst_penalty_offset   = 24;
int  __read_mostly sched_burst_penalty_scale    = 1536;
uint __read_mostly sched_burst_cache_lifetime   = 75000000;

static int maxval_prio = 39;

#define MAX_BURST_PENALTY ((40U << 8) - 1)
#define BURST_CACHE_SAMPLE_LIMIT 63
#define BURST_CACHE_SCAN_LIMIT (BURST_CACHE_SAMPLE_LIMIT * 2)
#define BURST_CACHE_THREAD_LIMIT 126

static u32 bore_reciprocal_lut[BURST_CACHE_SAMPLE_LIMIT + 1];

DEFINE_STATIC_KEY_TRUE(sched_burst_inherit_key);
DEFINE_STATIC_KEY_TRUE(sched_burst_ancestor_key);

static inline u32 log2p1_u64_u32fp(u64 v, u8 fp)
{
	int clz, exponent;
	u32 mantissa;

	if (unlikely(!v))
		return 0;
	clz = __builtin_clzll(v);
	exponent = 64 - clz;
	mantissa = (u32)((v << clz) << 1 >> (64 - fp));
	return exponent << fp | mantissa;
}

static inline u32 calc_burst_penalty(u64 burst_time)
{
	u32 greed, tolerance, penalty, scaled_penalty;
	s32 diff, overflow;

	greed = log2p1_u64_u32fp(burst_time, 8);
	tolerance = sched_burst_penalty_offset << 8;
	diff = (s32)(greed - tolerance);
	penalty = diff & ~(diff >> 31);
	scaled_penalty = penalty * sched_burst_penalty_scale >> 10;
	overflow = scaled_penalty - MAX_BURST_PENALTY;
	return scaled_penalty - (overflow & ~(overflow >> 31));
}

static inline u32 binary_smooth(u32 new, u32 old)
{
	u32 is_growing, increment, shift, smoothed;

	is_growing = (new > old);
	increment = (new - old) * is_growing;
	shift = sched_burst_smoothness;
	smoothed = old + ((increment + (1U << shift) - 1) >> shift);
	return (new & ~(-is_growing)) | (smoothed & (-is_growing));
}

u8 effective_prio_bore(struct task_struct *p)
{
	int prio;
	s32 diff;

	prio = p->static_prio - MAX_RT_PRIO;
	if (static_branch_likely(&sched_bore_key))
		prio += bore_score(p);
	prio &= ~(prio >> 31);
	diff = prio - maxval_prio;
	prio -= (diff & ~(diff >> 31));
	return (u8)prio;
}

static void update_penalty(struct task_struct *p)
{
	struct bore_ctx *ctx;
	u8 prev_prio, new_prio;
	s32 diff;
	u16 max_val;
	u32 is_kthread;

	ctx = &p->bore;
	prev_prio = effective_prio_bore(p);

	diff = (s32)ctx->curr_penalty - (s32)ctx->prev_penalty;
	max_val = ctx->curr_penalty - (diff & (diff >> 31));
	is_kthread = !!(p->flags & PF_KTHREAD);
	ctx->penalty = max_val & -(s32)(!is_kthread);

	new_prio = effective_prio_bore(p);
	if (new_prio != prev_prio)
		reweight_task_by_prio(p, new_prio);
}

void update_curr_bore(struct task_struct *p, u64 delta_exec)
{
	struct bore_ctx *ctx;
	u32 curr_penalty;

	ctx = &p->bore;
	if (ctx->stop_update)
		return;

	ctx->burst_time += delta_exec;
	curr_penalty = ctx->curr_penalty = calc_burst_penalty(ctx->burst_time);

	if (curr_penalty <= ctx->prev_penalty)
		return;
	update_penalty(p);
}

void restart_burst_bore(struct task_struct *p)
{
	struct bore_ctx *ctx;
	u32 new_penalty;

	ctx = &p->bore;
	new_penalty = binary_smooth(ctx->curr_penalty, ctx->prev_penalty);
	ctx->prev_penalty = new_penalty;
	ctx->curr_penalty = 0;
	ctx->burst_time = 0;
	update_penalty(p);
}

static inline bool task_is_bore_eligible(struct task_struct *p)
{
	return p && p->sched_class == &fair_sched_class && !p->exit_state;
}

#ifndef for_each_child_task
#define for_each_child_task(p, t) \
	list_for_each_entry_rcu(t, &(p)->children, sibling)
#endif

static bool has_more_children(struct task_struct *p, u32 limit)
{
	struct task_struct *thread, *child;
	u32 count, thread_count;

	thread = p;
	count = 0;
	thread_count = 0;

	do {
		for_each_child_task(thread, child) {
			if (rcu_access_pointer(child->real_parent) != thread)
				break;
			if (++count > limit)
				return true;
		}
		thread = next_thread(thread);
	} while (thread != p && ++thread_count < BURST_CACHE_THREAD_LIMIT);

	return false;
}

static inline bool burst_cache_expired(struct bore_bc *bc, u64 now)
{
	struct bore_bc bc_val = { .value = READ_ONCE(bc->value) };
	u64 timestamp = (u64)bc_val.timestamp << BORE_BC_TIMESTAMP_SHIFT;

	return now - timestamp > (u64)sched_burst_cache_lifetime;
}

static void update_burst_cache(struct bore_bc *bc,
		struct task_struct *p, u32 count, u32 total, u64 now)
{
	u32 average;
	u16 max_penalty;
	struct bore_bc new_bc;

	average = (count == 1) ? total :
		(u32)(((u64)total * bore_reciprocal_lut[count]) >> 32);
	max_penalty = average > p->bore.penalty ?
		(u16)average : p->bore.penalty;

	new_bc.value = 0;
	new_bc.penalty = max_penalty;
	new_bc.timestamp = now >> BORE_BC_TIMESTAMP_SHIFT;
	WRITE_ONCE(bc->value, new_bc.value);
}

static void update_subtree_cache(struct task_struct *p, bool use_leaves,
		u64 now)
{
	struct task_struct *leader, *thread, *child, *sample, *next;
	u32 count, total, scan_count, thread_count;

	leader = p->group_leader;
	thread = p;
	count = 0;
	total = 0;
	scan_count = 0;
	thread_count = 0;

	do {
		for_each_child_task(thread, child) {
			if (rcu_access_pointer(child->real_parent) != thread)
				break;
			if (count >= BURST_CACHE_SAMPLE_LIMIT)
				goto done;
			if (scan_count++ >= BURST_CACHE_SCAN_LIMIT)
				goto done;

			sample = child;
			if (use_leaves) {
				next = list_first_or_null_rcu(
						&sample->children,
						struct task_struct, sibling);
				while (next) {
					sample = next;
					next = list_first_or_null_rcu(
							&sample->children,
							struct task_struct,
							sibling);
				}
			}

			if (!task_is_bore_eligible(sample))
				continue;
			count++;
			total += sample->bore.penalty;
		}
		thread = next_thread(thread);
	} while (thread != p && ++thread_count < BURST_CACHE_THREAD_LIMIT);
done:
	update_burst_cache(&leader->bore.subtree, leader, count, total, now);
}

static u32 inherit_from_parent(struct task_struct *parent,
		u64 clone_flags, u64 now)
{
	struct bore_bc bc_val;
	struct bore_bc *bc;

	if (clone_flags & CLONE_PARENT)
		parent = rcu_dereference(parent->real_parent);

	bc = &parent->group_leader->bore.subtree;

	if (burst_cache_expired(bc, now))
		update_subtree_cache(parent, false, now);

	bc_val.value = READ_ONCE(bc->value);
	return (u32)bc_val.penalty;
}

static u32 inherit_from_ancestor_hub(struct task_struct *parent,
		u64 clone_flags, u64 now)
{
	struct bore_bc bc_val;
	struct task_struct *ancestor, *next;
	struct bore_bc *bc;
	u32 known_children;

	ancestor = parent;
	known_children = 0;

	if (clone_flags & CLONE_PARENT) {
		ancestor = rcu_dereference(ancestor->real_parent);
		known_children = 1;
	}

	next = rcu_dereference(ancestor->real_parent);
	while (next != ancestor &&
	       burst_cache_expired(&ancestor->group_leader->bore.subtree,
				    now) &&
	       !has_more_children(ancestor, known_children)) {
		ancestor = next;
		known_children = 1;
		next = rcu_dereference(ancestor->real_parent);
	}

	bc = &ancestor->group_leader->bore.subtree;

	if (burst_cache_expired(bc, now))
		update_subtree_cache(ancestor, true, now);

	bc_val.value = READ_ONCE(bc->value);
	return (u32)bc_val.penalty;
}

static u32 inherit_from_thread_group(struct task_struct *p, u64 now)
{
	struct bore_bc bc_val;
	struct task_struct *leader, *sibling;
	struct bore_bc *bc;
	u32 count, total, scan_count;

	leader = p->group_leader;
	bc = &leader->bore.group;

	if (burst_cache_expired(bc, now)) {
		count = 0;
		total = 0;
		scan_count = 0;

		for_each_thread(leader, sibling) {
			if (count >= BURST_CACHE_SAMPLE_LIMIT)
				break;
			if (scan_count++ >= BURST_CACHE_SCAN_LIMIT)
				break;

			if (!task_is_bore_eligible(sibling))
				continue;
			count++;
			total += sibling->bore.penalty;
		}

		update_burst_cache(bc, leader, count, total, now);
	}

	bc_val.value = READ_ONCE(bc->value);
	return (u32)bc_val.penalty;
}

void task_fork_bore(struct task_struct *p,
		struct task_struct *parent, u64 clone_flags, u64 now)
{
	struct bore_ctx *ctx;
	u32 inherited_penalty;

	if (!static_branch_likely(&sched_bore_key) || !task_is_bore_eligible(p))
		return;

	rcu_read_lock();
	ctx = &p->bore;
	if (clone_flags & CLONE_THREAD)
		inherited_penalty = inherit_from_thread_group(parent, now);
	else if (static_branch_likely(&sched_burst_inherit_key))
		inherited_penalty =
			static_branch_likely(&sched_burst_ancestor_key) ?
			inherit_from_ancestor_hub(parent, clone_flags, now) :
			inherit_from_parent(parent, clone_flags, now);
	else
		inherited_penalty = 0;

	if (ctx->prev_penalty < inherited_penalty)
		ctx->prev_penalty = inherited_penalty;
	ctx->curr_penalty  = 0;
	ctx->burst_time    = 0;
	ctx->stop_update   = false;
	ctx->subtree.value = 0;
	ctx->group.value   = 0;
	update_penalty(p);
	rcu_read_unlock();
}

void reset_task_bore(struct task_struct *p)
{
	memset(&p->bore, 0, sizeof(struct bore_ctx));
}

static void update_inherit_type(void)
{
	switch (sched_burst_inherit_type) {
	case 1:
		static_branch_enable(&sched_burst_inherit_key);
		static_branch_disable(&sched_burst_ancestor_key);
		break;
	case 2:
		static_branch_enable(&sched_burst_inherit_key);
		static_branch_enable(&sched_burst_ancestor_key);
		break;
	default:
		static_branch_disable(&sched_burst_inherit_key);
		break;
	}
}

void __init sched_init_bore(void)
{
	int i;

	pr_info("%s %s by %s\n",
		SCHED_BORE_PROGNAME, SCHED_BORE_VERSION, SCHED_BORE_AUTHOR);

	bore_reciprocal_lut[0] = 0;
	for (i = 1; i <= BURST_CACHE_SAMPLE_LIMIT; i++)
		bore_reciprocal_lut[i] = (u32)div64_u64(0xffffffffULL + i, i);

	reset_task_bore(&init_task);
	update_inherit_type();
}

#ifdef CONFIG_SYSCTL
static void readjust_all_task_weights(void)
{
	struct task_struct *process, *task;
	struct rq *rq;
	unsigned long flags;

	write_lock_irq(&tasklist_lock);
	for_each_process_thread(process, task) {
		if (!task_is_bore_eligible(task))
			continue;
		rq = task_rq_lock(task, &flags);
		update_rq_clock(rq);
		reweight_task_by_prio(task, effective_prio_bore(task));
		task_rq_unlock(rq, task, &flags);
	}
	write_unlock_irq(&tasklist_lock);
}

int sched_bore_update_handler(struct ctl_table *table,
		int write, void __user *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dointvec_minmax(table, write, buffer, lenp, ppos);

	if (ret || !write)
		return ret;

	if (sched_bore)
		static_branch_enable(&sched_bore_key);
	else
		static_branch_disable(&sched_bore_key);

	readjust_all_task_weights();

	return 0;
}

int sched_burst_inherit_type_update_handler(struct ctl_table *table,
		int write, void __user *buffer, size_t *lenp, loff_t *ppos)
{
	int ret = proc_dointvec_minmax(table, write, buffer, lenp, ppos);

	if (ret || !write)
		return ret;

	update_inherit_type();

	return 0;
}
#endif /* CONFIG_SYSCTL */
#endif /* CONFIG_SCHED_BORE */
