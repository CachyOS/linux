// SPDX-License-Identifier: GPL-2.0
/*
 * nap.c — Nap CPUIdle governor, v0.7
 *
 * An idle period ends early only when something from outside arrives: a
 * device interrupt or a wakeup sent by another CPU.  Its own timer, the tick
 * and the governor's own timer end it on schedule, and are known.  So the
 * governor learns, per CPU, when the next arrival of each source comes (a
 * renewal hazard over the time since that source last arrived, corrected by
 * a small network trained online), and chooses a plan for the period: which
 * state, whether to move deeper after a while, whether to wake up every so
 * often to keep the core from sinking, and whether to leave the last state
 * just before the timer (prewake).  The plan minimises
 *
 *     E[energy] + lambda * P(a user task waits) * E[exit latency]
 *
 * with the energy and exit latency of each plan, for an end at each time, in
 * tables made from a calibration of the machine (power by the occupancy of
 * the core, the LLC and the package; exit latency by state, context and the
 * time spent in the state), or from the driver's states without one.  Who
 * else is idle at entry (the SMT sibling, the whole package) picks the exit
 * latency context.
 *
 * The integer side here does the bookkeeping: periods, their causes, the
 * idle count, the governor timer, the hooks and sysfs.  The arithmetic
 * is in nap_fpu.c, compiled with SSE and called inside kernel_fpu_begin().
 */

#include <linux/cpuidle.h>
#include <linux/cpu.h>
#include <linux/kernel_stat.h>
#include <linux/version.h>
#include <linux/kobject.h>
#include <linux/percpu.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/sched/clock.h>
#include <linux/sysfs.h>
#include <linux/string.h>
#include <linux/tick.h>
#include <linux/hrtimer.h>
#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/smp.h>
#include <linux/tracepoint.h>
#include <linux/sched.h>
#include <linux/notifier.h>
#include <linux/power_supply.h>
#include <linux/workqueue.h>
#include <asm/simd.h>
#include <asm/fpu/api.h>
#include <asm/cpufeature.h>
#include <asm/cpu_device_id.h>
#include <asm/intel-family.h>
#if __has_include(<asm/cpuid/api.h>)
#include <asm/cpuid/api.h>	/* cpuid_eax(), 6.18 on */
#endif

#include "nap.h"
#include "nap_selftest.h"

#ifdef NAP_OOT
#include <linux/module.h>
extern ktime_t nap_oot_sleep_length(ktime_t *delta_next);
extern s64 nap_oot_latency_req(unsigned int cpu);
extern int nap_oot_register_governor(struct cpuidle_governor *gov);
extern bool nap_oot_tick_stopped(void);
extern bool nap_oot_got_tick(void);
extern ktime_t nap_oot_next_event(void);
#define nap_sleep_length		nap_oot_sleep_length
#define nap_latency_req			nap_oot_latency_req
#define nap_register_governor		nap_oot_register_governor
#define nap_tick_stopped		nap_oot_tick_stopped
#define nap_got_tick			nap_oot_got_tick
#define nap_next_event			nap_oot_next_event
#else
#include "../gov.h"
#define nap_sleep_length		tick_nohz_get_sleep_length
#define nap_latency_req			cpuidle_governor_latency_req
#define nap_register_governor		cpuidle_register_governor
#define nap_tick_stopped		tick_nohz_tick_stopped
#define nap_got_tick			tick_nohz_idle_got_tick
#define nap_next_event			tick_nohz_get_next_hrtimer
#endif

#ifndef NAP_GOV_NAME
#define NAP_GOV_NAME	"nap"
#endif
#ifndef NAP_SYSFS_NAME
#define NAP_SYSFS_NAME	"nap"
#endif
#ifndef NAP_RATING
#define NAP_RATING	18
#endif

#define CPUIDLE_NAP_PROGNAME "Nap CPUIdle Governor"
#define CPUIDLE_NAP_AUTHOR   "Masahito Suzuki"
#define CPUIDLE_NAP_VERSION  "0.7.1"

/* a source never seen: as if it last arrived this long ago */
#define NAP_AGE0_NS	4000000000ULL
/* idles shorter than this, three in a row, skip the planner */
#define NAP_QUICK_NS	20000ULL
/* a wakeup this close to the timer is the timer's */
#define NAP_TIMER_SLACK_NS	20000ULL
#define NAP_POLL_MIN_NS	1000ULL
#define NAP_POLL_MARGIN_NS	1000ULL

/* ================================================================
 * Tunables
 * ================================================================ */

/*
 * Weight of a us of latency that a user task waits for, by power profile,
 * x 1000: the price is the weight times the tables' unit (nap.h), 7/3 W
 * for a calibration, so 133 W = 133 uJ/us when wakes come first
 * (performance; 400 W used 0.1-0.6 W more for the same wait on all three
 * machines, 2026-12-10), 5 W when energy does (powersave), 7 W between
 * them (balanced).  The figures below are Kaby Lake's, calibrated, at 400 W.  Each load turns from
 * shallow to deep at its own price (Kaby Lake: a 1.3 ms timer between 5 and
 * 7 W, the bimodal wakes between 7 and 10 W); at 7 W the first keeps C1
 * (13 us late, 1.0-1.1 W) and the second sleeps deep (60-64 us, 0.70-0.72
 * W, as teo).  Kaby Lake at 400 MHz, against teo: at 400 W a 1 ms timer
 * is woken 37-44 us late (teo 28-57 us) for 0.77-0.88 W (teo 1.07-1.58).
 * A CPU woken from another one after 40 us or 3 ms (bimodal) is kept in
 * C1 up to 30 W, which costs 0.08-0.10 W over teo; from 10 W it sleeps
 * deep (10 W flips between the two), at 5 W for 0.64 W (teo 0.71-0.73),
 * 83 us late (teo 51-58).  nap_rho_milli is the one in use.
 */
static unsigned int nap_rho_perf_milli = NAP_RHO_PERF_MILLI;
static unsigned int nap_rho_bal_milli = NAP_RHO_BAL_MILLI;
static unsigned int nap_rho_save_milli = NAP_RHO_SAVE_MILLI;
static unsigned int nap_rho_milli = NAP_RHO_PERF_MILLI;
/* online learning rate of the correction network, x 1e6 */
static unsigned int nap_lr_micro = 10000;
static bool nap_learn = true;
static bool nap_prewake_on = true;
/* the correction of the renewal hazard (enum nap_corr) */
static int nap_corr = NAP_CORR_LIN;
static const char * const nap_corr_name[NAP_CORR_MAX] = { "nn", "linear", "none" };
/* plans the planner may choose, a bit each */
static unsigned int nap_plan_mask = (1u << NAP_NPLAN) - 1;

/*
 * Classes of core.  The core types of a hybrid processor differ in how deep
 * their states get while they sit in them and in how long they take to
 * leave, so each class learns its own exit latency and plans with its own
 * live tables.  A class is a core type as the processor reports it, on a
 * hybrid processor only (nap_cls_read()): Intel's CPUID 0x1a EAX (type and
 * native model), AMD's CPUID 0x80000026 EBX[31:24] (type and native mode),
 * with whether the CPU shares CPU 0's last-level cache (Meteor Lake's
 * low-power E-cores are E-cores on an island of their own).  Every core of
 * a processor that is not hybrid is one class, however many caches they
 * share: a cache is a power domain, not a kind of core.
 * Classes past NAP_LK share the last one.
 */
static u64 nap_cls_key[NAP_LK];
static struct cpumask nap_cls_mask[NAP_LK];
static int nap_ncls;
static DEFINE_SPINLOCK(nap_cls_lock);

/*
 * The live tables of each class: the base with what the class learned.
 * NULL until the tables from the driver are made (nap_drv_work), right
 * after the first CPU is enabled.
 */
static const struct nap_tables __rcu *nap_tab[NAP_LK];
/* the base of each class the learned latencies start from: the driver's or a calibration */
static const struct nap_tables *nap_tab_base[NAP_LK];
/* the tables made from the driver's states (nap_tab_driver()) */
static struct nap_tables nap_tab_drv;

/* exit latency learned on the machine (nap.h), per class of core */
static struct nap_latcells nap_lc[NAP_LK];
static bool nap_learn_lat = true;
static unsigned int nap_lc_samples[NAP_LK], nap_lc_used[NAP_LK];
static int nap_lc_changed[NAP_LK];
/*
 * What the class's tables were last built from: the delay each slot lent
 * (nap_latnear, -1 none) and the warm path after the exit; the slots the
 * build looked up; how many builds; whether the next round must build.
 */
#define NAP_LSLOTS	(NAP_LS * NAP_LC * NAP_LM * NAP_XB)
static s32 nap_lc_lent[NAP_LK][NAP_LSLOTS], nap_lc_lentse[NAP_LK][NAP_LSLOTS];
static s32 nap_lc_abase[NAP_LK];
static u8 nap_lc_look[NAP_LK][NAP_LSLOTS];
static unsigned int nap_lc_builds[NAP_LK];
/* the slot that last asked for a build: index, delay then and now, its error */
static s32 nap_lc_why[NAP_LK][4];
static bool nap_lc_force[NAP_LK];
static void nap_lat_work_fn(struct work_struct *w);
/* deferrable: an idle CPU is not woken to look; the samples wait for it */
static DECLARE_DEFERRABLE_WORK(nap_lat_work, nap_lat_work_fn);
static void nap_drv_fn(struct work_struct *w);
static DECLARE_WORK(nap_drv_work, nap_drv_fn);
static bool nap_lat_started;


/*
 * SIMD level: max_simd = scalar | sse2 | avx2 | avx512, capped by what the
 * processor has and what passed the boot check.
 */
static const char * const nap_isa_name[NAP_ISA_MAX] = {
	"scalar", "sse2", "avx2", "avx512"
};
static int nap_isa_req = NAP_ISA_AVX512;
static int nap_isa_cpu = NAP_ISA_SCALAR;
static const struct nap_fpu_ops *nap_ops = &nap_fpu_scalar;

static void nap_apply_isa(void)
{
	WRITE_ONCE(nap_ops, nap_fpu_isa[min(nap_isa_req, nap_isa_cpu)]);
}
static DEFINE_MUTEX(nap_tab_lock);

/* ================================================================
 * Per-CPU state
 * ================================================================ */

enum { NAP_END_IRQ, NAP_END_REMOTE, NAP_END_TIMER, NAP_END_OTHER };

struct nap_cpu {
	/* learned, kept across nap_enable() */
	struct nap_model m;
	u16 pu_q8[3];
	/* class of core (nap_cls_key), once CPUID has been read on the CPU */
	u32 cls_type;
	bool cls_read, cls_set;
	u8 cls;

	struct hrtimer gt;
	/*
	 * Switches from idle to a user task on this CPU (nap_switch()), and
	 * the others' count and time at the last sample
	 */
	unsigned long uw_own, uw_c[NAP_LK];
	u64 uw_t;
	u32 uw_hz[NAP_LK];

