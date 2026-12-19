/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Piece-Of-Cake (POC) CPU Selector
 *
 * Fast idle CPU selector inspired by RitzDaCat's scx_cake scheduler
 * "Piece of Cake" - making idle CPU search a piece of cake!
 *
 * Tracks idle state in per-LLC atomic64_t bitmaps with lock-free
 * atomic64_read/or/andnot for O(1) idle CPU lookup.
 * Supports up to 64 CPUs per LLC (single 64-bit word).
 * Includes affinity-aware filtering via cpumask intersection.
 *
 * When the fast path is not eligible (LLC exceeds 64 CPUs),
 * returns -1 to let CFS standard select_idle_cpu handle it.
 *
 * Copyright (C) 2026 Masahito Suzuki
 *
 * Acknowledgements:
 *   This work is heavily inspired by RitzDaCat's scx_cake scheduler.
 *
 *   The select_idle_sibling() restructuring on which the POC fast
 *   path depends (is_idle_core() helper, @sync parameter, hoisting
 *   the recent_used_cpu check to the function top, switching the
 *   target fast-return to is_idle_core()) is adapted from:
 *
 *     Andrea Righi, Mario Roy, and Eric Naim
 *     ("sched/fair: Prefer the previous cpu for wakeup")
 *
 *       - Andrea Righi: is_idle_core() helper and idle-core
 *         target selection in select_idle_sibling()
 *       - Mario Roy: prev-cpu preference and recent_used_cpu
 *         hoisting with idle-core check
 *
 *   Special thanks to the algorithm inventors whose research enabled
 *   the O(1) techniques used in this implementation:
 *
 *     - Prashant Pandey, Michael A. Bender, Rob Johnson
 *       ("A Fast x86 Implementation of Select")
 *
 *     - Daniel Lemire
 *       ("Fast Random Integer Generation in an Interval")
 */

#include <linux/prefetch.h>
#include <linux/cpu.h>
#include <linux/kobject.h>
#include <linux/rcupdate.h>
#include <linux/sysctl.h>
#include <linux/sysfs.h>
#include <linux/topology.h>

#ifdef CONFIG_SCHED_POC_SELECTOR

/**************************************************************
 * Version Information:
 */

#define SCHED_POC_SELECTOR_AUTHOR   "Masahito Suzuki"
#define SCHED_POC_SELECTOR_PROGNAME "Piece-Of-Cake (POC) CPU Selector"

#define SCHED_POC_SELECTOR_VERSION  "3.0.2"

/**************************************************************
 * Static keys:
 */

/*
 * Runtime control: poc_selector_active (static key)
 * Derived from: sched_poc_selector
 *
 * sched_poc_selector: user-visible sysctl (kernel.sched_poc_selector),
 *                     plain bool, default true.
 * poc_selector_active: the actual static key gating all POC hot paths.
 *                      Enabled only when sched_poc_selector.
 *                      On enable transition, poc_resync_idle_state() is called.
 */
DEFINE_STATIC_KEY_TRUE(poc_selector_active);
static bool sched_poc_selector = true;

/*
 * SMT fallback control: sched_poc_smt_fallback
 * (sysctl kernel.sched_poc_smt_fallback)
 *
 * When enabled, POC bails out to CFS when no idle
 * cores exist (has_idle_cores == false).  CFS then handles
 * SMT sibling selection via select_idle_smt(prev) and
 * nr_idle_scan-limited select_idle_cpu().
 *
 * When disabled (default), POC handles SMT sibling selection
 * itself, trying prev's SMT sibling for cache locality, then
 * LLC-wide RR search for remaining idle CPUs.  With
 * greedy_search=0, Level 5/6 is gated by nr_idle_scan (SIS_UTIL):
 * when LLC utilization exceeds ~85%, broader SMT search is skipped.
 */
DEFINE_STATIC_KEY_FALSE(sched_poc_smt_fallback);

/*
 * SMT consecutive layout: sd_share->poc_smt_consecutive
 *
 * When true, SMT siblings occupy consecutive LLC-relative
 * positions (e.g., CPU 0,1 / 2,3 / ...).  The idle core mask is
 * derived from the idle CPU mask via bit-parallel operations:
 *   core_mask = cpu_mask & (cpu_mask >> 1) & 0x5555555555555555ULL
 *
 * Cleared per LLC at topology init if non-consecutive 2-way SMT or
 * >2-way SMT is detected.
 */

/*
 * SMT uniform 2-way layout: sd_share->poc_smt_uniform
 *
 * When true (default), all cores in every LLC have uniform 2-way SMT
 * with a constant stride between siblings.  The idle core mask is
 * derived at read time via:
 *   core_mask = cpu_mask & (cpu_mask >> poc_smt_shift) & poc_primary_mask
 *
 * This covers both consecutive (stride=1) and stride-N (e.g., Intel
 * Xeon) layouts without write-path overhead.
 *
 * When false (>2-way SMT or non-uniform topology), falls back to the
 * tier-3 read-time derivation from the per-CPU SMT sibling masks.
 *
 * Cleared per LLC at topology init if it contains non-2-way or
 * non-uniform SMT.
 */

/*
 * Target CPU sticky: sched_poc_target_sticky
 * (sysctl kernel.sched_poc_target_sticky)
 *
 * When enabled, if the target CPU is idle in the bitmap, return it
 * immediately — regardless of whether its core is fully idle.
 * Target is the CPU select_task_rq_fair() chose: prev, or the waker's
 * CPU for a wakeup wake_affine() pulled.  Taking it even with a busy
 * SMT sibling keeps that CPU's warm TLB/L1/L2 state.
 *
 * SMT only (without SMT an idle target CPU is an idle core, Level 1t).
 * Checked after Level 0s (saturation) and the idle core mask, before
 * Level 1p.  An idle target core was already taken by Level 1t.
 * Default: disabled.
 */
DEFINE_STATIC_KEY_FALSE(sched_poc_target_sticky);

/*
 * Greedy search: sched_poc_greedy_search
 * (sysctl kernel.sched_poc_greedy_search)
 *
 * When enabled, POC always attempts Level 5/6 (LLC-wide SMT sibling
 * search) regardless of utilization, ignoring the SIS_UTIL overload
 * gate (nr_idle_scan == 0).  This may benefit latency-sensitive
 * workloads that want to find any idle CPU at all costs.
 *
 * When disabled, POC skips Level 5/6 under overload,
 * returning -2 to also skip CFS fallback search.
 *
 * Default: enabled.
 */
DEFINE_STATIC_KEY_TRUE(sched_poc_greedy_search);


/*
 * Packed priority search: sd_share->poc_packed
 *
 * When true (default), per-LLC CPU count is ≤ 32, enabling packed
 * priority search.  Cluster candidates (Level 2) and LLC-wide
 * candidates (Level 3) are packed into a single 64-bit word:
 *
 *   bits [31:0]:  cluster idle candidates (high priority)
 *   bits [63:32]: all LLC idle candidates (low priority)
 *
 * A single TZCNT resolves both levels simultaneously.
 * ror32-based rotation distributes selections across idle CPUs.
 *
 * When false (LLC > 32 CPUs), falls back to separate cluster
 * search + PTSELECT-based RR.
 *
 * Cleared per LLC at topology init if it has > 32 CPUs.
 */

/*
 * Improved RR strategy: sched_poc_rr_improved
 * (sysctl kernel.sched_poc_rr_improved)
 *
 * When enabled (default), idle CPU selection in poc_select_rr,
 * poc_cluster_search, and the packed priority search uses an
 * improved RR strategy combining two techniques:
 *   1. total size case-split (1/2/>=3): direct / interleave / full
 *   2. golden-ratio scrambling (Lemire fastrange)
 *
 * When disabled, the current strategy is used unchanged:
 *   - poc_select_rr:   poc_rr_step[] table (perfect RR)
 *   - poc_cluster_search: ctz lowest-bit selection (no RR)
 *   - packed search:   ror32(counter & 31)
 *
 * The current path is preserved as the A/B-testing baseline;
 * once the improved path is validated, the legacy code will
 * be removed in a follow-up.
 */
DEFINE_STATIC_KEY_TRUE(sched_poc_rr_improved);

/*
 * Waker-yield handoff static key (sysctl kernel.sched_poc_waker_yield).
 *
 * WF_SYNC promises that the waker blocks right after the wake, freeing
 * its CPU within microseconds.  When enabled, a sync wakeup that
 * wake_affine() pulled to the waker's CPU is placed on that CPU itself
 * (Level 0w): zero follow-on migration, warm L1/L2/TLB.  Many wakers
 * break the promise, so each waker's recent sync wakes are learned, and
 * only one whose lies cost less than its kept promises gain gets the
 * handoff (poc_sync_waker_trusted() in fair.c).
 *
 * When disabled, every wakeup is placed as for a dishonest waker; the
 * history is still learned.  Default on: kept as the A/B baseline.
 */
DEFINE_STATIC_KEY_TRUE(sched_poc_waker_yield);

/**************************************************************
 * Per-LLC shared state storage:
 *
 * 4.4 has no struct sched_domain_shared attached to sched domains, so
 * poc_selector.h emulates it.  Slots are keyed by the LLC's base CPU and
 * allocated at most once per LLC; sd_llc_shared points at them per CPU.
 */
#define POC_NR_LLC 8
static struct sched_domain_shared poc_llcs[POC_NR_LLC];
static int poc_llc_nr;
DEFINE_PER_CPU(struct sched_domain_shared *, sd_llc_shared);

/**************************************************************
 * Debug counters (sysctl kernel.sched_poc_count):
 *
 * Per-CPU counters for each selection level hit.
 * Guarded by static key — zero overhead when disabled (default).
 * Aggregated across all CPUs and exposed via sysfs.
 */
enum poc_level {
	POC_LV0W = 0,	/* waker-yield: the sync waker's own CPU */
	POC_LV1S,		/* target CPU sticky (L1/TLB affinity) */
	POC_LV1T,		/* target core idle */
	POC_LV1P,		/* prev core idle */
	POC_LV1R,		/* recent core idle */
	POC_LV2,		/* idle core in L2 cluster */
	POC_LV3,		/* idle core across LLC (RR) */
	POC_LV4P,		/* prev's SMT sibling (cache locality) */
	POC_LV4R,		/* recent's SMT sibling (warm cache) */
	POC_LV4T,		/* target's SMT sibling */
	POC_LV5,		/* idle CPU in L2 cluster */
	POC_LV6,		/* idle CPU across LLC (RR) */
	POC_FALLBACK,	/* POC returned -1, CFS fallback */
	POC_NR_LEVELS
};

#define POC_SMT_LEVEL_OFFSET (POC_LV5 - POC_LV2)

DEFINE_STATIC_KEY_FALSE(sched_poc_count_enabled);