	/* runtime, cleared by nap_enable() from here on */
	int clear_from;
	bool active, open, cont, quick, gt_armed, gt_fired, planned, stop;
	bool promoted;
	int plan, pub, pu_kind;
	/* the first breakpoint of the tables the period was planned with */
	u8 brk0;
	u64 ts_first, t_end, t_promote, t_refresh, t_prewake, t_gt;
	unsigned long sw_ref;
	u32 dev0;
	u64 waking_ts;
	/* the task this CPU last woke, and when (nap_migrate()) */
	struct task_struct *wk_p;
	u64 wk_ts;
	/*
	 * The deepest state of the period; at its end, when a task is to run,
	 * the exit time and the cell its delay after the exit goes to
	 */
	int k_deep, a_k, a_xb;
	bool a_pending;
	u64 a_exit;
	/* the arrival history (struct nap_in is made from it) */
	u64 last_arr[NAP_SRC];
	s32 ew_lg[NAP_SRC], ew_dv[NAP_SRC];
	u8 hist[16], hist_i, nhist, cnt[4], prev_kind;
	u64 prev_ns, hist_net[3];
	/* the last period, waiting to be learned from */
	struct nap_in in;
	struct nap_end end;
	bool have_end;
	/* stats */
	u64 n_period, n_quick, n_abort, n_plan[NAP_NPLAN], n_end[4];
	u64 n_ctx[NAP_NCTX], n_prewake, n_promote, n_refresh, n_stop, n_spur;
	u64 n_nofpu;
};

static struct nap_cpu **nap_cpus;

/* the CPUs idle in the package (in a state >= 1, POLL not counted) */
static atomic_t nap_cnt;

static void nap_pub(struct nap_cpu *d, int k)
{
	int v = (k >= 1) - (d->pub >= 1);

	if (v)
		atomic_add(v, &nap_cnt);
	WRITE_ONCE(d->pub, k);
}

static struct nap_cpu *nap_sibling(int cpu)
{
	int sib = cpumask_any_but(topology_sibling_cpumask(cpu), cpu);

	return sib < nr_cpu_ids ? nap_cpus[sib] : NULL;
}

/*
 * The exit latency context at entry, as the kit measures it: 2 when every
 * other CPU of the package is idle (it has to wake), 1 when the SMT sibling
 * is (the core has to; a CPU without a sibling has its core to itself), 0
 * when the sibling runs.  The domains between (an LLC, a CCD) take no
 * context of their own: on the machines measured, their exit sits with the
 * core's or the package's.
 */
static int nap_ctx(int cpu)
{
	struct nap_cpu *sb;

	if (atomic_read(&nap_cnt) >= (int)num_online_cpus() - 1)
		return 2;
	sb = nap_sibling(cpu);
	return !sb || READ_ONCE(sb->pub) >= 1;
}

static u32 nap_irqs(void)
{
	return (u32)this_cpu_read(kstat.irqs_sum);
}

/* log2 of v (v >= 1), x 1024, to within 0.01 */
/*
 * log2(v) in Q10, v >= 1, corrected: e + m + c m (1 - m) with c = 89/256
 * from a table on the top 8 bits of m (within 0.009 of log2).  From intfp
 * by Masahito Suzuki (u64_to_log32fp_corr, ofp 16, its encode table).
 */
static const u16 nap_lg_corr[256] = {
	    0,    89,   177,   264,   350,   436,   521,   606,   690,   773,   855,   937,  1018,  1098,  1178,  1257,
	 1335,  1413,  1489,  1565,  1641,  1716,  1790,  1863,  1936,  2008,  2079,  2150,  2219,  2289,  2357,  2425,
	 2492,  2558,  2624,  2689,  2753,  2817,  2880,  2942,  3004,  3065,  3125,  3184,  3243,  3301,  3358,  3415,
	 3471,  3526,  3581,  3635,  3688,  3740,  3792,  3843,  3894,  3943,  3992,  4041,  4088,  4135,  4182,  4227,
	 4272,  4316,  4360,  4402,  4444,  4486,  4526,  4566,  4606,  4644,  4682,  4719,  4756,  4792,  4827,  4861,
	 4895,  4928,  4960,  4992,  5023,  5053,  5083,  5112,  5140,  5167,  5194,  5220,  5245,  5270,  5294,  5317,
	 5340,  5362,  5383,  5404,  5423,  5443,  5461,  5479,  5496,  5512,  5528,  5543,  5557,  5570,  5583,  5596,
	 5607,  5618,  5628,  5637,  5646,  5654,  5661,  5668,  5674,  5679,  5683,  5687,  5690,  5693,  5695,  5696,
	 5696,  5696,  5695,  5693,  5690,  5687,  5683,  5679,  5674,  5668,  5661,  5654,  5646,  5637,  5628,  5618,
	 5607,  5596,  5583,  5570,  5557,  5543,  5528,  5512,  5496,  5479,  5461,  5443,  5423,  5404,  5383,  5362,
	 5340,  5317,  5294,  5270,  5245,  5220,  5194,  5167,  5140,  5112,  5083,  5053,  5023,  4992,  4960,  4928,
	 4895,  4861,  4827,  4792,  4756,  4719,  4682,  4644,  4606,  4566,  4526,  4486,  4444,  4402,  4360,  4316,
	 4272,  4227,  4182,  4135,  4088,  4041,  3992,  3943,  3894,  3843,  3792,  3740,  3688,  3635,  3581,  3526,
	 3471,  3415,  3358,  3301,  3243,  3184,  3125,  3065,  3004,  2942,  2880,  2817,  2753,  2689,  2624,  2558,
	 2492,  2425,  2357,  2289,  2219,  2150,  2079,  2008,  1936,  1863,  1790,  1716,  1641,  1565,  1489,  1413,
	 1335,  1257,  1178,  1098,  1018,   937,   855,   773,   690,   606,   521,   436,   350,   264,   177,    89,
};

static s32 nap_log2_q10(u64 v)
{
	int clz = __builtin_clzll(v);
	u32 m = (u32)((v << clz) >> 47);	/* 1.16, the leading 1 included */

	m += nap_lg_corr[(m >> 8) & 255];
	return (s32)(((u32)(62 - clz) << 16) + m) >> 6;
}

static enum hrtimer_restart nap_gt_fn(struct hrtimer *t)
{
	struct nap_cpu *d = container_of(t, struct nap_cpu, gt);

	d->gt_fired = true;
	return HRTIMER_NORESTART;
}

/* the deepest usable state no deeper than k */
static int nap_usable(struct cpuidle_driver *drv, struct cpuidle_device *dev,
		      int k, s64 lat)
{
	k = min(k, drv->state_count - 1);
	for (; k > 0; k--)
		if (!dev->states_usage[k].disable &&
		    (s64)drv->states[k].exit_latency_ns <= lat)
			return k;
	return 0;
}

static void nap_pu(struct nap_cpu *d, bool user)
{
	int k = d->pu_kind;

	if (k < 0 || k > 2)
		return;
	d->pu_q8[k] += ((user ? 256 : 0) - (int)d->pu_q8[k]) / 64;
	d->pu_kind = -1;
}

static void nap_fill_in(struct nap_cpu *d, int cpu, u64 now, u64 tick_ns,
			struct nap_in *in)
{
	int s;

	for (s = 0; s < NAP_SRC; s++) {
		u64 l = d->last_arr[s];

		in->age_ns[s] = l && l <= now ? now - l : NAP_AGE0_NS;
		in->ew_lg[s] = d->ew_lg[s];
		in->ew_dv[s] = d->ew_dv[s];
	}
	in->hor_ns = d->t_end - now;
	in->tick_ns = tick_ns;
	in->prev_ns = d->prev_ns;
	memcpy(in->cnt, d->cnt, sizeof(in->cnt));
	in->nhist = d->nhist;
	in->prev_kind = d->prev_kind;
	memcpy(in->pu_q8, d->pu_q8, sizeof(in->pu_q8));
	in->rho_milli = READ_ONCE(nap_rho_milli);
	/*
	 * The others' user wakeups per second, per class of core, over at
	 * least 4 ms (longer with more than 16 CPUs, so that reading them
	 * stays cheap), smoothed over four such spans.  Their counts are read
	 * only then: a shared counter would bounce between the CPUs at every
	 * wakeup.
	 */
	{
		u64 dt = now - d->uw_t;

		if (dt >= 4 * NSEC_PER_MSEC * DIV_ROUND_UP(num_online_cpus(), 16)) {
			unsigned long c[NAP_LK] = { };
			u64 r;
			int o;

			for_each_online_cpu(o)
				if (o != cpu && nap_cpus[o])
					c[READ_ONCE(nap_cpus[o]->cls)] += READ_ONCE(nap_cpus[o]->uw_own);
			for (o = 0; o < NAP_LK; o++) {
				/* a CPU gone offline took its count with it: start over */
				r = c[o] >= d->uw_c[o] ?
				    min_t(u64, (u64)(c[o] - d->uw_c[o]) * NSEC_PER_SEC / dt,
					  1000000) : d->uw_hz[o];
				if (d->uw_t)
					d->uw_hz[o] += ((s64)r - (s64)d->uw_hz[o]) / 4;
				d->uw_c[o] = c[o];
			}
			d->uw_t = now;
		}
		memcpy(in->uw_hz, d->uw_hz, sizeof(in->uw_hz));
		in->ncls = READ_ONCE(nap_ncls);
	}
	in->corr = READ_ONCE(nap_corr);
	nap_in_logs(in);
}

/* a round that was never reflected: a wakeup was pending already */
/* close an open period without learning from it: its end is not known */
static void nap_drop(struct nap_cpu *d)
{
	d->cont = false;
	if (d->open) {
		d->open = false;
		d->have_end = false;
		nap_pub(d, -1);
	}
}

static void nap_abort(struct nap_cpu *d)
{
	d->active = false;
	d->quick = false;
	nap_drop(d);
	d->n_abort++;
}

/* plan a new period: learn from the last one, then choose */
static void nap_start(struct cpuidle_driver *drv, struct cpuidle_device *dev,
		      struct nap_cpu *d, u64 now)
{
	const struct nap_fpu_ops *ops = READ_ONCE(nap_ops);
	const struct nap_tables *tab;
	struct nap_in in;
	struct nap_out out = { };
	ktime_t dnext = 0;
	u64 sleep, tick;
	int r;

	sleep = ktime_to_ns(nap_sleep_length(&dnext));
	tick = nap_tick_stopped() ? 0 : ktime_to_ns(dnext);
	d->ts_first = now;
	d->t_end = now + sleep;
	d->dev0 = nap_irqs();
	d->open = true;
	d->planned = false;
	d->promoted = false;
	d->k_deep = 0;
	d->a_pending = false;
	d->t_promote = d->t_refresh = d->t_prewake = U64_MAX;
	nap_fill_in(d, dev->cpu, now, tick, &in);
	rcu_read_lock();
	tab = rcu_dereference(nap_tab[d->cls]);
	if (unlikely(!tab || !may_use_simd())) {
		rcu_read_unlock();
		d->have_end = false;
		d->stop = true;
		d->n_nofpu++;
		return;
	}
	r = nap_ctx(dev->cpu);
	d->n_ctx[r]++;
	in.ctx = r;
	d->brk0 = tab->brk[0];
	kernel_fpu_begin();
	if (d->have_end)
		ops->learn(&d->m, &d->in, &d->end,
			   READ_ONCE(nap_learn) ? READ_ONCE(nap_lr_micro) : 0);
	ops->plan(&d->m, &in, tab, READ_ONCE(nap_plan_mask), &out);
	kernel_fpu_end();
	d->have_end = false;
	d->in = in;
	d->plan = out.plan;
	d->planned = true;
	d->n_plan[out.plan]++;
	{
		const struct nap_plan *p = &tab->plan[out.plan];

		if (p->p_us != NAP_NOPROMO)
			d->t_promote = now + (u64)p->p_us * NSEC_PER_USEC;
		if (p->r_us)
			d->t_refresh = now + (u64)p->r_us * NSEC_PER_USEC;
	}
	rcu_read_unlock();
	if (out.prewake && READ_ONCE(nap_prewake_on) && out.lead_ns < sleep) {
		d->t_prewake = d->t_end - out.lead_ns;
		d->n_prewake++;
	}
	/*
	 * Keep the tick when an arrival before it is likely: it costs no more
	 * than a wakeup, and stopping it costs the nohz work both ways.
	 */
	d->stop = out.p_tick_q8 >= 128;
}