static DEFINE_PER_CPU(unsigned long[POC_NR_LEVELS], poc_debug_cnt);

static __always_inline void poc_count(enum poc_level lv)
{
	if (static_branch_unlikely(&sched_poc_count_enabled))
		__this_cpu_inc(poc_debug_cnt[lv]);
}

/**************************************************************
 * Per-CPU round-robin counter and division-free mapping:
 */

/*
 * POC_HASH_MULT / POC_SCRAMBLE — Golden-ratio scrambling
 *
 * Multiplying a 32-bit counter by ⌊2^32 / φ⌋ = 0x9E3779B9 scatters
 * consecutive values across the 32-bit output space with good
 * avalanche properties (Knuth's multiplicative hash, TAOCP Vol. 3).
 * The scrambled value feeds POC_FASTRANGE for uniform [0, range)
 * mapping in the improved RR path, or is used directly with a bit
 * shift to derive an uncorrelated rotation amount in packed search.
 */
#define POC_HASH_MULT 0x9E3779B9U  /* golden ratio * 2^32 */
#define POC_SCRAMBLE(counter) ((u32)(counter) * POC_HASH_MULT)

/*
 * Per-CPU round-robin counter for idle CPU selection.
 * Each CPU starts at a different offset to reduce cross-CPU
 * collision probability.  Combined with poc_rr_step[] and
 * POC_FIXED_MOD16, consecutive calls on the same CPU produce
 * perfect round-robin: each call picks a different idle CPU
 * until all candidates have been visited.
 */
static DEFINE_PER_CPU(u32, poc_rr_counter);

/*
 * Division-free modulo via 16-bit fixed-point reciprocal multiplication
 *
 * The multiply-and-shift technique is inspired by:
 *   D. Lemire, "Fast Random Integer Generation in an Interval",
 *   ACM Trans. Model. Comput. Simul. 29, 1, Article 3, 2019.
 *
 * Combined with poc_rr_step[], this replaces modulo with two
 * multiplications and a shift:
 *   phase = (u16)(counter * poc_rr_step[total - 1])
 *   pick  = POC_FIXED_MOD16(phase, total)
 *
 * Proof that pick == counter % total (for total ≤ 64):
 *   Let S = ceil(2^16 / N).  For k in [0, N):
 *     k*S*N / 2^16 ∈ [k, k + kN/2^16)
 *   Since kN < N² ≤ 64² = 4096 ≪ 2^16, floor(kN/2^16) = 0,
 *   so floor(k*S*N / 2^16) = k.  QED.
 */
#define POC_FIXED_MOD16(phase, range) ((u32)(((u32)(phase) * (u32)(range)) >> 16))

/*
 * POC_FASTRANGE — Map a 32-bit scrambled value to [0, range)
 *
 * Implements Lemire's fastrange technique:
 *   D. Lemire, "Fast Random Integer Generation in an Interval",
 *   ACM Trans. Model. Comput. Simul. 29, 1, Article 3, 2019.
 *
 * Computes (seed * range) >> 32, giving a uniform mapping of
 * a 32-bit seed into [0, range) using only one 64-bit multiply
 * and a shift.  Used with golden-ratio hashing for pseudo-random
 * RR distribution in the improved RR path.
 */
#define POC_FASTRANGE(seed, range) ((u32)(((u64)(seed) * (u32)(range)) >> 32))

/*
 * RR step table: poc_rr_step[n-1] = ceil(2^16 / n) for n = 1..64
 *
 * Indexed by (total - 1) where total = popcount(idle mask).
 * total == 0 is unreachable (caller guarantees mask != 0).
 * 64 entries × 2 bytes = 128 bytes = exactly 2 cache lines.
 */
static const u16 poc_rr_step[64] = {
	     0, 0x8000, 0x5556, 0x4000,	0x3334, 0x2AAB, 0x2493, 0x2000,	/*  1.. 8 */
	0x1C72, 0x199A, 0x1746, 0x1556,	0x13B2, 0x124A, 0x1112, 0x1000,	/*  9..16 */
	0x0F10, 0x0E39, 0x0D7A, 0x0CCD,	0x0C31, 0x0BA3, 0x0B22, 0x0AAB,	/* 17..24 */
	0x0A3E, 0x09D9, 0x097C, 0x0925,	0x08D4, 0x0889, 0x0843, 0x0800,	/* 25..32 */
	0x07C2, 0x0788, 0x0751, 0x071D,	0x06EC, 0x06BD, 0x0691, 0x0667,	/* 33..40 */
	0x063F, 0x0619, 0x05F5, 0x05D2,	0x05B1, 0x0591, 0x0573, 0x0556,	/* 41..48 */
	0x053A, 0x051F, 0x0506, 0x04ED,	0x04D5, 0x04BE, 0x04A8, 0x0493,	/* 49..56 */
	0x047E, 0x046A, 0x0457, 0x0445,	0x0433, 0x0422, 0x0411, 0x0400,	/* 57..64 */
};

/**************************************************************
 * Bit manipulation primitives:
 */

/*
 * POC_CTZ64 — Portable Count Trailing Zeros (64-bit)
 *
 * Three-tier architecture detection:
 *
 *   Tier 1: Native hardware CTZ with well-defined zero semantics
 *     x86-64 + BMI1 (__BMI__): TZCNT — returns 64 for input 0
 *     ARM64:                   RBIT + CLZ
 *     RISC-V Zbb:              CTZ instruction
 *
 *   Tier 2: x86-64 without BMI1 (Bulldozer, pre-Haswell, etc.)
 *     BSF is fast (~3 cyc) but UNDEFINED for input 0.
 *     On AMD Bulldozer: BSF(0) leaves dest register unchanged (stale value).
 *     On Intel pre-Haswell: BSF(0) is architecturally undefined.
 *     Wrap with explicit zero check to guarantee returning 64.
 *
 *   Tier 3: De Bruijn fallback (BPF, unknown architectures)
 *     Software multiply + 64-entry table lookup, branchless O(1).
 */

/*
 * POC_CTZ64 is defined in sched.h for use by load balancer functions.
 * Here we only define POC_CTZ64_NAME for sysfs hardware info display.
 */
#if defined(__x86_64__) && defined(__BMI__)
#define POC_CTZ64_NAME "HW (TZCNT)"
#elif defined(__aarch64__)
#define POC_CTZ64_NAME "HW (RBIT+CLZ)"
#elif defined(__riscv) && defined(__riscv_zbb)
#define POC_CTZ64_NAME "HW (ctz)"
#elif defined(__x86_64__)
#define POC_CTZ64_NAME "HW (BSF)"
#else
#define POC_CTZ64_NAME "SW (De Bruijn)"
#endif

/*
 * POC_PTSELECT — Select position of the j-th set bit in a 64-bit word
 *
 * Based on the algorithm described in:
 *   P. Pandey, M. A. Bender, R. Johnson,
 *   "A Fast x86 Implementation of Select", arXiv:1706.00990, 2017.
 *
 * Returns the bit position (0-indexed) of the j-th set bit in v.
 * Undefined behavior if j >= popcount(v).
 *
 *   Tier 1 (x86-64 + BMI2, excluding AMD Zen 1/2 slow microcode PDEP):
 *     PDEP + TZCNT — 4 instructions total.
 *     PDEP deposits the j-th source bit at the j-th mask position.
 *
 *   Tier 2 (fallback): Iterative bit-clear — O(j) iterations
 *     Clears the lowest set bit j times, then CTZ on remainder.
 */

/*
 * Tier 2 (fallback): Iterative bit-clear — O(j) iterations.
 *   Clears the lowest set bit j times, then returns its position via CTZ.
 *
 * The x86 PDEP tier is not carried on this arm64 port.
 */
static __always_inline int poc_ptselect_sw(u64 v, int j)
{
	int k;

	for (k = 0; k < j; k++)
		v &= v - 1;	/* clear lowest set bit */
	return POC_CTZ64(v);
}
#define POC_PTSELECT(v, j) poc_ptselect_sw(v, j)
#define POC_PTSELECT_NAME "SW (loop)"

/**************************************************************
 * Idle mask accessors:
 */

/*
 * poc_idle_cpu_mask - Get idle CPU bitmask filtered by LLC and affinity
 * @affinity: task's allowed CPU mask (poc-relative, from poc_cpumask_to_u64)
 * @sd_share: per-LLC shared data
 *
 * Returns a snapshot of idle CPUs within this LLC, masked by
 * llc_members (valid CPUs) and @affinity (task placement).
 *
 * Lazy commit: one atomic64_read of the shared busy mask; the idle
 * CPU set is the complement of the busy mask.
 */
static __always_inline u64 poc_idle_cpu_mask(u64 affinity,
	struct sched_domain_shared *sd_share)
{
	/*
	 * Read members first: poc_sd_shared_init() publishes a new member
	 * set only after merging it into pending, and select_idle_cpu_poc()
	 * aggregates before this helper, so a member observed here has had
	 * its transition pulled into the busy mask (or is still pending and
	 * gets pulled by the next aggregation).
	 */
	u64 members = READ_ONCE(sd_share->poc_llc_members);
	/* lazy commit: idle = ~busy (busy mask re-derived at select time) */
	u64 cpus = ~(u64)atomic64_read(&sd_share->poc_busy_mask);

	return cpus & members & affinity;
}


#ifdef CONFIG_SCHED_SMT
/*
 * poc_idle_core_mask - Get idle core bitmask
 * @cpu_mask: snapshot of idle CPUs (already masked by llc_members & affinity)
 * @sd_share: per-LLC shared data
 *
 * Returns a bitmask with bits set at core representative positions
 * (lowest-numbered sibling) for cores where ALL SMT siblings are idle.
 *
 * Three-tier derivation:
 *
 *   Tier 1 (consecutive 2-way SMT): 3 register ops with compile-time
 *   constants — AND, SHR 1, AND 0x5555...  No memory loads.
 *
 *   Tier 2 (uniform stride-N 2-way SMT): 3 register ops with
 *   precomputed per-LLC shift and primary mask — AND, SHR N, AND.
 *   Two extra loads (poc_smt_shift, poc_primary_mask) from sd_share,
 *   but no write-path overhead.
 *
 *   Tier 3 (exotic: >2-way SMT or non-uniform topology): derives the
 *   idle-core mask at read time from the per-CPU SMT sibling masks
 *   (poc_smt_mask[]), testing each idle CPU for a fully idle core.
 */
static __always_inline u64 poc_idle_core_mask(u64 cpu_mask,
	struct sched_domain_shared *sd_share)
{
	/* Tier 1: consecutive — constants only, zero loads */
	if (sd_share->poc_smt_consecutive)
		return cpu_mask & (cpu_mask >> 1) & 0x5555555555555555ULL;