static int nap_select(struct cpuidle_driver *drv, struct cpuidle_device *dev,
		      bool *stop_tick)
{
	struct nap_cpu *d = nap_cpus[dev->cpu];
	const struct nap_tables *tab;
	u64 now, next = U64_MAX;
	s64 lat;
	int k;
	bool cont, poll;

	if (unlikely(drv->state_count <= 1))
		return 0;
	if (d->gt_armed) {
		hrtimer_cancel(&d->gt);
		d->gt_armed = false;
	}
	if (unlikely(d->active))
		nap_abort(d);
	/* no task ran since the last wakeup: no one waited for it */
	nap_pu(d, false);
	d->a_pending = false;
	/*
	 * A round goes on with the previous one only when the CPU never left
	 * the idle task in between.
	 */
	cont = d->cont && current->nivcsw == d->sw_ref;
	/*
	 * A period that went on past its last wakeup but saw a task run
	 * since (nap_switch() closes it when it can) ends unlearned.
	 */
	if (!cont)
		nap_drop(d);
	d->cont = false;
	lat = nap_latency_req(dev->cpu);
	d->active = true;

	/*
	 * Back-to-back short idles (ping-pong): planning would cost more than
	 * the idle.  POLL for twice the longest of the last three; every
	 * 256th time the period is planned properly.
	 */
	if (!cont && d->hist_net[2] &&
	    max3(d->hist_net[0], d->hist_net[1], d->hist_net[2]) < NAP_QUICK_NS &&
	    (++d->n_quick & 255)) {
		u64 lim = max3(d->hist_net[0], d->hist_net[1], d->hist_net[2]);

		dev->poll_limit_ns = clamp_t(u64, 2 * lim + NAP_POLL_MARGIN_NS,
					     NAP_POLL_MIN_NS, 2 * NAP_QUICK_NS);
		*stop_tick = false;
		d->quick = true;
		return 0;
	}

	now = local_clock();
	if (!cont || !d->open)
		nap_start(drv, dev, d, now);
	else if (now >= d->t_refresh) {
		rcu_read_lock();
		tab = rcu_dereference(nap_tab[d->cls]);
		d->t_refresh = now + (u64)tab->plan[d->plan].r_us * NSEC_PER_USEC;
		rcu_read_unlock();
		d->n_refresh++;
	}

	if (d->planned) {
		rcu_read_lock();
		tab = rcu_dereference(nap_tab[d->cls]);
		k = now >= d->t_promote ? tab->plan[d->plan].k2 :
					  tab->plan[d->plan].k1;
		rcu_read_unlock();
		if (now >= d->t_prewake)
			k = 0;
	} else {
		k = d->brk0;	/* no FPU: the first breakpoint */
	}
	k = nap_usable(drv, dev, k, lat);
	if (k > d->k_deep)
		d->k_deep = k;
	poll = drv->states[k].flags & CPUIDLE_FLAG_POLLING;

	if (d->t_promote > now)
		next = d->t_promote;
	if (d->t_refresh > now)
		next = min(next, d->t_refresh);
	if (d->t_prewake > now)
		next = min(next, d->t_prewake);
	if (next >= d->t_end)
		next = U64_MAX;

	if (poll) {
		u64 lim = next != U64_MAX ? next - now :
			  (d->t_end > now ? d->t_end - now : 0) + NAP_POLL_MARGIN_NS;

		dev->poll_limit_ns = max_t(u64, lim, NAP_POLL_MIN_NS);
	} else if (next != U64_MAX) {
		d->t_gt = next;
		d->gt_fired = false;
		d->gt_armed = true;
		hrtimer_start(&d->gt, ns_to_ktime(next - now),
			      HRTIMER_MODE_REL_PINNED_HARD);
	}
	if (d->planned && now >= d->t_promote && !d->promoted) {
		d->promoted = true;
		d->n_promote++;
	}
	*stop_tick = !poll && d->stop;
	if (*stop_tick)
		d->n_stop++;
	nap_pub(d, k);
	return k;
}

/*
 * One observed exit delay: driver state idx, mode 0 (I) / 1 (T).  An
 * arrival's is filed by the time in the state; a timer's by the time since
 * the period began, or since the promotion: a refresh wakes the core, not
 * the package (nap_lat_tables() looks them up the same way).
 */
static void nap_lat_add(struct nap_cpu *d, int idx, int m, int xb, s64 late)
{
	struct nap_latcells *lc = &nap_lc[d->cls];
	int c, n;
	u32 v, x, dv;

	if (!READ_ONCE(nap_learn_lat) || idx < 0 || idx >= NAP_LS ||
	    late < 0 || late > 5 * NSEC_PER_MSEC || d->in.ctx >= NAP_NCTX)
		return;
	/* below the first breakpoint the CPU's domains stay up */
	c = idx < d->brk0 ? 0 : d->in.ctx;
	n = READ_ONCE(lc->n[idx][c][m][xb]);
	v = READ_ONCE(lc->ns[idx][c][m][xb]);
	dv = READ_ONCE(lc->dv[idx][c][m][xb]);
	x = (u32)late;
	/*
	 * The mean of the first 32, then an EWMA of 1/32 (races lose a sample);
	 * the same for the absolute deviation from the mean before.  Past 8
	 * samples a sample counts at most 4 deviations (and 5 us) from the
	 * mean, either way (a Huber mean): delays have long tails (another
	 * task, an interrupt), and one sample moves a cell by at most 4 dv / n.
	 */
	if (n >= 8) {
		u32 k = max(4 * dv, 5000u);

		x = clamp(x, v > k ? v - k : 0, v + k);
	}
	if (n < 32)
		n++;
	dv = n == 1 ? 0 : (u32)((s64)dv + ((s64)abs((s64)x - (s64)v) - (s64)dv) / n);
	v = n == 1 ? x : (u32)((s64)v + ((s64)x - (s64)v) / n);
	WRITE_ONCE(lc->ns[idx][c][m][xb], v);
	WRITE_ONCE(lc->dv[idx][c][m][xb], dv);
	WRITE_ONCE(lc->n[idx][c][m][xb], n);
	WRITE_ONCE(nap_lc_samples[d->cls], nap_lc_samples[d->cls] + 1);
}

/* the bin of a timer's delay, and of the delay after the exit */
static int nap_lat_tbin(struct nap_cpu *d, u64 now)
{
	return nap_xbin(now - (d->promoted ? d->t_promote : d->ts_first));
}

static void nap_lat_obs(struct nap_cpu *d, struct cpuidle_device *dev, int idx,
			int m, s64 late, u64 now)
{
	nap_lat_add(d, idx, m, m ? nap_lat_tbin(d, now) : nap_xbin(dev->last_residency_ns),
		    late);
}

static void nap_hist(struct nap_cpu *d, int kind)
{
	if (d->nhist == 16)
		d->cnt[d->hist[d->hist_i]]--;
	else
		d->nhist++;
	d->hist[d->hist_i] = kind;
	d->cnt[kind]++;
	d->hist_i = (d->hist_i + 1) & 15;
}

static void nap_reflect(struct cpuidle_device *dev, int index)
{
	struct nap_cpu *d = nap_cpus[dev->cpu];
	struct cpuidle_driver *drv = cpuidle_get_cpu_driver(dev);
	bool expired, fired, got_tick, final;
	u64 now, w, x;
	int src = -1, kind;

	if (!d->active || !drv)
		return;
	d->active = false;
	if (d->quick) {
		d->quick = false;
		dev->poll_time_limit = false;
		d->hist_net[2] = d->hist_net[1];
		d->hist_net[1] = d->hist_net[0];
		d->hist_net[0] = dev->last_residency_ns;
		return;
	}
	expired = dev->poll_time_limit && index >= 0 && index < drv->state_count &&
		  (drv->states[index].flags & CPUIDLE_FLAG_POLLING);
	dev->poll_time_limit = false;
	got_tick = nap_got_tick();
	fired = d->gt_armed && d->gt_fired;
	if (d->gt_armed) {
		hrtimer_try_to_cancel(&d->gt);
		d->gt_armed = false;
	}
	now = local_clock();
	/*
	 * The period goes on when it was the tick, the governor's timer or the
	 * end of POLL that woke the CPU, with nothing to run, short of the
	 * timer.
	 */
	final = need_resched() ||
		!((expired || fired || got_tick) &&
		  now + 5 * NSEC_PER_USEC < d->t_end);
	/*
	 * So does a wakeup with nothing to run and no device interrupt (an
	 * MWAIT exit for no reason, an IPI with nothing for this CPU), unless
	 * a timer now comes before the end.  It must not start a new period:
	 * after an exit with no interrupt the sleep length still counts from
	 * the idle entry before it (ts->idle_entrytime), so a period planned
	 * now would end too late by the time already slept, and its prewake
	 * would come after the timer it is for.  On Comet Lake-Y this lost
	 * ~1% of cyclictest's prewakes, each a full exit from C10 (~160 us).
	 *
	 * The next timer is the clock event's next expiry, only read: here
	 * interrupts are on, and tick_nohz_get_sleep_length() would take the
	 * timer base's lock as if they were off (a timer interrupt taking it
	 * again froze Zen 5 and Coffee Lake Refresh) and leave its result for the tick code
	 * to clear (WARN in tick_nohz_idle_exit()).  With the tick running,
	 * that expiry is the tick, which says nothing; a timer added since
	 * the period was planned would have come with something to run.
	 */
	if (final && !need_resched() && d->open && d->planned &&
	    nap_irqs() == d->dev0 && now + 5 * NSEC_PER_USEC < d->t_end) {
		s64 rem = ktime_to_ns(ktime_sub(nap_next_event(), ktime_get()));

		if (!nap_tick_stopped() ||
		    now + max_t(s64, rem, 0) + NAP_TIMER_SLACK_NS >= d->t_end) {
			final = false;
			d->n_spur++;
		}
	}
	if (fired && d->planned && d->t_gt && now >= d->t_gt)
		nap_lat_obs(d, dev, index, 1, now - d->t_gt, now);
	d->t_gt = 0;
	if (!final) {
		d->cont = true;
		d->sw_ref = current->nivcsw;
		return;
	}

	d->open = false;
	nap_pub(d, -1);
	x = now - d->ts_first;
	/*
	 * What ended it: a task woken from another CPU (the time it was asked
	 * for is the arrival), else a device interrupt, else the CPU's own
	 * timer when it was due, else something not modelled (an IPI with
	 * nothing to run, a timer of the governor or the tick at the end).
	 */
	w = READ_ONCE(d->waking_ts);
	WRITE_ONCE(d->waking_ts, 0);
	if (need_resched() && w >= d->ts_first && w <= now) {
		src = NAP_END_REMOTE;
		x = w - d->ts_first;
		kind = NAP_END_REMOTE;
	} else if (nap_irqs() != d->dev0) {
		src = NAP_END_IRQ;
		kind = NAP_END_IRQ;
	} else if (now + NAP_TIMER_SLACK_NS >= d->t_end) {
		kind = NAP_END_TIMER;
	} else {
		kind = NAP_END_OTHER;
	}
	if (d->planned && kind == NAP_END_REMOTE)
		nap_lat_obs(d, dev, index, 0, now - w, now);
	else if (d->planned && kind == NAP_END_TIMER && !fired && now >= d->t_end)
		nap_lat_obs(d, dev, index, 1, now - d->t_end, now);
	/*
	 * The delay after the exit, at the switch to the task (nap_switch()).
	 * A CPU that left a deeper state and polled met the wakeup awake: the
	 * interrupt runs before it leaves POLL, with the caches as cold, so
	 * its delay runs from the wakeup.
	 */
	if (d->planned && (kind == NAP_END_REMOTE || kind == NAP_END_TIMER)) {
		u64 due = kind == NAP_END_REMOTE ? w : d->t_end;
		bool polled = index >= 0 && index < drv->state_count &&
			      (drv->states[index].flags & CPUIDLE_FLAG_POLLING);

		d->a_k = d->k_deep;
		d->a_xb = nap_lat_tbin(d, now);
		d->a_exit = polled && d->k_deep && due <= now ? due : now;
		d->a_pending = true;
	}
	d->n_end[kind]++;
	d->n_period++;
	if (d->planned) {
		d->end.x_ns = x;
		d->end.src = src;
		d->have_end = true;
	}
	if (src >= 0) {
		u64 at = d->ts_first + x, l = d->last_arr[src];

		if (l && at > l) {
			s32 g = nap_log2_q10(max_t(u64, (at - l) / NSEC_PER_USEC, 1));

			d->ew_dv[src] += (abs(g - d->ew_lg[src]) - d->ew_dv[src]) / 8;
			d->ew_lg[src] += (g - d->ew_lg[src]) / 8;
		}
		d->last_arr[src] = at;
	}
	nap_hist(d, kind);
	d->prev_ns = now - d->ts_first;
	d->prev_kind = kind;
	d->pu_kind = kind <= NAP_END_TIMER ? kind : -1;
	d->hist_net[2] = d->hist_net[1];
	d->hist_net[1] = d->hist_net[0];
	d->hist_net[0] = d->prev_ns;
}