	/* Tier 2: uniform stride-N — precomputed shift + mask */
	if (sd_share->poc_smt_uniform)
		return cpu_mask & (cpu_mask >> sd_share->poc_smt_shift)
				& sd_share->poc_primary_mask;

	/* Tier 3: exotic - derive idle cores from the per-CPU SMT sibling masks */
	{
		u64 cores = 0;
		u64 t = cpu_mask;

		while (t) {
			int b = POC_CTZ64(t);

			if ((cpu_mask & sd_share->poc_smt_mask[b]) ==
					sd_share->poc_smt_mask[b])
				cores |= 1ULL << b;
			t &= t - 1;
		}
		return cores;
	}
}
#endif /* CONFIG_SCHED_SMT */

/*
 * poc_aggregate - Re-derive the shared busy mask at select time
 *
 * Every CPU whose pending bit is set has changed state since the last
 * aggregation; for each, pull the CPU-local busy bit (a pre-shifted u64,
 * plain load) into the busy mask.  CPUs with a clear pending bit are
 * unchanged since the last aggregation and are skipped.  The result is
 * applied per pulled bit with a cmpxchg retry, never as a plain store of
 * the whole derived mask: a waker may commit a bit (poc_commit_selection())
 * or another aggregator may own a different chunk between our read and our
 * write, and an atomic64_set() would erase it.
 *
 * Each pending chunk is taken and cleared with one atomic_xchg() before
 * its CPUs are read, so a transition from then on sets its bit again and
 * is pulled by the next aggregation instead of being cleared unseen.
 *
 * The pulls are streamed: a CPU's busy bit is prefetched as its pending
 * bit is found and read poc_pull_budget pulls later, so that no more than
 * poc_pull_budget remote cache lines are in flight at a time and every
 * pending CPU is pulled in one aggregation.
 *
 * Writer ordering: local store, then the atomic_or on the pending chunk
 * (full barrier); on the reader side the value-returning atomic_xchg()
 * is fully ordered, so the stores of the CPUs it takes are visible.
 */
/*
 * Pull budget: the prefetch distance of the aggregation pulls.
 *
 * Each pull is one remote cache-line read (cpu_rq->poc_busy_bit), brought
 * in by prefetch().  A pull is issued this many pulls ahead of its read,
 * so that the pulls keep every slot of the pulling core busy but no more;
 * nothing else is in flight on that CPU in the middle of a wakeup.  8, the
 * smallest count known for an out-of-order x86 core, fits arm64.
 */
unsigned int poc_pull_budget __read_mostly = 8;

static noinline void poc_aggregate_pull(struct sched_domain_shared *sd_share)
{
	int base = READ_ONCE(sd_share->poc_bit_base);
	unsigned int budget = poc_pull_budget;
	unsigned int head = 0, tail = 0;
	u8 ring[64];
	u64 busy = 0;
	u64 pulled = 0;
	u64 old, new;
	u64 seen, owned;
	u64 s;

	s = (u64)atomic64_xchg(&sd_share->poc_pending, 0);
	seen = (u64)atomic64_read(&sd_share->poc_busy_mask);
	if (s)
		busy = seen;
	while (s) {
		int b = __ffs64(s);
		int cpu = base + b;

		s &= s - 1;
		if (cpu >= nr_cpu_ids || !cpu_online(cpu))
			continue;
		prefetch(&cpu_rq(cpu)->poc_busy_bit);
		ring[head++] = b;
		pulled |= 1ULL << b;
		if (head - tail > budget) {
			b = ring[tail++];
			busy &= ~(1ULL << b);
			busy |= READ_ONCE(cpu_rq(base + b)->poc_busy_bit);
		}
	}
	if (!head)
		return;
	while (tail < head) {
		int b = ring[tail++];

		busy &= ~(1ULL << b);
		busy |= READ_ONCE(cpu_rq(base + b)->poc_busy_bit);
	}
	busy &= READ_ONCE(sd_share->poc_llc_members);
	/*
	 * Re-apply only the bits this aggregation pulled on top of the
	 * current mask, and only while their shared state is still the
	 * one we based our local read on: a bit that a commit changed
	 * after @seen is left alone, because our busy snapshot predates
	 * that commit and re-applying it would erase the commit.  The
	 * cmpxchg fails and retries whenever a commit or another
	 * aggregator changed the mask in between, so their bits survive
	 * instead of being overwritten by our older snapshot.
	 */
	for (;;) {
		old = (u64)atomic64_read(&sd_share->poc_busy_mask);
		owned = pulled & ~(old ^ seen);
		new = (old & ~owned) | (busy & owned);
		if (atomic64_cmpxchg(&sd_share->poc_busy_mask, old, new) == old)
			break;
	}
}

/* nothing pending is the common case: check without a stack frame */
void poc_aggregate(struct sched_domain_shared *sd_share)
{
	if (atomic64_read(&sd_share->poc_pending))
		poc_aggregate_pull(sd_share);
}
/*
 * __set_cpu_idle_state_poc - Publish an idle-state transition (lazy commit)
 * @cpu: CPU number
 * @state: 0=busy, 1=idle
 *
 * The CPU-local busy bit (rq->poc_busy_bit) is updated first, then the
 * transition is published through the per-LLC pending mask; the shared
 * busy mask is re-derived at select time by poc_aggregate().  If a waker
 * already committed this CPU as busy at select time, the state is
 * published and the pending RMW is skipped.
 *
 * Caller (inline wrapper in sched.h) ensures poc_selector_active is on.
 */
void __set_cpu_idle_state_poc(int cpu, int state)
{
	struct rq *rq = cpu_rq(cpu);
	/* Lazy commit path: local busy bit + pending publish (commit-skip) */
	u64 bm = 0;
	int bit = 0;
	struct sched_domain_shared *sd_share;

	rcu_read_lock();
	sd_share = rcu_dereference(per_cpu(sd_llc_shared, cpu));
	if (sd_share && sd_share->poc_fast_eligible)
		bit = cpu - READ_ONCE(sd_share->poc_bit_base);
	if (bit >= 0 && bit < 64)
		bm = 1ULL << bit;
	WRITE_ONCE(rq->poc_busy_bit, state > 0 ? 0 : bm);
	if (!sd_share || !sd_share->poc_fast_eligible) {
		rcu_read_unlock();
		return;
	}
	/*
	 * Skip the pending RMW only when the shared busy mask already
	 * shows the new state (e.g. a waker committed this CPU as busy
	 * at select time).  Idle transitions must be published too, or
	 * a bit set by poc_commit_selection()/poc_aggregate() is never
	 * cleared and the CPU stays busy in the shared mask forever.
	 */
	if (!!((u64)atomic64_read(&sd_share->poc_busy_mask) & bm) == !state) {
		rcu_read_unlock();
		return;
	}
	/*
	 * Out-of-range CPU (bit >= 64): bm is 0, so there is no pending bit
	 * to publish and the local busy bit above is the only record.
	 */
	if (!bm) {
		rcu_read_unlock();
		return;
	}
	/*
	 * poc_aggregate_pull() reads rq->poc_busy_bit after its fully
	 * ordered xchg took this bit, but atomic64_or() alone is not ordered
	 * after the store above: on a weakly ordered CPU the bit could be
	 * seen first and the stale state be pulled into the busy mask.
	 * Costs nothing on x86.
	 */
	smp_wmb();
	atomic64_or(bm, &sd_share->poc_pending);
	rcu_read_unlock();
}
/**************************************************************
 * Idle CPU selection helpers:
 */

/* Test whether a single CPU is idle in a POC bitmap snapshot.
 * Assumes cpu_mask is in scope — works in any function with that variable.
 */
#define POC_IDLE_CPU(bit)	(cpu_mask & (1ULL << (bit)))
/* Scope-free validity checks — usable in any function. */
#define POC_CPU_VALID(cpu)	((cpu) >= 0)
#define POC_CPU_IN_LLC(bit)	((unsigned int)(bit) < 64)
/* select_idle_cpu_poc()/poc_select_idle_sibling() sentinels */
#define POC_NO_CPU		(-1)	/* no idle CPU found; let CFS search */
#define POC_SKIP_SEARCH		(-2)	/* skip CFS's search as well */

/*
 * poc_select_rr_improved - Improved round-robin idle CPU selection
 * @base: poc_bit_base (bit origin of this LLC's masks)
 * @mask: idle bitmask (snapshot, caller guarantees non-zero)
 * @counter: per-CPU round-robin counter value
 *
 * Improved RR with two techniques:
 *   1. Case-split by total:
 *      total=1: direct ctz
 *      total=2: interleave by counter LSB (guarantees non-repeat),
 *               single CTZ via cmov-selected source mask
 *      total>=3: golden-ratio scramble + Lemire fastrange
 *   2. Golden-ratio scrambling (counter * 0x9E3779B9) mapped via
 *      Lemire fastrange for pseudo-random uniform distribution.
 *
 * poc_commit_selection() already prevents burst wake-ups from
 * re-selecting the same CPU by marking it busy at selection time,
 * so no previous-pick exclusion state is needed here.
 *
 * Returns: selected CPU number.
 */
static __always_inline int poc_select_rr_improved(
	int base, u64 mask, unsigned int counter)
{
	int total = hweight64(mask);

	if (total <= 2) {
		/*
		 * Pick the lower or upper set bit via counter LSB if total == 2.
		 * Select the mask first (cmov), then one CTZ — halves the
		 * cost on archs where CTZ64 is a SW fallback (De Bruijn).
		 */
		if ((total == 2) && (counter & 1))
			mask &= mask - 1;

		return base + POC_CTZ64(mask);
	}

	/* total >= 3: golden-ratio scramble + Lemire fastrange */
	{
		u32 scrambled = POC_SCRAMBLE(counter);
		int pick = POC_FASTRANGE(scrambled, total);

		return base + POC_PTSELECT(mask, pick);
	}
}

/*
 * poc_select_rr - Round-robin idle CPU selection from a single-word mask
 * @base: poc_bit_base (bit origin of this LLC's masks)
 * @mask: idle bitmask (snapshot)
 * @counter: per-CPU round-robin counter value
 *
 * Division-free perfect round-robin via FASTRANGE16 + PTSELECT.
 * Consecutive calls on the same CPU never repeat an idle CPU
 * until all candidates have been visited.
 * Caller must ensure at least one bit is set in mask.
 * Returns: selected CPU number.
 */
static __always_inline int poc_select_rr(int base, u64 mask, unsigned int counter)
{
	if (static_branch_likely(&sched_poc_rr_improved))
		return poc_select_rr_improved(base, mask, counter);

	/* Current strategy: poc_rr_step[] table (perfect RR), unchanged */
	{
		int total = hweight64(mask);
		u16 phase = (u16)(counter * (u32)poc_rr_step[total - 1]);
		int pick  = POC_FIXED_MOD16(phase, total);

		return POC_PTSELECT(mask, pick) + base;
	}
}