/* on the CPU itself */
static void nap_cls_read(void *unused)
{
	struct nap_cpu *d = nap_cpus[smp_processor_id()];

	d->cls_type = 0;
	if (boot_cpu_has(X86_FEATURE_HYBRID_CPU) && boot_cpu_data.cpuid_level >= 0x1a)
		d->cls_type = cpuid_eax(0x1a);
	else if (boot_cpu_data.extended_cpuid_level >= 0x80000026 &&
		 cpuid_eax(0x80000026) & BIT(30))	/* heterogeneous cores */
		d->cls_type = cpuid_ebx(0x80000026) & 0xff000000;
	d->cls_read = true;
}

static void nap_cls_assign(int cpu)
{
	struct nap_cpu *d = nap_cpus[cpu];
	u64 key = (u64)d->cls_type << 1 |
		  (d->cls_type && cpu_data(cpu).topo.llc_id != cpu_data(0).topo.llc_id);
	unsigned long flags;
	int k;

	spin_lock_irqsave(&nap_cls_lock, flags);
	for (k = 0; k < nap_ncls && nap_cls_key[k] != key; k++)
		;
	if (k == nap_ncls) {
		if (nap_ncls < NAP_LK)
			nap_cls_key[nap_ncls++] = key;
		else
			k = NAP_LK - 1;
	}
	cpumask_set_cpu(cpu, &nap_cls_mask[k]);
	spin_unlock_irqrestore(&nap_cls_lock, flags);
	WRITE_ONCE(d->cls, k);
	d->cls_set = true;
}

/* the classes of the CPUs online at load, in CPU order (CPU 0's is class 0) */
static void __init nap_cls_init(void)
{
	int cpu;

	cpus_read_lock();
	on_each_cpu(nap_cls_read, NULL, 1);
	for_each_online_cpu(cpu)
		if (nap_cpus[cpu]->cls_read)
			nap_cls_assign(cpu);
	cpus_read_unlock();
}

static int nap_enable(struct cpuidle_driver *drv, struct cpuidle_device *dev)
{
	struct nap_cpu *d = nap_cpus[dev->cpu];

	/* what was learned stays (hotplug, suspend, governor switch) */
	memset((char *)d + offsetof(struct nap_cpu, clear_from), 0,
	       sizeof(*d) - offsetof(struct nap_cpu, clear_from));
	if (!d->pu_q8[0] && !d->pu_q8[1] && !d->pu_q8[2]) {
		d->pu_q8[0] = 128;
		d->pu_q8[1] = 256;
		d->pu_q8[2] = 256;
	}
	if (!d->m.inited)
		d->m.seed = dev->cpu * 2654435761u + 1;
	d->pub = -1;
	d->brk0 = 1;
	d->pu_kind = -1;
	d->prev_kind = NAP_END_OTHER;
	/* a CPU first brought online after load */
	if (!d->cls_set) {
		if (!d->cls_read && !irqs_disabled() && cpu_online(dev->cpu))
			smp_call_function_single(dev->cpu, nap_cls_read, NULL, 1);
		if (d->cls_read)
			nap_cls_assign(dev->cpu);
	}
	if (!READ_ONCE(nap_lat_started)) {
		WRITE_ONCE(nap_lat_started, true);
		schedule_work(&nap_drv_work);
		schedule_delayed_work(&nap_lat_work, HZ);
	}
	return 0;
}

static void nap_disable(struct cpuidle_driver *drv, struct cpuidle_device *dev)
{
	struct nap_cpu *d = nap_cpus[dev->cpu];

	if (d->gt_armed) {
		hrtimer_cancel(&d->gt);
		d->gt_armed = false;
	}
	/* the sched_switch hook stays: no sample under another governor */
	d->a_pending = false;
	nap_pub(d, -1);
}

/* ================================================================
 * Hooks
 * ================================================================ */

#ifdef CONFIG_TRACEPOINTS
/* the switch away from the idle task: a user task waited, a kernel thread did not */
static void nap_switch(void *data, bool preempt, struct task_struct *prev,
		       struct task_struct *next, unsigned int prev_state)
{
	struct nap_cpu *d;

	if (!is_idle_task(prev) || is_idle_task(next))
		return;
	d = nap_cpus[raw_smp_processor_id()];
	if (!d)
		return;
	nap_pu(d, !(next->flags & PF_KTHREAD));
	/*
	 * A period that went on past a wakeup with nothing to run ends
	 * here: the CPU is no longer idle for the other CPUs' contexts.
	 */
	nap_drop(d);
	if (!(next->flags & PF_KTHREAD))
		WRITE_ONCE(d->uw_own, d->uw_own + 1);
	if (d->a_pending) {
		d->a_pending = false;
		nap_lat_add(d, d->a_k, 2, d->a_xb, (s64)(local_clock() - d->a_exit));
	}
}

/*
 * Another CPU wakes a task that last ran on a CPU in an idle period: the
 * time it asked is the arrival.  The CPU that runs the task is not chosen
 * yet; nap_migrate() moves the stamp if it is another.
 */
static void nap_waking(void *data, struct task_struct *p)
{
	int cpu = task_cpu(p), me = raw_smp_processor_id();
	struct nap_cpu *d, *w = nap_cpus[me];
	u64 now = local_clock();

	if (w) {
		w->wk_p = p;
		w->wk_ts = now;
	}
	if (cpu == me || !cpu_online(cpu))
		return;
	d = nap_cpus[cpu];
	if (d && READ_ONCE(d->open) && !READ_ONCE(d->waking_ts))
		WRITE_ONCE(d->waking_ts, now);
}

/*
 * The wakeup moves the task to dest (set_task_cpu() on the waking CPU,
 * still in try_to_wake_up(), the task TASK_WAKING): the arrival is at
 * dest, not at the CPU it last ran on.
 */
static void nap_migrate(void *data, struct task_struct *p, int dest)
{
	int me = raw_smp_processor_id();
	struct nap_cpu *w = nap_cpus[me], *s, *t;
	u64 ts;

	if (!w || w->wk_p != p || READ_ONCE(p->__state) != TASK_WAKING)
		return;
	w->wk_p = NULL;
	ts = w->wk_ts;
	s = nap_cpus[task_cpu(p)];
	if (s)
		cmpxchg(&s->waking_ts, ts, 0);
	if (dest == me || (unsigned int)dest >= nr_cpu_ids || !cpu_online(dest))
		return;
	t = nap_cpus[dest];
	if (t && READ_ONCE(t->open))
		cmpxchg(&t->waking_ts, 0, ts);
}

struct nap_tp {
	const char *name;
	struct tracepoint *tp;
};

static void nap_find_tp(struct tracepoint *tp, void *priv)
{
	struct nap_tp *t = priv;

	if (!strcmp(tp->name, t->name))
		t->tp = tp;
}

static struct tracepoint *nap_tp(const char *name)
{
	struct nap_tp t = { name, NULL };

	for_each_kernel_tracepoint(nap_find_tp, &t);
	return t.tp;
}

static void nap_hooks(void)
{
	struct tracepoint *tp = nap_tp("sched_switch");

	if (!tp || tracepoint_probe_register(tp, (void *)nap_switch, NULL))
		pr_warn("nap: no sched_switch: the user share of wakeups stays at its prior\n");
	tp = nap_tp("sched_waking");
	if (!tp || tracepoint_probe_register(tp, (void *)nap_waking, NULL))
		pr_warn("nap: no sched_waking: remote wakeups are not told apart\n");
	tp = nap_tp("sched_migrate_task");
	if (!tp || tracepoint_probe_register(tp, (void *)nap_migrate, NULL))
		pr_warn("nap: no sched_migrate_task: a wakeup that moves its task is timed at the CPU it left\n");
}
#else
static void nap_hooks(void)
{
	pr_warn("nap: no tracepoints: remote wakeups are not told apart\n");
}
#endif

/* ================================================================
 * sysfs  (/sys/devices/system/cpu/nap/)
 * ================================================================ */

static ssize_t version_show(struct kobject *kobj, struct kobj_attribute *attr,
			    char *buf)
{
	return sysfs_emit(buf, "%s\n", CPUIDLE_NAP_VERSION);
}

static ssize_t simd_show(struct kobject *kobj, struct kobj_attribute *attr,
			 char *buf)
{
	return sysfs_emit(buf, "%s\n", READ_ONCE(nap_ops)->name);
}

static ssize_t max_simd_show(struct kobject *kobj, struct kobj_attribute *attr,
			     char *buf)
{
	return sysfs_emit(buf, "%s\n", nap_isa_name[nap_isa_req]);
}