#ifdef CONFIG_SCHED_SMT
/* 4.4 has no SMT-active helper: derive it from the SMT topology. */
static __always_inline bool poc_smt_active(void)
{
	return cpumask_weight(cpu_smt_mask(smp_processor_id())) > 1;
}

/*
 * poc_smt_sibling_mask - Get SMT sibling bitmask for a given CPU
 * @bit: POC-relative bit position
 * @sd_share: per-LLC shared data
 *
 * Three-tier computation matching poc_idle_core_mask():
 *
 *   Tier 1 (consecutive): 3ULL << (bit & ~1) — shift only, zero loads.
 *
 *   Tier 2 (uniform stride-N): determine sibling via poc_smt_shift
 *   and poc_primary_mask.  Avoids poc_smt_mask[] array lookup.
 *
 *   Tier 3 (exotic): loads from pre-computed poc_smt_mask[] table.
 */
static __always_inline u64 poc_smt_sibling_mask(int bit,
	struct sched_domain_shared *sd_share)
{
	if (sd_share->poc_smt_consecutive)
		return 3ULL << (bit & ~1);

	if (sd_share->poc_smt_uniform) {
		u8 shift = sd_share->poc_smt_shift;
		int sib = (sd_share->poc_primary_mask & (1ULL << bit))
				? bit + shift : bit - shift;
		if (unlikely(sib < 0 || sib >= 64))
			return 1ULL << bit;
		return (1ULL << bit) | (1ULL << sib);
	}

	return sd_share->poc_smt_mask[bit];
}

/*
 * poc_find_idle_smt_sibling - Find an idle CPU among target and its SMT siblings
 * @base: poc_bit_base (bit origin of this LLC's masks)
 * @tgt_bit: target CPU's POC-relative bit position
 * @cpu_mask: snapshot of idle CPU bitmask
 * @smt_mask: pre-computed SMT sibling mask for target (includes self)
 *
 * Searches target itself and its SMT siblings for an idle CPU.
 * Target is checked first for cache locality.
 * Returns: idle CPU number if found, -1 otherwise
 */
static __always_inline int poc_find_idle_smt_sibling(
	int base, int tgt_bit, u64 cpu_mask, u64 smt_mask)
{
	u64 idle_sibs;

	/* Check target first for cache locality */
	if (POC_IDLE_CPU(tgt_bit))
		return base + tgt_bit;

	idle_sibs = cpu_mask & smt_mask;

	if (idle_sibs)
		return base + POC_CTZ64(idle_sibs);

	return POC_NO_CPU;
}
/*
 * poc_try_idle_smt - Find an idle CPU among a CPU and its SMT siblings
 * @base: poc_bit_base (bit origin of this LLC's masks)
 * @cpu: the CPU to check (and its SMT siblings)
 * @cpu_mask: snapshot of idle CPU bitmask
 * @sd_share: per-LLC shared data
 *
 * Checks if the given CPU or any of its SMT siblings is idle.
 * Caller is responsible for poc_count() and poc_commit_selection().
 * Returns: idle CPU number if found, -1 otherwise
 */
static __always_inline int poc_try_idle_smt(int base, int cpu,
	u64 cpu_mask, struct sched_domain_shared *sd_share)
{
	int bit = cpu - base;

	if (READ_ONCE(sd_share->poc_llc_members) & (1ULL << bit)) {
		int smt_cpu = poc_find_idle_smt_sibling(base, bit,
			cpu_mask, poc_smt_sibling_mask(bit, sd_share));
		if (POC_CPU_VALID(smt_cpu))
			return smt_cpu;
	}
	return POC_NO_CPU;
}

#endif /* CONFIG_SCHED_SMT */

/*
 * poc_commit_selection - Atomically clear selected CPU from idle bitmap
 * @cpu: the CPU number selected by POC
 * @sd_share: per-LLC shared data
 *
 * Marks the selected CPU as taken in the shared state at selection
 * time to close the race window where multiple waker CPUs read the
 * same stale bitmap and select the same idle CPU.  The do_idle()
 * exit path performs an idempotent clear as a safety net for
 * non-POC wakeups; poc_idle_committed gates that path so the atomic
 * fires at most once per selection.
 */
static __always_inline void poc_commit_selection(int cpu,
	struct sched_domain_shared *sd_share)
{
	if (cpu_rq(cpu)->nr_running <= 2) {
		int bit = cpu - READ_ONCE(sd_share->poc_bit_base);

		/* lazy commit: mark the selected CPU busy in the busy mask */
		atomic64_or(1ULL << bit, &sd_share->poc_busy_mask);
		/*
		 * The commit is newer than any pending idle transition of
		 * this CPU: consume it, or the next poc_aggregate() pulls the
		 * still-idle local bit and undoes the commit before the wakee
		 * gets to run, letting the rest of the burst stack on it.
		 */
		if (atomic64_read(&sd_share->poc_pending) & (1ULL << bit))
			atomic64_andnot(1ULL << bit, &sd_share->poc_pending);
		smp_mb__after_atomic();
		WRITE_ONCE(cpu_rq(cpu)->poc_idle_committed, 1);
	}
}

/*
 * poc_commit_cpu - Commit a CPU picked outside select_idle_cpu_poc()
 * @cpu: CPU that select_idle_sibling() is about to return
 *
 * The early-select returns in select_idle_sibling() place a wakee on an
 * idle core found by is_idle_core() without going through POC.  Until
 * that CPU leaves its idle loop it still reads as idle here, so the
 * next wakee of the same burst can be sent to the same CPU and queue
 * behind the first one.  Commit it the same way a POC pick is committed.
 */
void poc_commit_cpu(int cpu)
{
	struct sched_domain_shared *sd_share;

	sd_share = rcu_dereference(per_cpu(sd_llc_shared, cpu));
	if (sd_share && sd_share->poc_fast_eligible)
		poc_commit_selection(cpu, sd_share);
}

/*
 * POC_IDLE_CORE  - Test whether a CPU's core is fully idle.
 * POC_IDLE_SMT   - Find an idle CPU among @cpu and its SMT siblings.
 *
 * POC_RETURN     - Record hit counter, clear bitmap, return selected CPU.
 * POC_RETURN_IF  - Same, but only if @cpu >= 0 (used after POC_IDLE_SMT).
 *
 * These assume core_mask, base, sd_share are in scope
 * (only used inside select_idle_cpu_poc).
 */
#define POC_IDLE_CORE(bit)	(core_mask & poc_smt_sibling_mask((bit), sd_share))
#define POC_IDLE_SMT(cpu)	poc_try_idle_smt(base, (cpu), cpu_mask, sd_share)

#define POC_RETURN(cpu, level) do { \
	poc_count(level); \
	poc_commit_selection(cpu, sd_share); \
	return cpu; \
} while (0)

#define POC_RETURN_IF(cpu, level) do { \
	if ((cpu) >= 0) \
		POC_RETURN(cpu, level); \
} while (0)

/**************************************************************
 * Fast path dispatcher:
 */

/*
 * select_idle_cpu_poc - Fast idle CPU selector (atomic64 bitmap path)
 * @target: CPU chosen by wake_affine (Level 1 preferred CPU;
 *          search origin for L2/L3/L5/L6)
 * @prev: task's previous CPU (Level 4 cache locality preference)
 * @recent: task's recent_used_cpu (-1 if none; pre-filtered by caller)
 * @sd_share: per-LLC shared data (caller provides; never NULL)
 * @p: task being woken (call-site ABI; not read by this function)
 * @allowed: task's cpumask (tsk_cpus_allowed(p)) for affinity filtering
 * @waker_yield: sync wakeup whose waker may hand off its CPU (enables
 *          Level 0w; the SIS path passes true, the HMP path false)
 *
 * Two operating modes (sysctl kernel.sched_poc_smt_fallback):
 *
 *   smt_fallback=0 (default): POC handles all idle CPU
 *   selection itself, including SMT siblings.  Prioritizes
 *   prev's SMT sibling for cache locality.
 *
 *   smt_fallback=1: Bails out to CFS when has_idle_cores is
 *   false.  CFS handles SMT sibling selection via
 *   select_idle_smt(prev) and select_idle_cpu().
 *
 * Selection levels (Level 1r, recent's idle core, and Level 1t, target's
 * idle core, are taken in select_idle_sibling() before POC is entered):
 *
 *   Level 0w:  Waker-yield: the sync waker's own CPU, if wake_affine()
 *              chose it and the waker's learned honesty allows
 *              (checked first, before Level 0s)
 *   Level 0s:  Saturation check -- no idle CPUs → return -1
 *              (smt_fallback: also when has_idle_cores == false)
 *   Level 1s:  Target CPU idle in bitmap → return target (L1/TLB affinity;
 *              target_sticky=1, SMT only)
 *   Level 1p:  Prev's core is fully idle → return prev (prev != target)
 *   --- core_mask != 0: search idle-core bitmap ---
 *   Level 2:   Idle core in L2 cluster (CTZ)
 *   Level 3:   Idle core across LLC (RR PTSELECT)
 *   --- core_mask == 0: search idle-CPU bitmap ---
 *   Level 4p:  Prev's SMT sibling (cache locality)
 *   Level 4t:  Target's SMT sibling
 *   Level 4r:  Recent's SMT sibling (warm cache, always)
 *   Level 5:   Idle CPU in L2 cluster (CTZ)
 *   Level 6:   Idle CPU across LLC (RR PTSELECT)
 *
 * Non-SMT: Level 1t → 1p → Level 2 → Level 3 (core = CPU).
 *
 * Returns: idle CPU number if found, -1 if not found (CFS may retry).
 *          POC_SKIP_SEARCH (-2) stays in the API for the 6.12 call site
 *          but is never returned on this port.
 */