static ssize_t max_simd_store(struct kobject *kobj, struct kobj_attribute *attr,
			      const char *buf, size_t count)
{
	int i;

	for (i = 0; i < NAP_ISA_MAX; i++)
		if (sysfs_streq(buf, nap_isa_name[i])) {
			WRITE_ONCE(nap_isa_req, i);
			nap_apply_isa();
			return count;
		}
	return -EINVAL;
}

static ssize_t stats_show(struct kobject *kobj, struct kobj_attribute *attr,
			  char *buf)
{
	u64 per = 0, quick = 0, abort = 0, pl[NAP_NPLAN] = { }, en[4] = { };
	u64 ctx[NAP_NCTX] = { }, pre = 0, pro = 0, ref = 0, stop = 0, spur = 0, nofpu = 0;
	s64 llr = 0, lln = 0;
	int cpu, i, n = 0, len = 0;

	for_each_online_cpu(cpu) {
		struct nap_cpu *d = nap_cpus[cpu];

		per += d->n_period;
		quick += d->n_quick;
		abort += d->n_abort;
		for (i = 0; i < NAP_NPLAN; i++)
			pl[i] += d->n_plan[i];
		for (i = 0; i < 4; i++)
			en[i] += d->n_end[i];
		for (i = 0; i < NAP_NCTX; i++)
			ctx[i] += d->n_ctx[i];
		pre += d->n_prewake;
		pro += d->n_promote;
		ref += d->n_refresh;
		stop += d->n_stop;
		spur += d->n_spur;
		nofpu += d->n_nofpu;
		if (d->m.n_learn > 256) {
			llr += d->m.ll_ren_m;
			lln += d->m.ll_nn_m;
			n++;
		}
	}
	len += sysfs_emit_at(buf, len, "periods %llu quick %llu aborted %llu no_fpu %llu\n",
			     per, quick, abort, nofpu);
	len += sysfs_emit_at(buf, len, "ends irq %llu remote %llu timer %llu other %llu\n",
			     en[0], en[1], en[2], en[3]);
	len += sysfs_emit_at(buf, len, "context own %llu core %llu package %llu",
			     ctx[0], ctx[1], ctx[2]);
	len += sysfs_emit_at(buf, len, "\nplan");
	for (i = 0; i < NAP_NPLAN; i++)
		len += sysfs_emit_at(buf, len, " %llu", pl[i]);
	len += sysfs_emit_at(buf, len, "\nprewake %llu promote %llu refresh %llu tick_stop %llu spurious %llu\n",
			     pre, pro, ref, stop, spur);
	if (n)
		len += sysfs_emit_at(buf, len, "loglik_milli renewal %lld nn %lld (mean of %d CPUs)\n",
				     div_s64(llr, n), div_s64(lln, n), n);
	return len;
}

#define NAP_UINT_ATTR(name, var, lo, hi)					\
static ssize_t name##_show(struct kobject *k, struct kobj_attribute *a,	\
			   char *buf)						\
{ return sysfs_emit(buf, "%u\n", READ_ONCE(var)); }			\
static ssize_t name##_store(struct kobject *k, struct kobj_attribute *a,	\
			    const char *buf, size_t count)			\
{									\
	unsigned int v;							\
	if (kstrtouint(buf, 0, &v) || v < (lo) || v > (hi))		\
		return -EINVAL;						\
	WRITE_ONCE(var, v);						\
	return count;							\
}									\
static struct kobj_attribute name##_attr = __ATTR_RW(name)

#define NAP_BOOL_ATTR(name, var)						\
static ssize_t name##_show(struct kobject *k, struct kobj_attribute *a,	\
			   char *buf)						\
{ return sysfs_emit(buf, "%d\n", READ_ONCE(var)); }			\
static ssize_t name##_store(struct kobject *k, struct kobj_attribute *a,	\
			    const char *buf, size_t count)			\
{									\
	bool v;								\
	if (kstrtobool(buf, &v))					\
		return -EINVAL;						\
	WRITE_ONCE(var, v);						\
	return count;							\
}									\
static struct kobj_attribute name##_attr = __ATTR_RW(name)

/*
 * Power profile: "performance" weighs latency at nap_rho_perf_milli,
 * "balanced" at nap_rho_bal_milli, "powersave" at nap_rho_save_milli;
 * "auto" (the default) takes performance on mains power and powersave on
 * battery, and follows the power supplies as they change.  A machine with no power supply class
 * device (a desktop, a virtual machine) counts as on mains.  The price is
 * read at every selection: a change takes effect at once, the tables stay.
 */
enum { NAP_PROF_AUTO, NAP_PROF_PERF, NAP_PROF_BAL, NAP_PROF_SAVE, NAP_PROF_MAX };
static const char * const nap_prof_name[NAP_PROF_MAX] = {
	"auto", "performance", "balanced", "powersave"
};
static unsigned int *const nap_prof_lambda[NAP_PROF_MAX] = {
	[NAP_PROF_PERF] = &nap_rho_perf_milli,
	[NAP_PROF_BAL] = &nap_rho_bal_milli,
	[NAP_PROF_SAVE] = &nap_rho_save_milli,
};
static int nap_prof = NAP_PROF_AUTO;
static int nap_prof_active = NAP_PROF_PERF;
static DEFINE_MUTEX(nap_prof_lock);

static bool nap_on_mains(void)
{
#if IS_REACHABLE(CONFIG_POWER_SUPPLY)
	/* 0: only batteries supply the system; an error counts as mains */
	return power_supply_is_system_supplied() != 0;
#else
	return true;
#endif
}

static void nap_prof_apply(void)
{
	int p;

	mutex_lock(&nap_prof_lock);
	p = READ_ONCE(nap_prof);
	if (p == NAP_PROF_AUTO)
		p = nap_on_mains() ? NAP_PROF_PERF : NAP_PROF_SAVE;
	WRITE_ONCE(nap_prof_active, p);
	WRITE_ONCE(nap_rho_milli, READ_ONCE(*nap_prof_lambda[p]));
	mutex_unlock(&nap_prof_lock);
}

static void nap_prof_work_fn(struct work_struct *w)
{
	nap_prof_apply();
}
static DECLARE_WORK(nap_prof_work, nap_prof_work_fn);

/*
 * A supply changed (plugged, unplugged, registered).  The chain is atomic
 * in older kernels and the supply's own work holds it: read the supplies
 * later, from a work item.
 */
static int nap_psy_event(struct notifier_block *nb, unsigned long ev, void *data)
{
	if (READ_ONCE(nap_prof) == NAP_PROF_AUTO)
		schedule_work(&nap_prof_work);
	return NOTIFY_OK;
}
static struct notifier_block nap_psy_nb = { .notifier_call = nap_psy_event };

static ssize_t power_profile_show(struct kobject *k, struct kobj_attribute *a,
				  char *buf)
{
	return sysfs_emit(buf, "%s\n", nap_prof_name[READ_ONCE(nap_prof)]);
}

static ssize_t power_profile_store(struct kobject *k, struct kobj_attribute *a,
				   const char *buf, size_t count)
{
	int i;

	for (i = 0; i < NAP_PROF_MAX; i++)
		if (sysfs_streq(buf, nap_prof_name[i])) {
			WRITE_ONCE(nap_prof, i);
			nap_prof_apply();
			return count;
		}
	return -EINVAL;
}
static struct kobj_attribute power_profile_attr = __ATTR_RW(power_profile);

static ssize_t power_profile_active_show(struct kobject *k, struct kobj_attribute *a,
					 char *buf)
{
	return sysfs_emit(buf, "%s\n", nap_prof_name[READ_ONCE(nap_prof_active)]);
}
static struct kobj_attribute power_profile_active_attr = __ATTR_RO(power_profile_active);

#define NAP_LAMBDA_ATTR(name, var)						\
static ssize_t name##_show(struct kobject *k, struct kobj_attribute *a,	\
			   char *buf)						\
{ return sysfs_emit(buf, "%u\n", READ_ONCE(var)); }			\
static ssize_t name##_store(struct kobject *k, struct kobj_attribute *a,	\
			    const char *buf, size_t count)			\
{									\
	unsigned int v;							\
	if (kstrtouint(buf, 0, &v) || v > 10000000)			\
		return -EINVAL;						\
	WRITE_ONCE(var, v);						\
	nap_prof_apply();						\
	return count;							\
}									\
static struct kobj_attribute name##_attr = __ATTR_RW(name)

NAP_LAMBDA_ATTR(latency_weight_performance_milli, nap_rho_perf_milli);
NAP_LAMBDA_ATTR(latency_weight_balanced_milli, nap_rho_bal_milli);
NAP_LAMBDA_ATTR(latency_weight_powersave_milli, nap_rho_save_milli);

/* the weight in use, set by the power profile */
static ssize_t latency_weight_milli_show(struct kobject *k, struct kobj_attribute *a,
					 char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(nap_rho_milli));
}
static struct kobj_attribute latency_weight_milli_attr = __ATTR_RO(latency_weight_milli);

NAP_UINT_ATTR(learning_rate_micro, nap_lr_micro, 0, 1000000);
NAP_UINT_ATTR(plan_mask, nap_plan_mask, 1, (1u << NAP_NPLAN) - 1);
NAP_BOOL_ATTR(learn, nap_learn);
NAP_BOOL_ATTR(prewake, nap_prewake_on);
NAP_BOOL_ATTR(learn_latency, nap_learn_lat);
static struct kobj_attribute version_attr = __ATTR_RO(version);
static struct kobj_attribute simd_attr = __ATTR_RO(simd);
static struct kobj_attribute max_simd_attr = __ATTR_RW(max_simd);
static struct kobj_attribute stats_attr = __ATTR_RO(stats);

/* "correction": nn | linear | none; each keeps what it learned */
static ssize_t correction_show(struct kobject *k, struct kobj_attribute *a,
			       char *buf)
{
	return sysfs_emit(buf, "%s\n", nap_corr_name[READ_ONCE(nap_corr)]);
}

static ssize_t correction_store(struct kobject *k, struct kobj_attribute *a,
				const char *buf, size_t count)
{
	int i;

	for (i = 0; i < NAP_CORR_MAX; i++)
		if (sysfs_streq(buf, nap_corr_name[i])) {
			WRITE_ONCE(nap_corr, i);
			return count;
		}
	return -EINVAL;
}
static struct kobj_attribute correction_attr = __ATTR_RW(correction);

/*
 * "structure": what the base tables are made for: the driver states, the
 * breakpoints and the plans (as driver state indices);
 * the classes of core, and which tables each has.
 */
static ssize_t structure_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	const struct nap_tables *t;
	int i, len = 0;

	mutex_lock(&nap_tab_lock);
	t = nap_tab_base[0];
	if (!t) {
		mutex_unlock(&nap_tab_lock);
		return sysfs_emit(buf, "no tables yet\n");
	}
	len += sysfs_emit_at(buf, len, "states %u, breakpoints", t->nst);
	for (i = 0; i < t->nbrk; i++)
		len += sysfs_emit_at(buf, len, " %u", t->brk[i]);
	len += sysfs_emit_at(buf, len, "\nplans:");
	for (i = 0; i < t->nplan; i++) {
		const struct nap_plan *p = &t->plan[i];

		len += sysfs_emit_at(buf, len, " %d:%u", i, p->k1);
		if (p->p_us != NAP_NOPROMO)
			len += sysfs_emit_at(buf, len, "->%u@%uus", p->k2, p->p_us);
		if (p->r_us)
			len += sysfs_emit_at(buf, len, "/r%uus", p->r_us);
	}
	len += sysfs_emit_at(buf, len, "\n");
	/* the key a table for one class names (struct nap_tables cls_key) */
	for (i = 0; i < READ_ONCE(nap_ncls); i++)
		len += sysfs_emit_at(buf, len, "class %d: key %llx, cpus %*pbl, tables %s\n",
				     i, nap_cls_key[i], cpumask_pr_args(&nap_cls_mask[i]),
				     nap_tab_base[i] == &nap_tab_drv ? "from the driver" :
				     nap_tab_base[i]->cls ? "its own" : "for every class");
	mutex_unlock(&nap_tab_lock);
	return len;
}
static struct kobj_attribute structure_attr = __ATTR_RO(structure);

/*
 * "tables": the planner's tables as struct nap_tables (gen_tables8.py --bin),
 * one or more written whole, one after the other; read back: each class's
 * base with what it learned, marked for that class.
 */
static u8 *nap_tab_stage;

static bool nap_tab_ok(const struct nap_tables *t)
{
	/* every float from E[] to lam_unit, the padding included */
	const u32 *v = (const u32 *)t->E;
	size_t i, n = ((const u8 *)(&t->lam_unit + 1) - (const u8 *)t->E) / 4;
	u32 unit;
	int p;

	/* lam_unit > 0, read as bits: no FPU here */
	memcpy(&unit, &t->lam_unit, sizeof(unit));
	if (!unit || (unit >> 31))
		return false;

	if (t->magic != NAP_TAB_MAGIC || t->size != NAP_TAB_BYTES)
		return false;
	if (t->nst < 2 || t->nst > CPUIDLE_STATE_MAX || !t->nplan || t->nplan > NAP_NPLAN ||
	    !t->nbrk || t->nbrk > NAP_NBRK ||
	    t->cls > NAP_LK)
		return false;
	for (p = 0; p < t->nbrk; p++)
		if (!t->brk[p] || t->brk[p] >= t->nst || (p && t->brk[p] <= t->brk[p - 1]))
			return false;
	for (p = 0; p < t->nplan; p++)
		if (t->plan[p].k1 >= t->nst || t->plan[p].k2 >= t->nst ||
		    (t->plan[p].r_us && t->plan[p].r_us < 100))
			return false;
	for (i = 0; i < n; i++)		/* no inf, no nan */
		if (((v[i] >> 23) & 255) == 255)
			return false;
	return true;
}

/*
 * Make live the tables of class k.  The tables replaced are freed unless
 * they are the base or built in.  Under nap_tab_lock.
 */
static void nap_tab_live(int k, const struct nap_tables *live)
{
	const struct nap_tables *old;

	old = rcu_dereference_protected(nap_tab[k], lockdep_is_held(&nap_tab_lock));
	rcu_assign_pointer(nap_tab[k], live);
	synchronize_rcu();
	if (old != live && old != &nap_tab_drv && old != nap_tab_base[k])
		kfree(old);
}

/*
 * Make base the calibration class k's learned latencies are applied to, and
 * live for the class until they are applied again.  Under nap_tab_lock.
 */
static void nap_tab_rebase(int k, const struct nap_tables *base)
{
	const struct nap_tables *old, *old_base = nap_tab_base[k];

	old = rcu_dereference_protected(nap_tab[k], lockdep_is_held(&nap_tab_lock));
	rcu_assign_pointer(nap_tab[k], base);
	nap_tab_base[k] = base;
	synchronize_rcu();
	if (old != &nap_tab_drv && old != base && old != old_base)
		kfree(old);
	if (old_base != base && old_base != &nap_tab_drv)
		kfree(old_base);
	/* apply what was learned to the new base at the next round */
	if (nap_lc_samples[k]) {
		nap_lc_used[k] = nap_lc_samples[k] - 64;
		nap_lc_force[k] = true;
	}
}

/*
 * The tables of every class from the driver's states, once the driver is
 * there (the first CPU enabled), unless a calibration came first.
 */
static void nap_drv_fn(struct work_struct *w)
{
	struct cpuidle_driver *drv = cpuidle_get_driver();
	struct nap_drvst st[NAP_LS];
	int k, n;

	/* Keep scheduler tracepoints off until NAP is first enabled. */
	nap_hooks();

	if (!drv)
		return;
	n = min_t(int, drv->state_count, NAP_LS);
	for (k = 0; k < n; k++) {
		st[k].lat_us = drv->states[k].exit_latency;
		st[k].res_us = drv->states[k].target_residency;
	}
	mutex_lock(&nap_tab_lock);
	if (!nap_tab_base[0]) {
		kernel_fpu_begin();
		nap_tab_driver(&nap_tab_drv, st, n);
		kernel_fpu_end();
		for (k = 0; k < NAP_LK; k++)
			nap_tab_rebase(k, &nap_tab_drv);
	}
	mutex_unlock(&nap_tab_lock);
}

/* whether a and b have the same states, breakpoints and plans */
static bool nap_tab_same(const struct nap_tables *a, const struct nap_tables *b)
{
	size_t o = offsetof(struct nap_tables, st_lat);

	return !memcmp((const u8 *)a + o, (const u8 *)b + o,
		       offsetof(struct nap_tables, cls) - o) &&
	       !memcmp(a->brk, b->brk, sizeof(a->brk)) &&
	       !memcmp(a->plan, b->plan, sizeof(a->plan));
}

/*
 * Whether t is for this machine's driver: its number of states, and the
 * exit latency of each state it names (0: not named).
 */
static bool nap_tab_fits(const struct nap_tables *t)
{
	struct cpuidle_driver *drv = cpuidle_get_driver();
	int k;

	if (!drv || t->nst != drv->state_count)
		return false;
	for (k = 0; k < t->nst; k++)
		if (t->st_lat[k] && t->st_lat[k] != drv->states[k].exit_latency)
			return false;
	return true;
}

/*
 * Take a calibration written through "tables" (checked by nap_tab_ok()):
 * for every class, or for the one it names, whose key it must hold and
 * whose structure must be that of the tables in use.  Under nap_tab_lock.
 */
static int nap_tab_load(struct nap_tables *t)
{
	struct nap_tables *c[NAP_LK] = { t };
	int k;

	if (!nap_tab_fits(t))
		return -ENODEV;
	if (t->cls) {
		k = t->cls - 1;
		if (k >= READ_ONCE(nap_ncls) || t->cls_key != nap_cls_key[k] ||
		    !nap_tab_base[0] || !nap_tab_same(t, nap_tab_base[0]))
			return -EINVAL;
		nap_tab_rebase(k, t);
		return 0;
	}
	/* a copy each: a class's tables are freed when they are replaced */
	for (k = 1; k < NAP_LK; k++) {
		c[k] = kmemdup(t, sizeof(*t), GFP_KERNEL);
		if (!c[k]) {
			while (--k)
				kfree(c[k]);
			return -ENOMEM;
		}
	}
	for (k = 0; k < NAP_LK; k++)
		nap_tab_rebase(k, c[k]);
	return 0;
}

/* an online CPU of class k, -1 if none */
static int nap_cls_cpu(int k)
{
	int cpu;

	for_each_online_cpu(cpu)
		if (nap_cpus[cpu]->cls_set && READ_ONCE(nap_cpus[cpu]->cls) == k)
			return cpu;
	return -1;
}

/*
 * What each slot of lc lends to the tables, with its standard error.
 *
 * Along a state's row of stays: the mean of the cells within 8 bins,
 * each weighted by its samples and halved per bin away, when they hold
 * NAP_LC_MIN samples so weighted.  A cell that fills enters with the few
 * samples it has, so what a slot lends moves smoothly as learning goes
 * on: lending the nearest cell whole switched at once to a mean of 4
 * samples, and the tables were rebuilt every few seconds while idle.
 * The standard error: each cell's mean has 5/4 dv / sqrt(n).
 *
 * Where the row has too little: the nearest cell of NAP_LC_MIN samples,
 * a state away counting as 4 bins, any distance (on a tie the shallower
 * state, then the shorter stay).  POLL is the software path only: it
 * lends only to POLL.  Integer work, kept out of the FPU section (which
 * disables preemption); about 1e5 steps.
 */
static struct nap_latnear nap_near;
#define NAP_LC_MIN	4	/* samples a slot needs to lend */
#define NAP_LC_SPAN	8	/* bins of a row's mean, either way */

static void nap_lat_near(const struct nap_latcells *lc, struct nap_latnear *nr)
{
	static s8 rd[NAP_LS][NAP_XB];	/* bins to the row's nearest, -1 none */
	static s32 rv[NAP_LS][NAP_XB], rdv[NAP_LS][NAP_XB], rse[NAP_LS][NAP_XB];
	static u16 cn[NAP_LS][NAP_XB];
	static u32 cv[NAP_LS][NAP_XB], cd[NAP_LS][NAP_XB];
	int c, m, s, ss, x, j, d;

	for (c = 0; c < NAP_LC; c++)
		for (m = 0; m < NAP_LM; m++) {
			for (ss = 0; ss < NAP_LS; ss++)
				for (x = 0; x < NAP_XB; x++) {
					cn[ss][x] = READ_ONCE(lc->n[ss][c][m][x]);
					cv[ss][x] = READ_ONCE(lc->ns[ss][c][m][x]);
					cd[ss][x] = READ_ONCE(lc->dv[ss][c][m][x]);
				}
			for (ss = 0; ss < NAP_LS; ss++)
				for (x = 0; x < NAP_XB; x++) {
					/* weights n << (8 - bins away): up to 2^13 */
					u64 sw = 0, swv = 0, swd = 0, sq = 0;

					int lo = max(x - NAP_LC_SPAN, 0);
					int hi = min(x + NAP_LC_SPAN, NAP_XB - 1);
					u32 pdv;

					rd[ss][x] = -1;
					for (d = lo; d <= hi; d++) {
						u32 n = cn[ss][d], w;

						if (!n)
							continue;
						w = n << (NAP_LC_SPAN - abs(d - x));
						sw += w;
						swv += (u64)w * cv[ss][d];
						swd += (u64)w * cd[ss][d];
					}
					if (sw < NAP_LC_MIN << NAP_LC_SPAN)
						goto nearest;
					/*
					 * A cell of fewer than 8 samples knows its scatter
					 * poorly (one sample: none): take the row's then
					 */
					pdv = (u32)div64_u64(swd, sw);
					for (d = lo; d <= hi; d++) {
						u32 n = cn[ss][d], w, su;

						if (!n)
							continue;
						w = n << (NAP_LC_SPAN - abs(d - x));
						su = n < 8 ? max(cd[ss][d], pdv) : cd[ss][d];
						/* 5/4 dv in 100 ns: (w^2 / n) su^2 < 2^53 */
						su = min(su * 5 / 4 / 100, 65535u);
						sq += (u64)w * (w / n) * su * su;
					}
					rd[ss][x] = 0;
					rv[ss][x] = (s32)div64_u64(swv, sw);
					rdv[ss][x] = (s32)pdv;
					rse[ss][x] = (s32)div64_u64((u64)int_sqrt64(sq) * 100, sw);
					continue;
nearest:
					for (j = 0; j <= NAP_LC_SPAN; j++) {
						d = x - j;
						if (d >= 0 && cn[ss][d] >= NAP_LC_MIN)
							break;
						d = x + j;
						if (d < NAP_XB && cn[ss][d] >= NAP_LC_MIN)
							break;
					}
					if (j <= NAP_LC_SPAN) {
						rd[ss][x] = j;
						rv[ss][x] = (s32)cv[ss][d];
						rdv[ss][x] = (s32)cd[ss][d];
						rse[ss][x] = (s32)(cd[ss][d] * 5 / 4 /
								   int_sqrt(cn[ss][d]));
					}
				}
			for (s = 0; s < NAP_LS; s++)
				for (x = 0; x < NAP_XB; x++) {
					int best = -1, bdv = 0, bse = 0, bd = INT_MAX;

					for (ss = s ? 1 : 0; ss < (s ? NAP_LS : 1); ss++) {
						if (rd[ss][x] < 0)
							continue;
						d = rd[ss][x] + 4 * abs(ss - s);
						if (d < bd) {
							bd = d;
							best = rv[ss][x];
							bdv = rdv[ss][x];
							bse = rse[ss][x];
						}
					}
					nr->ns[s][c][m][x] = best;
					nr->dv[s][c][m][x] = bdv;
					nr->se[s][c][m][x] = bse;
				}
			cond_resched();
		}
	/*
	 * The warm path after the exit: own cells of POLL and the first state
	 * (the others lend from deeper, colder states), weighted by samples
	 */
	{
		u64 sum = 0, cnt = 0;

		for (s = 0; s < 2; s++)
			for (c = 0; c < NAP_LC; c++)
				for (x = 0; x < NAP_XB; x++) {
					u16 n = READ_ONCE(lc->n[s][c][2][x]);

					if (n < NAP_LC_MIN)
						continue;
					sum += (u64)READ_ONCE(lc->ns[s][c][2][x]) * n;
					cnt += n;
				}
		nr->a_base = cnt ? (s32)div64_u64(sum, cnt) : -1;
	}
}