static __always_inline int select_idle_cpu_poc(int target, int prev,
				int recent,
				struct sched_domain_shared *sd_share,
				struct task_struct *p,
	const struct cpumask *allowed, bool waker_yield)
{
	int base = READ_ONCE(sd_share->poc_bit_base);
	int rct_bit, tgt_bit, prv_bit;
	int level_offset = 0;
	u64 affinity;
	u64 cpu_mask;
#ifdef CONFIG_SCHED_SMT
	u64 core_mask __maybe_unused;
#endif

	/*
	 * Waker-yield handoff (sysctl kernel.sched_poc_waker_yield).
	 *
	 * The probe runs on the waker's CPU (non-preemptible ttwu context),
	 * so smp_processor_id() is the waker.  On a sync wakeup that
	 * wake_affine() pulled to the waker's CPU, with the waker the only
	 * runnable task there, that CPU will be free within microseconds if
	 * the waker blocks right after the wake, as WF_SYNC promises.  Place
	 * the wakee there: zero follow-on migration, and the wakee inherits
	 * the waker's hot L1/L2/TLB.
	 *
	 * Many sync wakers break that promise and keep running, which would
	 * leave the wakee queued behind them while idle cores exist.  The
	 * handoff is therefore taken only for a waker whose recent sync wakes
	 * kept it (poc_sync_decide() in fair.c).
	 */
	{
		int waker_cpu = smp_processor_id();
		int wbit = waker_cpu - base;
		u64 aff = poc_cpumask_to_u64(allowed, sd_share);

		if (waker_yield && target == waker_cpu &&
			wbit >= 0 && wbit < 64 &&
			(aff & (1ULL << wbit)) &&
			__this_cpu_read(poc_sync_verdict) != POC_SYNC_NO)
			POC_RETURN(waker_cpu, POC_LV0W);
	}

	/* lazy commit: refresh the shared busy mask from pending transitions */
	poc_aggregate(sd_share);
	rct_bit = recent - base;
	tgt_bit = target - base;
	prv_bit = prev   - base;

#ifdef CONFIG_SCHED_SMT
	/* SMT fallback: bail to CFS for SMT sibling selection */
	if (poc_smt_active() &&
			static_branch_unlikely(&sched_poc_smt_fallback) &&
			!READ_ONCE(sd_share->has_idle_cores))
		return POC_NO_CPU;
#endif

	prefetch(&sd_share->poc_busy_mask);
#ifdef CONFIG_SCHED_SMT
	if (poc_smt_active()) {
		if (!sd_share->poc_smt_uniform) {
			if (POC_CPU_VALID(recent))
				prefetch(&sd_share->poc_smt_mask[rct_bit]);
			prefetch(&sd_share->poc_smt_mask[tgt_bit]);
			prefetch(&sd_share->poc_smt_mask[prv_bit]);
		}
	}
#endif

	affinity = poc_cpumask_to_u64(allowed, sd_share);
	cpu_mask = poc_idle_cpu_mask(affinity, sd_share);

	/* Level 0s: Saturation — no idle CPU */
	if (!cpu_mask)
		return POC_NO_CPU;

#ifdef CONFIG_SCHED_SMT
	if (poc_smt_active()) {
		core_mask = poc_idle_core_mask(cpu_mask, sd_share);

		/* Level 1s: target CPU sticky — L1/TLB affinity shortcut */
		if (static_branch_unlikely(&sched_poc_target_sticky) && POC_IDLE_CPU(tgt_bit))
			POC_RETURN(target, POC_LV1S);

		if (core_mask) {
			/*
			 * Idle core path.  An idle recent or target core was
			 * already taken in select_idle_sibling() (Level 1r/1t).
			 */

			/* Level 1p: prev's core is idle (task's L1/L2 warm) */
			if (prev != target && POC_CPU_IN_LLC(prv_bit) && POC_IDLE_CORE(prv_bit))
				POC_RETURN(prev, POC_LV1P);

			cpu_mask = core_mask;
		} else {
			int cpu;

			/*
			 * No-idle-core path: P → T → R order.
			 * Prioritize task's own cache (prev, recent) over
			 * waker locality (target and its sibling).  A sync
			 * waker's own CPU is handled by waker-yield above,
			 * gated on its learned honesty: a raw WF_SYNC is no
			 * reason to prefer target here.
			 */

			/* Level 4p: prev's SMT sibling (cache locality) */
			if (prev != target && POC_CPU_IN_LLC(prv_bit)) {
				cpu = POC_IDLE_SMT(prev);
				POC_RETURN_IF(cpu, POC_LV4P);
			}

			/* Level 4t: target's SMT sibling */
			cpu = POC_IDLE_SMT(target);
			POC_RETURN_IF(cpu, POC_LV4T);

			/* Level 4r: recent's SMT sibling (warm cache) */
			if (POC_CPU_IN_LLC(rct_bit)) {
				cpu = POC_IDLE_SMT(recent);
				POC_RETURN_IF(cpu, POC_LV4R);
			}

			level_offset = POC_SMT_LEVEL_OFFSET;
		}
	} else
#endif
	{
		/* Level 1t: target CPU is idle → return (non-SMT) */
		if (POC_IDLE_CPU(tgt_bit))
			POC_RETURN(target, POC_LV1T);
		/* Level 1p: prev CPU is idle (non-SMT) */
		if (prev != target && POC_CPU_IN_LLC(prv_bit) && POC_IDLE_CPU(prv_bit))
			POC_RETURN(prev, POC_LV1P);
	}

	if (sd_share->poc_packed) {
		/*
		 * Level 2+3 / 5+6: packed priority search (≤32 CPUs/LLC)
		 *
		 * 4.4 has no CONFIG_SCHED_CLUSTER, so the cluster half is
		 * always empty: all LLC candidates sit in the upper 32 bits
		 * and a single TZCNT resolves the highest-priority idle CPU.
		 *
		 * rr_improved=ON: rotation amount via golden-ratio scramble.
		 * rr_improved=OFF: rotation amount is (counter & 31).
		 */
		unsigned int counter = __this_cpu_inc_return(poc_rr_counter);
		int rot;
		u32 all;
		u64 packed;
		int raw, bit;

		if (static_branch_likely(&sched_poc_rr_improved))
			rot = (int)(POC_SCRAMBLE(counter) >> 27);
		else
			rot = counter & 31;

		all = ror32((u32)cpu_mask, rot);
		packed = (u64)all << 32;

		raw = POC_CTZ64(packed);
		bit = ((raw & 31) + rot) & 31;

		POC_RETURN(base + bit, POC_LV2 + (raw >> 5) + level_offset);
	} else {
		/* Level 3/6: idle core/cpu across LLC via RR */
		{
			unsigned int counter = __this_cpu_inc_return(poc_rr_counter);
			int rr_cpu = poc_select_rr(base, cpu_mask, counter);

			POC_RETURN(rr_cpu, POC_LV3 + level_offset);
		}
	}
}

/**************************************************************
 * Topology setup:
 *
 * 4.4 has no struct sched_domain_shared attached to sched domains, so
 * poc_selector.h emulates it: poc_llcs[] holds one slot per LLC.  A
 * slot's bit origin (poc_bit_base) is fixed, at allocation, so the
 * per-CPU busy bits and the shared masks never have to be re-seeded when
 * the LLC's first online CPU changes (hotplug, core_ctl, cpuset); that
 * mutable CPU is tracked separately as poc_cpu_base, for identity only.
 */
static bool poc_llc_live[POC_NR_LLC];

struct sched_domain_shared *poc_sd_shared_get(int sd_id)
{
	int i;

	/* exact identity first: repeated calls within one rebuild */
	for (i = 0; i < poc_llc_nr; i++)
		if (READ_ONCE(poc_llcs[i].poc_cpu_base) == sd_id)
			return &poc_llcs[i];

	/*
	 * @sd_id is the first online CPU of the span, so hotplug can move
	 * it.  Reuse the slot of the LLC it belongs to instead of
	 * allocating a new one: a slot matches when @sd_id is one of its
	 * member CPUs...
	 */
	for (i = 0; i < poc_llc_nr; i++) {
		int base = READ_ONCE(poc_llcs[i].poc_bit_base);
		u64 members = READ_ONCE(poc_llcs[i].poc_llc_members);
		int bit = sd_id - base;

		if (bit >= 0 && bit < 64 && (members & (1ULL << bit)))
			goto reuse;
	}
	/* ...or inside exactly one slot's member window (offline at build time). */
	{
		int match = -1, nr_match = 0;

		for (i = 0; i < poc_llc_nr; i++) {
			int base = READ_ONCE(poc_llcs[i].poc_bit_base);
			u64 members = READ_ONCE(poc_llcs[i].poc_llc_members);

			if (members && sd_id >= base &&
			    sd_id <= base + fls64(members) - 1) {
				match = i;
				nr_match++;
			}
		}
		/*
		 * A window shared by several slots cannot identify one
		 * LLC; only a unique match is reused.
		 */
		if (nr_match == 1) {
			i = match;
			goto reuse;
		}
	}

	if (poc_llc_nr >= POC_NR_LLC) {
		pr_warn_once("POC: more than %d LLCs, ignoring one\n",
			     POC_NR_LLC);
		return NULL;
	}
	WRITE_ONCE(poc_llcs[poc_llc_nr].poc_cpu_base, sd_id);
	WRITE_ONCE(poc_llcs[poc_llc_nr].poc_bit_base, sd_id);
	poc_llcs[poc_llc_nr].poc_affinity_shift = (u8)(sd_id & 63);
	return &poc_llcs[poc_llc_nr++];

reuse:
	WRITE_ONCE(poc_llcs[i].poc_cpu_base, sd_id);
	return &poc_llcs[i];
}

/*
 * poc_sd_shared_init - Initialize POC fields in the emulated shared state
 * @sd: the LLC-sharing sched_domain
 * @sd_id: first CPU of @sd's span (tracked as poc_cpu_base)
 *
 * Called from update_top_cache_domain() once per LLC, with the CPU-hotplug
 * lock held.  Computes per-LLC bit-base and pre-builds member/SMT masks
 * for O(1) lookup at wakeup time.
 *
 * The first call on a slot seeds the live state (per-CPU busy bits, busy
 * mask, pending) from an idle_cpu() snapshot.  Later calls rewrite only
 * the static fields (members, SMT masks, eligibility) and merge the member
 * bits into pending: re-seeding live state here would race with concurrent
 * idle transitions and erase the bits they publish.
 */