/*
 * Whether the tables of class k are out of date: a slot the last build
 * looked up lends a delay now where it lent none (the calibration stood
 * in), or lends one that differs from the one built in by more than 1/4
 * and 5 us and by more than 4 standard errors of the difference
 * (nap_lat_near()).  Only what the tables use counts, so a cell that
 * fills where its neighbours lent about the same delay changes nothing,
 * and noise does not build.
 */
static bool nap_lat_stale(int k, const struct nap_latnear *nr)
{
	const s32 *ns = &nr->ns[0][0][0][0], *se = &nr->se[0][0][0][0];
	const s32 *was = nap_lc_lent[k], *wse = nap_lc_lentse[k];
	s32 ab = nap_lc_abase[k];
	int i;

	for (i = 0; i < NAP_LSLOTS; i++) {
		s32 u = was[i], v = ns[i];
		s64 d;

		if (!nap_lc_look[k][i] || v < 0)
			continue;
		d = abs(v - u);
		if (u < 0 || (d > max(u / 4, 5000) &&
			      d * d > 16 * ((s64)se[i] * se[i] + (s64)wse[i] * wse[i]))) {
			nap_lc_why[k][0] = i;
			nap_lc_why[k][1] = u;
			nap_lc_why[k][2] = v;
			nap_lc_why[k][3] = se[i];
			return true;
		}
	}
	/* the warm path after the exit, a mean of many cells */
	if (nr->a_base >= 0 &&
	    (ab < 0 || abs(nr->a_base - ab) > max(ab / 4, 5000))) {
		nap_lc_why[k][0] = -1;
		nap_lc_why[k][1] = ab;
		nap_lc_why[k][2] = nr->a_base;
		nap_lc_why[k][3] = 0;
		return true;
	}
	return false;
}

/*
 * Every second, once 64 new samples are in: rebuild X, TX and TA of each
 * class from its learned latencies when they are out of date
 * (nap_lat_stale()).
 */
static void nap_lat_work_fn(struct work_struct *w)
{
	int k;

	if (!READ_ONCE(nap_learn_lat) || !may_use_simd())
		goto out;
	for (k = 0; k < NAP_LK; k++) {
		unsigned int s = READ_ONCE(nap_lc_samples[k]);
		struct nap_tables *t;

		if (s - nap_lc_used[k] < 64 || nap_cls_cpu(k) < 0)
			continue;
		nap_lc_used[k] = s;
		nap_lat_near(&nap_lc[k], &nap_near);
		if (!nap_lc_force[k] && nap_lc_builds[k] && !nap_lat_stale(k, &nap_near))
			continue;
		t = kmalloc(sizeof(*t), GFP_KERNEL);
		if (!t)
			break;
		memset(nap_lc_look[k], 0, sizeof(nap_lc_look[k]));
		mutex_lock(&nap_tab_lock);
		if (!nap_tab_base[k]) {
			mutex_unlock(&nap_tab_lock);
			kfree(t);
			break;
		}
		/* under the lock: a base loaded after this build forces the next one */
		nap_lc_force[k] = false;
		memcpy(t, nap_tab_base[k], sizeof(*t));
		kernel_fpu_begin();
		nap_lc_changed[k] = nap_lat_tables(&nap_near, nap_tab_base[k], t, nap_lc_look[k]);
		kernel_fpu_end();
		nap_tab_live(k, t);
		mutex_unlock(&nap_tab_lock);
		memcpy(nap_lc_lent[k], nap_near.ns, sizeof(nap_lc_lent[k]));
		memcpy(nap_lc_lentse[k], nap_near.se, sizeof(nap_lc_lentse[k]));
		nap_lc_abase[k] = nap_near.a_base;
		nap_lc_builds[k]++;
	}
out:
	schedule_delayed_work(&nap_lat_work, HZ);
}


/* 6.16 made the bin_attribute pointers const throughout sysfs */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
#define NAP_BIN_CONST const
#else
#define NAP_BIN_CONST
#endif

/*
 * "latency": the learned exit delays (us) per class of core, state, context
 * and mode, by stay.  Up to NAP_LS * NAP_LC * NAP_LM rows per class: more
 * than a sysfs page, so a binary file of text.  A read from offset 0
 * renders it; the rest of that read serves the same text.
 */
#define NAP_LAT_ROW	128	/* "s c m n:" and 10 delays, at most */
#define NAP_LAT_TEXT	(NAP_LK * (384 + NAP_LS * NAP_LC * NAP_LM * NAP_LAT_ROW) + 64)
static DEFINE_MUTEX(nap_lat_text_lock);
static char *nap_lat_text;
static size_t nap_lat_text_len;

static size_t nap_lat_render(char *buf, size_t size)
{
	int q, s, c, m, b, len = 0, ncls = READ_ONCE(nap_ncls);

#define EMIT(...) (len += scnprintf(buf + len, size - len, __VA_ARGS__))

	EMIT("state ctx mode n: delay at stays 16 32 64 .. 8192 us\n");
	for (q = 0; q < ncls; q++) {
		const struct nap_latcells *lc = &nap_lc[q];

		EMIT("class %d: core type %08x, %s last-level cache, cpus %*pbl; samples %u, table entries from them %d, rebuilds %u",
		     q, (u32)(nap_cls_key[q] >> 1),
		     nap_cls_key[q] & 1 ? "own" : "CPU 0's",
		     cpumask_pr_args(&nap_cls_mask[q]),
		     READ_ONCE(nap_lc_samples[q]), READ_ONCE(nap_lc_changed[q]),
		     READ_ONCE(nap_lc_builds[q]));
		if (nap_lc_why[q][0] < 0)
			EMIT(" (last: warm path %d -> %d ns)\n",
			     nap_lc_why[q][1], nap_lc_why[q][2]);
		else
			EMIT(" (last: state %d ctx %d mode %c bin %d, %d -> %d ns, standard error %d)\n",
			     nap_lc_why[q][0] / (NAP_LC * NAP_LM * NAP_XB),
			     nap_lc_why[q][0] / (NAP_LM * NAP_XB) % NAP_LC,
			     "ITA"[nap_lc_why[q][0] / NAP_XB % NAP_LM],
			     nap_lc_why[q][0] % NAP_XB,
			     nap_lc_why[q][1], nap_lc_why[q][2], nap_lc_why[q][3]);
		for (s = 0; s < NAP_LS; s++)
			for (c = 0; c < NAP_LC; c++)
				for (m = 0; m < NAP_LM; m++) {
					u32 n = 0;

					for (b = 0; b < NAP_XB; b++)
						n += READ_ONCE(lc->n[s][c][m][b]);
					if (!n)
						continue;
					EMIT("%d %d %c %u:", s, c, "ITA"[m], n);
					for (b = 0; b < NAP_XB; b += 4)
						if (READ_ONCE(lc->n[s][c][m][b]))
							EMIT(" %u", READ_ONCE(lc->ns[s][c][m][b]) / 1000);
						else
							EMIT(" -");
					EMIT("\n");
				}
	}
#undef EMIT
	return len;
}

static ssize_t latency_read(struct file *f, struct kobject *kobj,
			    NAP_BIN_CONST struct bin_attribute *a, char *buf,
			    loff_t off, size_t count)
{
	ssize_t n = 0;

	mutex_lock(&nap_lat_text_lock);
	if (!off) {
		if (!nap_lat_text)
			nap_lat_text = kvmalloc(NAP_LAT_TEXT, GFP_KERNEL);
		nap_lat_text_len = nap_lat_text ?
			nap_lat_render(nap_lat_text, NAP_LAT_TEXT) : 0;
	}
	if (!nap_lat_text) {
		n = -ENOMEM;
	} else if (off < nap_lat_text_len) {
		n = min_t(size_t, count, nap_lat_text_len - off);
		memcpy(buf, nap_lat_text + off, n);
	}
	mutex_unlock(&nap_lat_text_lock);
	return n;
}

static ssize_t tables_read(struct file *f, struct kobject *kobj,
			   NAP_BIN_CONST struct bin_attribute *a, char *buf,
			   loff_t off, size_t count)
{
	const size_t ho = offsetof(struct nap_tables, plan);
	size_t done = 0, end = (size_t)READ_ONCE(nap_ncls) * NAP_TAB_BYTES;

	mutex_lock(&nap_tab_lock);
	if (!nap_tab_base[0])
		end = 0;
	while (done < count && off + done < end) {
		int k = (off + done) / NAP_TAB_BYTES;
		size_t o = (off + done) % NAP_TAB_BYTES;
		size_t n = min(count - done, (size_t)NAP_TAB_BYTES - o);
		const struct nap_tables *t =
			rcu_dereference_protected(nap_tab[k], lockdep_is_held(&nap_tab_lock));

		memcpy(buf + done, (const u8 *)t + o, n);
		/* marked for its class, the header patched where it was read */
		if (o < ho) {
			u8 h[offsetof(struct nap_tables, plan)];
			u64 key = nap_cls_key[k];

			memcpy(h, t, ho);
			memcpy(h + offsetof(struct nap_tables, cls_key), &key, sizeof(key));
			h[offsetof(struct nap_tables, cls)] = k + 1;
			memcpy(buf + done, h + o, min(n, ho - o));
		}
		done += n;
	}
	mutex_unlock(&nap_tab_lock);
	return done;
}