void poc_sd_shared_init(struct sched_domain *sd, int sd_id)
{
	struct sched_domain_shared *sd_share = poc_sd_shared_get(sd_id);
	struct cpumask *sd_span = sched_domain_span(sd);
	int idx, base, range;
	bool first;

	if (!sd_share)
		return;
	idx = (int)(sd_share - &poc_llcs[0]);
	base = READ_ONCE(sd_share->poc_bit_base);
	first = !poc_llc_live[idx];
	range = find_last_bit(cpumask_bits(sd_span), nr_cpumask_bits) -
		base + 1;

	sd_share->poc_affinity_shift = (u8)(base & 63);

	if (range <= 64)
		WRITE_ONCE(sd_share->poc_fast_eligible, true);
	else
		WRITE_ONCE(sd_share->poc_fast_eligible, false);

	sd_share->poc_packed = (range <= 32);

	/* Build LLC member bitmask for reader-side aggregation */
	{
		u64 members = 0;
		int cpu_iter;

		for_each_cpu(cpu_iter, sd_span) {
			int bit = cpu_iter - base;

			if ((unsigned int)bit < 64)
				members |= 1ULL << bit;
		}
		if (first) {
			u64 busy = 0;
			u64 t = members;

			/*
			 * Exact initial state from the idle_cpu() snapshot.
			 * The lazy commit mode only converges from an exact
			 * start: an all-busy start plus the commit-skip check
			 * would publish nothing and pin the busy mask
			 * all-busy.
			 */
			while (t) {
				int b = POC_CTZ64(t);

				WRITE_ONCE(cpu_rq(base + b)->poc_busy_bit,
					   idle_cpu(base + b) ? 0ULL :
							       (1ULL << b));
				busy |= READ_ONCE(cpu_rq(base + b)->poc_busy_bit);
				t &= t - 1;
			}
			atomic64_set(&sd_share->poc_busy_mask, busy);
			/*
			 * Re-pull every member once: a transition racing
			 * this seed sets its own pending bit, and the pull
			 * reads the authoritative per-CPU bits anyway.
			 */
			atomic64_or(members, &sd_share->poc_pending);
			poc_llc_live[idx] = true;
		} else {
			/*
			 * Merge, never replace: a member's transition may
			 * be in flight, so oring its bit into pending makes
			 * the next aggregation pull its current local state,
			 * and bits already pending stay pending.  This runs
			 * before poc_llc_members is published, so a reader
			 * that sees a new member and aggregates afterwards
			 * pulls that member instead of treating it as idle.
			 */
			atomic64_or(members, &sd_share->poc_pending);
		}
		WRITE_ONCE(sd_share->poc_llc_members, members);
	}

#ifdef CONFIG_SCHED_SMT
	/*
	 * Pre-compute SMT sibling masks for Level 4.
	 * Each entry contains a bitmask of SMT siblings (including self)
	 * for O(1) lookup via CTZ during wakeup.
	 */
	memset(sd_share->poc_smt_mask, 0,
	       sizeof(sd_share->poc_smt_mask));
	if (sd_share->poc_fast_eligible) {
		int cpu_iter;

		for_each_cpu(cpu_iter, sd_span) {
			int bit = cpu_iter - base;
			int sibling;
			u64 mask = 0;

			for_each_cpu(sibling, cpu_smt_mask(cpu_iter)) {
				int sib_bit;

				sib_bit = sibling - base;
				if (sib_bit >= 0 && sib_bit < 64)
					mask |= 1ULL << sib_bit;
			}
			if (bit >= 0 && bit < 64)
				sd_share->poc_smt_mask[bit] = mask;
		}
	}

	/*
	 * Detect SMT topology and classify for poc_idle_core_mask():
	 *
	 *   Tier 1 (consecutive): uniform 2-way SMT, siblings at
	 *     consecutive bit positions (e.g., 0,1 / 2,3).
	 *     Uses compile-time constants: shift=1, mask=0x5555...
	 *
	 *   Tier 2 (uniform stride-N): uniform 2-way SMT with
	 *     constant stride between siblings (e.g., Intel Xeon
	 *     stride-8: CPU 0,8 / 1,9 / ...).  Uses precomputed
	 *     poc_smt_shift and poc_primary_mask for read-time
	 *     derivation without write-path overhead.
	 *
	 *   Tier 3 (exotic): >2-way SMT, non-uniform topology,
	 *     or mixed SMT ways.  Falls back to read-time
	 *     derivation from the per-CPU SMT sibling masks.
	 *
	 * On pure non-SMT systems, the key values are irrelevant
	 * because poc_smt_active() gates all SMT paths.
	 */
	sd_share->poc_smt_shift = 1;
	sd_share->poc_primary_mask = 0;
	sd_share->poc_smt_consecutive = false;
	sd_share->poc_smt_uniform = false;

	if (sd_share->poc_fast_eligible) {
		int cpu_iter;
		bool all_2way = true;
		bool all_consecutive = true;
		int uniform_stride = -1;
		u64 primary_mask = 0;

		for_each_cpu(cpu_iter, sd_span) {
			int bit = cpu_iter - base;
			u64 mask;
			int ways, lo, hi, stride;

			if (bit < 0 || bit >= 64)
				continue;
			mask = sd_share->poc_smt_mask[bit];
			ways = hweight64(mask);

			if (ways != 2) {
				all_2way = false;
				all_consecutive = false;
				break;
			}

			lo = __ffs(mask);
			hi = __fls(mask);
			stride = hi - lo;

			/* Track primary (lowest-numbered sibling) */
			primary_mask |= 1ULL << lo;

			/* Check consecutive: 0b11 at even position */
			if ((lo & 1) || mask != (3ULL << lo))
				all_consecutive = false;

			/* Check uniform stride */
			if (uniform_stride < 0)
				uniform_stride = stride;
			else if (stride != uniform_stride)
				all_2way = false;
		}

		sd_share->poc_smt_consecutive = all_consecutive;
		sd_share->poc_smt_uniform = all_2way && uniform_stride > 0;
		if (sd_share->poc_smt_uniform) {
			sd_share->poc_smt_shift = (u8)uniform_stride;
			sd_share->poc_primary_mask = primary_mask;
		}
	}
#endif /* CONFIG_SCHED_SMT */

	memset(sd_share->poc_cluster_mask, 0,
	       sizeof(sd_share->poc_cluster_mask));

	sd_share->poc_cluster_valid = false;

}

/**************************************************************
 * Sysctl interface and initialization:
 */

#ifdef CONFIG_SYSCTL
/*
 * poc_resync_idle_state - Resync POC idle bitmaps after re-enable
 *
 * When POC is re-enabled after a period of being disabled,
 * the idle bitmaps may be stale.  Refresh the per-CPU busy bits
 * from the current idle state, then merge every LLC member into the
 * pending mask: the next aggregation pulls the (possibly newer) local
 * bits, and a transition racing this merge keeps its own pending bit
 * instead of being overwritten.
 *
 * Must be called AFTER static_branch_enable() so that concurrent
 * idle transitions are also updating the flags.
 * Caller must hold get_online_cpus().
 */
static void poc_rebuild_all_llcs_busy(void)
{
	int cpu;

	for_each_online_cpu(cpu) {
		struct sched_domain_shared *sd_share;

		rcu_read_lock();
		sd_share = rcu_dereference(per_cpu(sd_llc_shared, cpu));
		if (sd_share)
			atomic64_or(READ_ONCE(sd_share->poc_llc_members),
				    &sd_share->poc_pending);
		rcu_read_unlock();
	}
}

static void poc_resync_idle_state(void)
{
	int cpu;

	for_each_online_cpu(cpu) {
		struct rq *rq = cpu_rq(cpu);
		struct sched_domain_shared *sd_share;

		WRITE_ONCE(rq->poc_idle_committed, 0);

		rcu_read_lock();
		sd_share = rcu_dereference(per_cpu(sd_llc_shared, cpu));
		if (sd_share) {
			int bit = cpu - READ_ONCE(sd_share->poc_bit_base);

			if (bit >= 0 && bit < 64)
				WRITE_ONCE(rq->poc_busy_bit,
						idle_cpu(cpu) ? 0ULL : (1ULL << bit));
		}
		rcu_read_unlock();
	}
	poc_rebuild_all_llcs_busy();
}
/*
 * poc_reevaluate_active - Recompute poc_selector_active from inputs
 *
 * poc_selector_active = sched_poc_selector
 *
 * On transition to active: enable static key, then resync idle bitmaps.
 * On transition to inactive: disable static key.
 * Caller must hold get_online_cpus().
 */
static void poc_reevaluate_active(void)
{
	bool want = sched_poc_selector;
	bool now  = static_branch_likely(&poc_selector_active);

	if (want == now)
		return;

	if (want) {
		static_branch_enable(&poc_selector_active);
		poc_resync_idle_state();
	} else {
		static_branch_disable(&poc_selector_active);
	}
}
#endif /* CONFIG_SYSCTL */


#ifdef CONFIG_SYSCTL
static int poc_sysctl_zero;
static int poc_sysctl_one = 1;
static int sched_poc_sysctl_handler(struct ctl_table *table, int write,
				    void __user *buffer, size_t *lenp, loff_t *ppos)
{
	int val = sched_poc_selector ? 1 : 0;
	struct ctl_table tmp = {
		.data    = &val,
		.maxlen  = sizeof(val),
		.extra1  = &poc_sysctl_zero,
		.extra2  = &poc_sysctl_one,
	};
	int ret = proc_dointvec_minmax(&tmp, write, buffer, lenp, ppos);

	if (!ret && write) {
		get_online_cpus();
		sched_poc_selector = !!val;
		poc_reevaluate_active();
		put_online_cpus();
	}
	return ret;
}

static int sched_poc_smt_fallback_sysctl_handler(struct ctl_table *table,
					       int write, void __user *buffer,
					       size_t *lenp, loff_t *ppos)
{
	int val = static_branch_unlikely(&sched_poc_smt_fallback) ? 1 : 0;
	struct ctl_table tmp = {
		.data    = &val,
		.maxlen  = sizeof(val),
		.extra1  = &poc_sysctl_zero,
		.extra2  = &poc_sysctl_one,
	};
	int ret = proc_dointvec_minmax(&tmp, write, buffer, lenp, ppos);

	if (!ret && write) {
		if (val) {
			if (!static_key_enabled(&sched_poc_smt_fallback))
				static_branch_enable(&sched_poc_smt_fallback);
		} else if (static_key_enabled(&sched_poc_smt_fallback)) {
			static_branch_disable(&sched_poc_smt_fallback);
		}
	}
	return ret;
}

static int sched_poc_rr_improved_sysctl_handler(struct ctl_table *table,
					     int write, void __user *buffer,
					     size_t *lenp, loff_t *ppos)
{
	int val = static_branch_likely(&sched_poc_rr_improved) ? 1 : 0;
	struct ctl_table tmp = {
		.data    = &val,
		.maxlen  = sizeof(val),
		.extra1  = &poc_sysctl_zero,
		.extra2  = &poc_sysctl_one,
	};
	int ret = proc_dointvec_minmax(&tmp, write, buffer, lenp, ppos);

	if (!ret && write) {
		if (val) {
			if (!static_key_enabled(&sched_poc_rr_improved))
				static_branch_enable(&sched_poc_rr_improved);
		} else if (static_key_enabled(&sched_poc_rr_improved)) {
			static_branch_disable(&sched_poc_rr_improved);
		}
	}
	return ret;
}

static int sched_poc_target_sticky_sysctl_handler(struct ctl_table *table,
					       int write, void __user *buffer,
					       size_t *lenp, loff_t *ppos)
{
	int val = static_branch_unlikely(&sched_poc_target_sticky) ? 1 : 0;
	struct ctl_table tmp = {
		.data    = &val,
		.maxlen  = sizeof(val),
		.extra1  = &poc_sysctl_zero,
		.extra2  = &poc_sysctl_one,
	};
	int ret = proc_dointvec_minmax(&tmp, write, buffer, lenp, ppos);

	if (!ret && write) {
		if (val) {
			if (!static_key_enabled(&sched_poc_target_sticky))
				static_branch_enable(&sched_poc_target_sticky);
		} else if (static_key_enabled(&sched_poc_target_sticky)) {
			static_branch_disable(&sched_poc_target_sticky);
		}
	}
	return ret;
}

static int sched_poc_greedy_search_handler(struct ctl_table *table,
					       int write, void __user *buffer,
					       size_t *lenp, loff_t *ppos)
{
	int val = static_branch_likely(&sched_poc_greedy_search) ? 1 : 0;
	struct ctl_table tmp = {
		.data    = &val,
		.maxlen  = sizeof(val),
		.extra1  = &poc_sysctl_zero,
		.extra2  = &poc_sysctl_one,
	};
	int ret = proc_dointvec_minmax(&tmp, write, buffer, lenp, ppos);

	if (!ret && write) {
		if (val) {
			if (!static_key_enabled(&sched_poc_greedy_search))
				static_branch_enable(&sched_poc_greedy_search);
		} else if (static_key_enabled(&sched_poc_greedy_search)) {
			static_branch_disable(&sched_poc_greedy_search);
		}
	}
	return ret;
}

static int sched_poc_count_sysctl_handler(struct ctl_table *table,
					  int write, void __user *buffer,
					  size_t *lenp, loff_t *ppos)
{
	int val = static_branch_unlikely(&sched_poc_count_enabled) ? 1 : 0;
	struct ctl_table tmp = {
		.data    = &val,
		.maxlen  = sizeof(val),
		.extra1  = &poc_sysctl_zero,
		.extra2  = &poc_sysctl_one,
	};
	int ret = proc_dointvec_minmax(&tmp, write, buffer, lenp, ppos);

	if (!ret && write) {
		if (val) {
			if (!static_key_enabled(&sched_poc_count_enabled))
				static_branch_enable(&sched_poc_count_enabled);
		} else if (static_key_enabled(&sched_poc_count_enabled)) {
			static_branch_disable(&sched_poc_count_enabled);
		}
	}
	return ret;
}

static int sched_poc_waker_yield_handler(struct ctl_table *table,
					 int write, void __user *buffer,
					 size_t *lenp, loff_t *ppos)
{
	int val = static_branch_likely(&sched_poc_waker_yield) ? 1 : 0;
	struct ctl_table tmp = {
		.data    = &val,
		.maxlen  = sizeof(val),
		.extra1  = &poc_sysctl_zero,
		.extra2  = &poc_sysctl_one,
	};
	int ret = proc_dointvec_minmax(&tmp, write, buffer, lenp, ppos);

	if (!ret && write) {
		if (val) {
			if (!static_key_enabled(&sched_poc_waker_yield))
				static_branch_enable(&sched_poc_waker_yield);
		} else if (static_key_enabled(&sched_poc_waker_yield)) {
			static_branch_disable(&sched_poc_waker_yield);
		}
	}
	return ret;
}


static struct ctl_table sched_poc_sysctls[] = {
	{
		.procname	= "sched_poc_selector",
		.data		= NULL,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= sched_poc_sysctl_handler,
	},
	{
		.procname	= "sched_poc_smt_fallback",
		.data		= NULL,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= sched_poc_smt_fallback_sysctl_handler,
	},
	{
		.procname	= "sched_poc_rr_improved",
		.data		= NULL,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= sched_poc_rr_improved_sysctl_handler,
	},
	{
		.procname	= "sched_poc_target_sticky",
		.data		= NULL,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= sched_poc_target_sticky_sysctl_handler,
	},
	{
		.procname	= "sched_poc_greedy_search",
		.data		= NULL,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= sched_poc_greedy_search_handler,
	},
	{
		.procname	= "sched_poc_count",
		.data		= NULL,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= sched_poc_count_sysctl_handler,
	},
	{
		.procname	= "sched_poc_waker_yield",
		.data		= NULL,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= sched_poc_waker_yield_handler,
	},
	{ },
};

static int __init sched_poc_sysctl_init(void)
{
	pr_info("%s %s by %s [CTZ: %s, PTSelect: %s]\n",
		SCHED_POC_SELECTOR_PROGNAME, SCHED_POC_SELECTOR_VERSION,
		SCHED_POC_SELECTOR_AUTHOR, POC_CTZ64_NAME, POC_PTSELECT_NAME);

	if (!register_sysctl("kernel", sched_poc_sysctls))
		return -ENOMEM;
	return 0;
}
late_initcall(sched_poc_sysctl_init);

#endif /* CONFIG_SYSCTL */

/*
 * Initialize per-CPU RR counters with CPU ID offset.
 * Different starting values shift the FASTRANGE16 phase per CPU,
 * reducing cross-CPU collision probability when multiple CPUs
 * perform burst wakeups against the same idle bitmap snapshot.
 */
static int __init sched_poc_rr_init(void)
{
	int cpu;

	for_each_possible_cpu(cpu)
		per_cpu(poc_rr_counter, cpu) = (u32)cpu;
	return 0;
}
early_initcall(sched_poc_rr_init);

/**************************************************************
 * Status: sysfs interface (always available)
 *
 * Exported at /sys/kernel/poc_selector/status/ for runtime status queries.
 * Reports whether POC is actually active (combining all conditions).
 */

#ifdef CONFIG_SYSFS

/* Root kobject shared with debug section */
static struct kobject *kobj_poc_root;

static bool poc_check_all_llc_eligible(void)
{
	int cpu;

	for_each_online_cpu(cpu) {
		struct sched_domain_shared *sd_share;

		rcu_read_lock();
		sd_share = rcu_dereference(per_cpu(sd_llc_shared, cpu));
		if (sd_share && !sd_share->poc_fast_eligible) {
			rcu_read_unlock();
			return false;
		}
		rcu_read_unlock();
	}
	return true;
}

static ssize_t active_show(struct kobject *kobj,
			   struct kobj_attribute *attr, char *buf)
{
	bool active = static_branch_likely(&poc_selector_active) &&
		      !poc_asym_cpucap_active() &&
		      poc_check_all_llc_eligible();
	return scnprintf(buf, PAGE_SIZE, "%d\n", active ? 1 : 0);
}

static ssize_t symmetric_cpucap_show(struct kobject *kobj,
				     struct kobj_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", poc_asym_cpucap_active() ? 0 : 1);
}

static ssize_t all_llc_eligible_show(struct kobject *kobj,
				     struct kobj_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", poc_check_all_llc_eligible() ? 1 : 0);
}

static ssize_t version_show(struct kobject *kobj,
			    struct kobj_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%s\n", SCHED_POC_SELECTOR_VERSION);
}

static struct kobj_attribute poc_status_active_attr = __ATTR_RO(active);
static struct kobj_attribute poc_status_asym_attr = __ATTR_RO(symmetric_cpucap);
static struct kobj_attribute poc_status_eligible_attr = __ATTR_RO(all_llc_eligible);
static struct kobj_attribute poc_status_version_attr = __ATTR_RO(version);

static struct attribute *poc_status_attrs[] = {
	&poc_status_active_attr.attr,
	&poc_status_asym_attr.attr,
	&poc_status_eligible_attr.attr,
	&poc_status_version_attr.attr,
	NULL,
};

static const struct attribute_group poc_status_group = {
	.name = "status",
	.attrs = poc_status_attrs,
};

/* --- hw_accel: expose which hardware acceleration is in use --- */

#define DEFINE_POC_HW_ATTR(fname, namestr) \
static ssize_t poc_hw_##fname##_show(struct kobject *kobj, \
		struct kobj_attribute *attr, char *buf) \
{ \
	return scnprintf(buf, PAGE_SIZE, "%s\n", namestr); \
} \
static struct kobj_attribute poc_hw_attr_##fname = { \
	.attr = { .name = #fname, .mode = 0444 }, \
	.show = poc_hw_##fname##_show, \
}

DEFINE_POC_HW_ATTR(ctz, POC_CTZ64_NAME);
DEFINE_POC_HW_ATTR(ptselect, POC_PTSELECT_NAME);

/* popcnt: x86 uses runtime alternatives, detect via boot_cpu_has */
static ssize_t poc_hw_popcnt_show(struct kobject *kobj,
				  struct kobj_attribute *attr, char *buf)
{
#if defined(__x86_64__)
	return scnprintf(buf, PAGE_SIZE, "%s\n",
		boot_cpu_has(X86_FEATURE_POPCNT) ? "HW (POPCNT)" : "SW");
#elif defined(__aarch64__)
	return scnprintf(buf, PAGE_SIZE, "HW (CNT)\n");
#elif defined(__riscv) && defined(__riscv_zbb)
	return scnprintf(buf, PAGE_SIZE, "HW (cpop)\n");
#else
	return scnprintf(buf, PAGE_SIZE, "SW\n");
#endif
}

static struct kobj_attribute poc_hw_attr_popcnt = {
	.attr = { .name = "popcnt", .mode = 0444 },
	.show = poc_hw_popcnt_show,
};

static struct attribute *poc_hw_attrs[] = {
	&poc_hw_attr_popcnt.attr,
	&poc_hw_attr_ctz.attr,
	&poc_hw_attr_ptselect.attr,
	NULL,
};

static const struct attribute_group poc_hw_group = {
	.name = "hw_accel",
	.attrs = poc_hw_attrs,
};

/* --- count: per-level hit counters (sysctl kernel.sched_poc_count) --- */

static unsigned long poc_sum_level(enum poc_level lvl)
{
	unsigned long sum = 0;
	int cpu;

	for_each_possible_cpu(cpu)
		sum += per_cpu(poc_debug_cnt[lvl], cpu);
	return sum;
}

#define DEFINE_POC_COUNT_ATTR(fname, level)				\
static ssize_t poc_count_##fname##_show(struct kobject *kobj,	\
		struct kobj_attribute *attr, char *buf)			\
{									\
	return scnprintf(buf, PAGE_SIZE, "%lu\n", poc_sum_level(level));		\
}									\
static struct kobj_attribute poc_count_##fname##_attr = {		\
	.attr = { .name = #fname, .mode = 0444 },			\
	.show = poc_count_##fname##_show,				\
}

DEFINE_POC_COUNT_ATTR(l0w, POC_LV0W);
DEFINE_POC_COUNT_ATTR(l1s, POC_LV1S);
DEFINE_POC_COUNT_ATTR(l1t, POC_LV1T);
DEFINE_POC_COUNT_ATTR(l1p, POC_LV1P);
DEFINE_POC_COUNT_ATTR(l1r, POC_LV1R);
DEFINE_POC_COUNT_ATTR(l2, POC_LV2);
DEFINE_POC_COUNT_ATTR(l3, POC_LV3);
DEFINE_POC_COUNT_ATTR(l4p, POC_LV4P);
DEFINE_POC_COUNT_ATTR(l4r, POC_LV4R);
DEFINE_POC_COUNT_ATTR(l4t, POC_LV4T);
DEFINE_POC_COUNT_ATTR(l5, POC_LV5);
DEFINE_POC_COUNT_ATTR(l6, POC_LV6);
DEFINE_POC_COUNT_ATTR(fallback, POC_FALLBACK);