static ssize_t tables_write(struct file *f, struct kobject *kobj,
			    NAP_BIN_CONST struct bin_attribute *a, char *buf,
			    loff_t off, size_t count)
{
	size_t done = 0;
	ssize_t ret = count;

	if (off + count > NAP_LK * NAP_TAB_BYTES)
		return -EFBIG;
	mutex_lock(&nap_tab_lock);
	while (done < count) {
		size_t o = (off + done) % NAP_TAB_BYTES;
		size_t n = min(count - done, (size_t)NAP_TAB_BYTES - o);
		struct nap_tables *t;
		int err;

		if (!o) {
			kfree(nap_tab_stage);
			nap_tab_stage = kzalloc(sizeof(*t), GFP_KERNEL);
		}
		if (!nap_tab_stage) {
			ret = o ? -EINVAL : -ENOMEM;
			break;
		}
		memcpy(nap_tab_stage + o, buf + done, n);
		done += n;
		if (o + n < NAP_TAB_BYTES)
			continue;
		t = (struct nap_tables *)nap_tab_stage;
		nap_tab_stage = NULL;
		/* a loaded calibration replaces the base; what was learned is applied to it */
		err = nap_tab_ok(t) ? nap_tab_load(t) : -EINVAL;
		if (err) {
			kfree(t);
			ret = err;
			break;
		}
	}
	mutex_unlock(&nap_tab_lock);
	return ret;
}

static NAP_BIN_CONST struct bin_attribute bin_attr_tables =
	__BIN_ATTR(tables, 0600, tables_read, tables_write, NAP_LK * NAP_TAB_BYTES);
static NAP_BIN_CONST struct bin_attribute bin_attr_latency =
	__BIN_ATTR(latency, 0444, latency_read, NULL, 0);

static struct attribute *nap_attrs[] = {
	&version_attr.attr,
	&simd_attr.attr,
	&max_simd_attr.attr,
	&stats_attr.attr,
	&power_profile_attr.attr,
	&power_profile_active_attr.attr,
	&latency_weight_performance_milli_attr.attr,
	&latency_weight_balanced_milli_attr.attr,
	&latency_weight_powersave_milli_attr.attr,
	&latency_weight_milli_attr.attr,
	&learning_rate_micro_attr.attr,
	&plan_mask_attr.attr,
	&learn_attr.attr,
	&prewake_attr.attr,
	&structure_attr.attr,
	&correction_attr.attr,
	&learn_latency_attr.attr,
	NULL,
};

static NAP_BIN_CONST struct bin_attribute *NAP_BIN_CONST nap_bin_attrs[] = {
	&bin_attr_tables,
	&bin_attr_latency,
	NULL,
};

static const struct attribute_group nap_attr_group = {
	.attrs = nap_attrs,
	.bin_attrs = nap_bin_attrs,
};

static struct kobject *nap_kobj;

static int nap_sysfs_init(void)
{
	struct device *dev_root = bus_get_dev_root(&cpu_subsys);
	int ret;

	if (!dev_root)
		return -ENODEV;
	nap_kobj = kobject_create_and_add(NAP_SYSFS_NAME, &dev_root->kobj);
	put_device(dev_root);
	if (!nap_kobj)
		return -ENOMEM;
	ret = sysfs_create_group(nap_kobj, &nap_attr_group);
	if (ret) {
		kobject_put(nap_kobj);
		nap_kobj = NULL;
	}
	return ret;
}

/* ================================================================
 * Registration
 * ================================================================ */

static struct cpuidle_governor nap_governor = {
	.name    = NAP_GOV_NAME,
	.rating  = NAP_RATING,
	.enable  = nap_enable,
	.disable = nap_disable,
	.select  = nap_select,
	.reflect = nap_reflect,
};

static void nap_free_cpus(void)
{
	int cpu;

	if (!nap_cpus)
		return;
	for_each_possible_cpu(cpu)
		kvfree(nap_cpus[cpu]);
	kfree(nap_cpus);
	nap_cpus = NULL;
}

static int __init nap_alloc_cpus(void)
{
	int cpu;

	nap_cpus = kcalloc(nr_cpu_ids, sizeof(*nap_cpus), GFP_KERNEL);
	if (!nap_cpus)
		return -ENOMEM;
	for_each_possible_cpu(cpu) {
		struct nap_cpu *d = kvzalloc_node(sizeof(*d), GFP_KERNEL,
						  cpu_to_node(cpu));

		if (!d) {
			nap_free_cpus();
			return -ENOMEM;
		}
		nap_cpus[cpu] = d;
		d->pub = -1;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
		hrtimer_setup(&d->gt, nap_gt_fn, CLOCK_MONOTONIC,
			      HRTIMER_MODE_REL_PINNED_HARD);
#else
		hrtimer_init(&d->gt, CLOCK_MONOTONIC, HRTIMER_MODE_REL_PINNED_HARD);
		d->gt.function = nap_gt_fn;
#endif
	}
	return 0;
}

/*
 * Check every implementation the processor can run, from the scalar
 * reference up: the reference against the values its user-space build
 * produced (sim/sim -c), the others against the reference, on the same
 * synthetic sequence of 1000 periods.  A level that fails, and every level
 * above it, is not used; if the reference fails, the governor does not
 * register.  Also times one plan and one learn of each.
 */
/*
 * Whether 512-bit vectors pay here.  AMD before Zen 5 (family 0x1a) runs
 * them as two 256-bit halves, so they buy nothing and the gathers and lane
 * shuffles cost more; Intel before Rocket Lake and Sapphire Rapids lowers
 * the clock when ZMM registers are used (the kernel's own list, which sets
 * X86_FEATURE_PREFER_YMM where it exists).
 */
#ifndef X86_FEATURE_PREFER_YMM
static const struct x86_cpu_id nap_zmm_slow[] = {
	X86_MATCH_VFM(INTEL_SKYLAKE_X,		0),
	X86_MATCH_VFM(INTEL_ICELAKE_X,		0),
	X86_MATCH_VFM(INTEL_ICELAKE_D,		0),
	X86_MATCH_VFM(INTEL_ICELAKE,		0),
	X86_MATCH_VFM(INTEL_ICELAKE_L,		0),
	X86_MATCH_VFM(INTEL_ICELAKE_NNPI,	0),
	X86_MATCH_VFM(INTEL_TIGERLAKE_L,	0),
	X86_MATCH_VFM(INTEL_TIGERLAKE,		0),
	{}
};
#endif

static bool __init nap_avx512_pays(void)
{
	if (boot_cpu_data.x86_vendor == X86_VENDOR_AMD ||
	    boot_cpu_data.x86_vendor == X86_VENDOR_HYGON)
		return boot_cpu_data.x86 >= 0x1a;
#ifdef X86_FEATURE_PREFER_YMM
	return !boot_cpu_has(X86_FEATURE_PREFER_YMM);
#else
	return !x86_match_cpu(nap_zmm_slow);
#endif
}

static int __init nap_detect_simd(void)
{
	struct nap_model *a = kzalloc(sizeof(*a), GFP_KERNEL);
	struct nap_model *b = kzalloc(sizeof(*b), GFP_KERNEL);
	struct nap_tables *t = kzalloc(sizeof(*t), GFP_KERNEL);
	int isa, cap = NAP_ISA_SSE2;

	if (!a || !b || !t) {
		kfree(a);
		kfree(b);
		kfree(t);
		return -ENOMEM;
	}
	if (boot_cpu_has(X86_FEATURE_AVX2) && boot_cpu_has(X86_FEATURE_FMA))
		cap = NAP_ISA_AVX2;
	if (cap == NAP_ISA_AVX2 && boot_cpu_has(X86_FEATURE_AVX512F) &&
	    nap_avx512_pays())
		cap = NAP_ISA_AVX512;
	nap_isa_cpu = -1;
	for (isa = NAP_ISA_SCALAR; isa <= cap; isa++) {
		const struct nap_fpu_ops *ops = nap_fpu_isa[isa];
		struct nap_check c;
		struct nap_in in;
		struct nap_end en = { .x_ns = 300000, .src = 0 };
		struct nap_out out;
		u64 t0, tp, tl;
		u32 s = NAP_CHECK_SEED;
		int i;

		kernel_fpu_begin();
		nap_fpu_check(ops, t, a, b, &c);
		kernel_fpu_end();
		if (c.err_ppm > 100 || c.plan_diff > 5) {
			pr_warn("nap: %s check FAILED (difference %u ppm, %u of %u plans): not used\n",
				ops->name, c.err_ppm, c.plan_diff, c.n);
			break;
		}
		/* the cost of a plan and of a learn without the cache */
		nap_st_gen(&s, &in, &en);
		kernel_fpu_begin();
		t0 = local_clock();
		for (i = 0; i < 64; i++)
			ops->plan(b, &in, t, ~0u, &out);
		tp = local_clock() - t0;
		t0 = local_clock();
		for (i = 0; i < 64; i++) {
			b->cache.valid = false;
			ops->learn(b, &in, &en, 0);
		}
		tl = local_clock() - t0;
		kernel_fpu_end();
		pr_info("nap: %-6s check ok (difference %u ppm, %u of %u plans); plan %llu ns, learn %llu ns\n",
			ops->name, c.err_ppm, c.plan_diff, c.n, tp / 64, tl / 64);
		nap_isa_cpu = isa;
	}
	kfree(a);
	kfree(b);
	kfree(t);
	return nap_isa_cpu >= NAP_ISA_SCALAR ? 0 : -EINVAL;
}

static int __init nap_init(void)
{
	int ret;

	if (!may_use_simd())
		return -EINVAL;
	ret = nap_alloc_cpus();
	if (ret)
		return ret;
	nap_cls_init();
	ret = nap_detect_simd();
	if (ret) {
		pr_err("nap: the scalar reference does not reproduce its user-space build; not registering\n");
		nap_free_cpus();
		return ret;
	}
	nap_apply_isa();
	if (nap_sysfs_init())
		pr_warn("nap: no sysfs directory\n");
#if IS_REACHABLE(CONFIG_POWER_SUPPLY)
	if (power_supply_reg_notifier(&nap_psy_nb))
		pr_warn("nap: power supply changes not followed\n");
#endif
#ifdef NAP_OOT
	nap_prof_apply();	/* built in: from late_initcall, see below */
#endif
	ret = nap_register_governor(&nap_governor);
	if (ret) {
		pr_err("nap: register_governor failed: %d\n", ret);
		return ret;
	}
	pr_info("%s v%s by %s registered (rating=%u, simd=%s, processor supports up to %s)\n",
		CPUIDLE_NAP_PROGNAME, CPUIDLE_NAP_VERSION, CPUIDLE_NAP_AUTHOR,
		nap_governor.rating, nap_ops->name, nap_isa_name[nap_isa_cpu]);
	return 0;
}
postcore_initcall(nap_init);

#ifndef NAP_OOT
/*
 * Built in, nap starts before the power supply class exists (and reading
 * it then warns): the profile is first set here.  Supplies registered
 * later are followed by the notifier.
 */
static int __init nap_prof_late(void)
{
	nap_prof_apply();
	return 0;
}
late_initcall(nap_prof_late);
#endif

#ifdef NAP_OOT
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("nap cpuidle governor v0.7 (out-of-tree test build; cannot be unloaded)");
#endif