static ssize_t poc_count_reset_store(struct kobject *kobj,
		struct kobj_attribute *attr,
		const char *buf, size_t count)
{
	int cpu;

	for_each_possible_cpu(cpu)
		memset(per_cpu_ptr(poc_debug_cnt, cpu), 0,
		       sizeof(poc_debug_cnt));
	return count;
}

static struct kobj_attribute poc_count_reset_attr = {
	.attr = { .name = "reset", .mode = 0200 },
	.store = poc_count_reset_store,
};

static struct attribute *poc_count_attrs[] = {
	&poc_count_l0w_attr.attr,
	&poc_count_l1s_attr.attr,
	&poc_count_l1t_attr.attr,
	&poc_count_l1p_attr.attr,
	&poc_count_l1r_attr.attr,
	&poc_count_l2_attr.attr,
	&poc_count_l3_attr.attr,
	&poc_count_l4p_attr.attr,
	&poc_count_l4r_attr.attr,
	&poc_count_l4t_attr.attr,
	&poc_count_l5_attr.attr,
	&poc_count_l6_attr.attr,
	&poc_count_fallback_attr.attr,
	&poc_count_reset_attr.attr,
	NULL,
};

static const struct attribute_group poc_count_group = {
	.name = "count",
	.attrs = poc_count_attrs,
};

static int __init sched_poc_status_init(void)
{
	int ret;

	kobj_poc_root = kobject_create_and_add("poc_selector", kernel_kobj);
	if (!kobj_poc_root)
		return -ENOMEM;

	ret = sysfs_create_group(kobj_poc_root, &poc_status_group);
	if (ret)
		goto err_status;

	ret = sysfs_create_group(kobj_poc_root, &poc_hw_group);
	if (ret)
		goto err_hw;

	ret = sysfs_create_group(kobj_poc_root, &poc_count_group);
	if (ret)
		goto err_selected;

	return 0;

err_selected:
	sysfs_remove_group(kobj_poc_root, &poc_hw_group);
err_hw:
	sysfs_remove_group(kobj_poc_root, &poc_status_group);
err_status:
	kobject_put(kobj_poc_root);
	kobj_poc_root = NULL;
	return ret;
}
late_initcall(sched_poc_status_init);

#endif /* CONFIG_SYSFS */

/**************************************************************
 * WF_SYNC honesty: wakeup-time hooks, called from fair.c:
 */

/*
 * current issues a WF_SYNC wake.  A pending one less than POC_SYNC_LIE_NS
 * ago can still be kept by sleeping soon: this wake joins it, and both
 * are resolved together by the earlier mark.  An older one is a lie
 * already, as current has not slept; this wake then starts a new mark.
 */
static inline void poc_sync_note_wake(void)
{
	struct poc_sync *ps = &current->poc_sync;
	u64 now = local_clock();

	if (ps->mark) {
		if (now - (ps->mark - 1) <= POC_SYNC_LIE_NS) {
			ps->joined = true;
			return;
		}
		poc_sync_resolve(current, now - (ps->mark - 1));
	}
	ps->mark = now + 1;
	ps->on_waker_cpu = false;
	ps->joined = false;
}

/*
 * May @p take the CPU of current, its sync waker?  Only if wake_affine()
 * pulled it there (@target) and nothing else is queued there.  Unlike
 * wake_affine_idle(), count delayed-dequeue entities: such a task is asleep
 * but comes back to this very CPU through ttwu_runnable() when woken, so a
 * hub pulled onto a partner's CPU must not be handed the first wakee of its
 * next burst there as well.  It must pay for both: once they share the
 * CPU, @p in turn sync-wakes current there, and a lie then serialises them
 * as surely as current's own.  A wakee that never issued a sync wake has
 * no say: how its other wakeups are handled is CFS's business.
 */
static inline u8 poc_sync_decide(struct task_struct *p, int prev, int target)
{
	int cpu = smp_processor_id();
	struct rq *rq = cpu_rq(cpu);

	if (!static_branch_likely(&sched_poc_waker_yield) ||
	    target != cpu ||
	    rq->nr_running > 1 ||
	    !cpus_share_cache(cpu, prev) ||
	    !cpumask_test_cpu(cpu, tsk_cpus_allowed(p)) ||
	    !poc_sync_waker_trusted(current) ||
	    !poc_sync_wakee_trusted(p))
		return POC_SYNC_NO;
	return POC_SYNC_YES;
}

/*
 * select_idle_sibling() hook, once the early idle-core checks found
 * nothing.  Returns the CPU POC picked or -1 to let CFS search on.
 *
 * On this 4.4 port POC never returns -2: the SIS_UTIL overload gate does
 * not exist here.  The -2 sentinel is kept in the API for hook
 * compatibility (the 6.12 call site tests for it), but the branch is
 * dead code on this kernel.
 *
 * POC returns -1 for Level 0s saturation (no idle CPUs in bitmap), but CFS
 * may still find sched_idle CPUs, so we must NOT skip CFS in that case.
 */
static __always_inline int poc_select_idle_sibling(struct task_struct *p,
						   int prev, int target,
						   int recent)
{
	struct sched_domain_shared *sd_share =
		rcu_dereference(per_cpu(sd_llc_shared, target));

	if (static_branch_likely(&poc_selector_active)
			&& !poc_asym_cpucap_active()
			&& sd_share && likely(sd_share->poc_fast_eligible)) {
		int cpu = select_idle_cpu_poc(target, prev, recent,
					      sd_share, p, tsk_cpus_allowed(p),
					      true);

		if (cpu != -1)
			return cpu;
	}
	poc_count(POC_FALLBACK);
	return POC_NO_CPU;
}

/*
 * HMP wake-path entry, called when select_best_cpu() has chosen @target:
 * under CONFIG_SCHED_HMP the SIS hook never runs, so this is POC's only
 * chance to place a wakee.  Search @target's LLC for an idle CPU and
 * return it, or -1 to keep HMP's choice.
 *
 * Deliberately unlike poc_select_wake_cpu():
 * - no prev-CPU shortcut: @prev is not consulted (Level 1p/4p are passed
 *   @target, so prev != target is false and they cannot fire);
 * - no poc_asym_cpucap_active() test: HMP is exactly the configuration
 *   where that shim is true;
 * - no waker-yield: the sync verdict is not established on this path, so
 *   select_idle_cpu_poc() is entered with waker_yield=false.
 */
int poc_hmp_select(struct task_struct *p, int target)
{
	struct sched_domain_shared *sd_share;
	int cpu;

	if (!static_branch_likely(&poc_selector_active))
		return POC_NO_CPU;

	rcu_read_lock();
	sd_share = rcu_dereference(per_cpu(sd_llc_shared, target));
	if (!sd_share || !READ_ONCE(sd_share->poc_fast_eligible)) {
		rcu_read_unlock();
		return POC_NO_CPU;
	}
	cpu = select_idle_cpu_poc(target, target, POC_NO_CPU, sd_share, p,
				 tsk_cpus_allowed(p), false);
	rcu_read_unlock();

	return cpu >= 0 ? cpu : POC_NO_CPU;
}

/* select_idle_sibling()'s last resort: avoid enqueuing behind RT/DL tasks on target */
static __always_inline int poc_last_resort(int prev, int target)
{
	if (static_branch_likely(&poc_selector_active) &&
	    rt_task(cpu_rq(target)->curr) &&
	    prev != target && !rt_task(cpu_rq(prev)->curr))
		return prev;
	return target;
}

/* 4.4 has no is_idle_core(): on sdm660 (no SMT) an idle CPU is an idle core. */
static __always_inline bool poc_idle_core(int cpu)
{
	return idle_cpu(cpu);
}

/* the fast path of select_task_rq_fair() with POC active */
static int poc_select_wake_cpu(struct task_struct *p, int prev, int target, int sync)
{
	bool learn = sync && in_task() && current->sched_class == &fair_sched_class;
	u8 verdict = POC_SYNC_NO;
	int new_cpu;

	if (learn) {
		poc_sync_note_wake();
		__this_cpu_write(poc_sync_noted, p);
		verdict = poc_sync_decide(p, prev, target);
	}
	__this_cpu_write(poc_sync_verdict, verdict);

	/* not the waker's CPU: an idle prev core is the cheapest place */
	if (verdict == POC_SYNC_NO && !poc_asym_cpucap_active() &&
	    cpumask_test_cpu(prev, tsk_cpus_allowed(p)) && poc_idle_core(prev)) {
		poc_count(POC_LV1P);
		poc_commit_cpu(prev);
		new_cpu = prev;
	} else {
		new_cpu = select_idle_sibling(p, prev, target);
	}

	return new_cpu;
}

/*
 * A sync wakee on its waker's CPU.  A trusted waker
 * (poc_sync_waker_trusted()) sleeps within POC_SYNC_LIE_NS of its own
 * CPU time or lies briefly.  If it may still have more sync wakes to
 * issue (poc_sync_waker_busy()), let the wakee wait for it to sleep
 * rather than cut off the rest of the burst for the wakee's whole
 * run.  Otherwise the wakee preempts: it answers before the waker
 * blocks, which spares the waker a sleep and a wakeup.  Every 16th
 * such wake (the explore counter wrapping) waits instead, so that the
 * waker is still seen doing what it would anyway.  A preempting
 * wakee's wake is not learned from, liar's or not: what the waker does
 * next is then not its own choice.  A wake that came through
 * ttwu_runnable() did not pass poc_select_wake_cpu(): note it here.
 */
static bool poc_sync_wakee_waits(struct rq *rq, struct task_struct *curr,
				 struct task_struct *p, int wake_flags)
{
	struct poc_sync *ps = &curr->poc_sync;

	if (!(wake_flags & WF_SYNC) || curr != current || !in_task() ||
	    !static_branch_likely(&poc_selector_active))
		return false;
	if (__this_cpu_read(poc_sync_noted) != p)
		poc_sync_note_wake();
	__this_cpu_write(poc_sync_noted, NULL);
	if (static_branch_likely(&sched_poc_waker_yield) &&
	    poc_sync_waker_trusted(curr) &&
	    (poc_sync_waker_busy(curr) || !++ps->explore))
		return true;
	ps->on_waker_cpu = true;
	return false;
}

#endif /* CONFIG_SCHED_POC_SELECTOR */
