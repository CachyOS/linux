/* SPDX-License-Identifier: GPL-2.0 */
/*
 * nap v0.7: definitions shared by the integer side (nap.c) and the FPU side
 * (nap_fpu.c).  The FPU side is plain C on floats with no kernel calls, so
 * that it also builds in user space (sim/) and can be replayed on traces.
 */
#ifndef NAP_H
#define NAP_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/bitops.h>
#include <linux/stddef.h>
#else
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
typedef uint8_t u8;
typedef int8_t s8;
typedef uint16_t u16;
typedef int16_t s16;
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;
typedef int64_t s64;
static inline int fls64(u64 x) { return x ? 64 - __builtin_clzll(x) : 0; }
#endif

/* arrival sources: a device interrupt, a wakeup sent by another CPU */
#define NAP_SRC		2
/*
 * Renewal estimator: hazard by age (time since the source's last arrival)
 * on bins of a quarter octave from 4.096 us: bin 0 is [0, 4096 ns), bin k
 * starts at (4 + q) << (o - 2) ns with o = 12 + (k - 1) / 4, q = (k - 1) % 4;
 * the last bin (from 4.3 s) is open.
 */
#define NAP_AB		82
/* the NN correction's bins: [0, 32 us), half octaves to 4096 us, the rest */
#define NAP_NB		16
/*
 * Planning bins: the correction's edges to 4096 us, then half octaves to
 * 65536 us, then 131072, 262144, 524288 us and 1 s (the timer horizon is
 * capped there): 28 edges, 27 bins.
 */
#define NAP_PB		27
/* padded to whole vectors of up to 16 floats (the padding stays zero) */
#define NAP_PBP		32
#define NAP_ABP		96
#define NAP_NF		16
#define NAP_HID		16
#define NAP_NO		(NAP_SRC * NAP_NB)
/*
 * The tables are made for one machine (gen_tables8.py from a calibration,
 * or nap.c from the driver's states): they name the driver's states as
 * they are, the breakpoints (the states from which some power domain
 * saves) and the plans.  Limits:
 */
#define NAP_LS		10	/* CPUIDLE_STATE_MAX */
#define NAP_NPLAN	12	/* plans */
#define NAP_NBRK	4	/* breakpoint states */
#define NAP_NCTX	3	/* exit latency contexts: own, core, package (nap.c nap_ctx()) */
#define NAP_LK		3	/* classes of core (nap.c): more share the last one */
#define NAP_NOPROMO	0xffffffffu

static inline int nap_abin(u64 ns)
{
	int o, k;

	if (ns < 4096)
		return 0;
	o = fls64(ns) - 1;
	k = 1 + (o - 12) * 4 + (int)((ns >> (o - 2)) & 3);
	return k < NAP_AB ? k : NAP_AB - 1;
}

static inline u64 nap_aedge(int k)
{
	int o = 12 + (k - 1) / 4, q = (k - 1) % 4;

	return k ? (u64)(4 + q) << (o - 2) : 0;
}

/* a plan: driver state k1 from entry; at p_us move to k2 (one wakeup); refresh every r_us */
struct nap_plan {
	u8 k1, k2;
	u32 p_us, r_us;
};

/*
 * The plan tables, made from a calibration (loaded through sysfs "tables")
 * or from the driver's states (nap.c, at load).  Per plan and planning bin:
 * the energy (uJ) of a period that ends in that bin, and per exit latency
 * context the exit latency (us) of a period that ends there by an arrival
 * and at the CPU's own timer.  The energy does not depend on who else is
 * idle: each CPU plans as if the others go deep too, so a domain's savings
 * count whoever is idle at entry, which sets the context only.
 * lambda is applied at select time, so the tables do not depend on it.
 *
 * Each class of core (nap.c) has its own: the core types of a hybrid
 * processor differ in power and exit latency.  A table is for every class
 * (cls 0) or for one (cls k + 1: class k, whose key it must name).  The
 * classes share the states, breakpoints and plans: a table for one class
 * must have those of the tables in use.
 *
 * Who else is idle at entry sets only the exit latency context (nap.c
 * nap_ctx()): the energy counts every domain's saving whatever the others
 * do, since each CPU plans as though they go deep too.
 */
#define NAP_TAB_MAGIC	0x3261706eu	/* "npa2" */
struct nap_tables {
	u32 magic, size;	/* NAP_TAB_MAGIC, NAP_TAB_BYTES */
	u64 cls_key;		/* the class's key (nap.c nap_cls_key) when cls > 0 */
	/*
	 * The driver's states the tables are for: their number and exit
	 * latencies (us, as the driver states them); a table for other
	 * states is refused.
	 */
	u32 st_lat[NAP_LS];
	u8 nst, nplan, nbrk;
	u8 cls;			/* 0: every class; k + 1: class k only */
	u8 brk[NAP_NBRK];	/* breakpoint states, ascending */
	struct nap_plan plan[NAP_NPLAN];
	float E[NAP_NPLAN][NAP_PBP];
	float X[NAP_NCTX][NAP_NPLAN][NAP_PBP], TX[NAP_NCTX][NAP_NPLAN][NAP_PBP];
	/*
	 * The spread (standard deviation, us) of the exit latency at the
	 * CPU's own timer, whose mean is TX: a prewake leads by TX plus the
	 * quantile that prices polling against lateness (nap_fpu_impl.h).
	 * 0 where unknown (tables from the driver): the lead is the mean.
	 */
	float TS[NAP_NCTX][NAP_NPLAN][NAP_PBP];
	/*
	 * The delay this CPU's states add to the other CPUs' wakeups, over
	 * the period, us x us: each state's time times the delay one wakeup
	 * elsewhere takes while this CPU is idle in it (kit latx; Comet Lake-Y,
	 * i5-10210Y: ~45-57 us while it is in C1E, which lowers the voltage the
	 * cores share).  Priced at select time with the rate of the others'
	 * user wakeups.  0 where the kit did not measure it.  Per class of the
	 * CPU woken: a core type's states need not slow another type's wakeups
	 * as they slow its own.  A table for every class holds the same in all.
	 */
	float XD[NAP_LK][NAP_NPLAN][NAP_PBP];
	float p_poll;		/* POLL power, W: what a prewake pays per us */
	float lam_unit;		/* W: a profile's weight 1 prices a us of wait at this */
	/*
	 * Learned only, not part of the calibration (NAP_TAB_BYTES ends
	 * before it): the delay after the exit at the CPU's own timer, us,
	 * which a prewake does not take away.  0 until learned.
	 */
	float TA[NAP_NCTX][NAP_NPLAN][NAP_PBP];
};

/* the calibrated part of struct nap_tables: what sysfs "tables" reads and writes */
#define NAP_TAB_BYTES	offsetof(struct nap_tables, TA)

/*
 * Exit latency learned on the machine.  Each observed wakeup whose cause has
 * a known time (the CPU's own timer or the governor's: mode T; a wakeup from
 * another CPU, from its sched_waking stamp: mode I) adds its delay to a cell
 * by driver state, context (0: this CPU shallower than the first
 * breakpoint, or its SMT sibling busy; 1: the sibling idle; 2: the whole
 * package idle; nap.c nap_ctx()), mode
 * and time in the state (quarter octaves from 16 us: bin 0 below, 40 bins).
 * POLL's cells are the software path, subtracted.
 *
 * Mode A: the time from the exit to the switch to the task woken, by the
 * deepest state of the period.  The caches a deep state emptied make that
 * path slow, and a prewake does not help: on a Kaby Lake (1.3 ms
 * timer) the CPU leaves C7s ahead of the timer and polls, the timer is
 * handled 2 us late, and the task runs 53 us after it (6 us after C1).
 * The shallowest state's cells are the path with warm caches, subtracted.
 *
 * The tables' X (plus A) and TX, and TA, are rebuilt from the cells in
 * the background (nap_lat_tables()).
 */
#define NAP_LC		3
#define NAP_LM		3	/* 0: I (arrival), 1: T (timer), 2: A (after the exit) */
#define NAP_XB		40
struct nap_latcells {
	u32 ns[NAP_LS][NAP_LC][NAP_LM][NAP_XB];	/* mean delay */
	u32 dv[NAP_LS][NAP_LC][NAP_LM][NAP_XB];	/* mean absolute deviation */
	u16 n[NAP_LS][NAP_LC][NAP_LM][NAP_XB];
};

/*
 * The delay and deviation (ns) each cell lends, -1 for none (nap_lat_near()
 * in nap.c)
 */
struct nap_latnear {
	s32 ns[NAP_LS][NAP_LC][NAP_LM][NAP_XB];
	s32 dv[NAP_LS][NAP_LC][NAP_LM][NAP_XB];
	s32 se[NAP_LS][NAP_LC][NAP_LM][NAP_XB];	/* standard error of ns */
	/*
	 * The path after the exit with warm caches (mode A of POLL and the
	 * first state, their own cells only, weighted by samples), -1 for none
	 */
	s32 a_base;
};

static inline int nap_xbin(u64 ns)
{
	int o, b;

	if (ns < (1u << 14))
		return 0;
	o = fls64(ns) - 1;
	b = (o - 14) * 4 + (int)((ns >> (o - 2)) & 3);
	return b < NAP_XB ? b : NAP_XB - 1;
}

/* piecewise-exponential hazard over age, learned with forgetting */
struct nap_ren {
	float n[NAP_ABP], t[NAP_ABP];	/* events, exposure (us), times g */
	float r[NAP_ABP];		/* rates per us, from n and t */
	float N, T, g;
	u32 pend;			/* periods added since r was computed */
	float C[NAP_ABP];		/* the integral of r from 0 to edge k */
};

/* what is known at the start of a period (integer side fills it) */
struct nap_in {
	u64 age_ns[NAP_SRC];	/* since the source's last arrival */
	u64 hor_ns;		/* to the CPU's next timer */
	u64 tick_ns;		/* to the next tick, 0: stopped */
	u64 prev_ns;		/* length of the previous period */
	s32 lg_q16[4];		/* log2(t + 1), t in us, Q16: ages, prev, horizon (nap_in_logs) */
	s32 ew_lg[NAP_SRC];	/* EWMA of log2 of the gap (us), x 1024 */
	s32 ew_dv[NAP_SRC];	/* EWMA of its absolute deviation, x 1024 */
	u8 cnt[4];		/* how the last (up to 16) periods ended */
	u8 nhist;
	u8 prev_kind;		/* 0 irq, 1 remote, 2 timer, 3 other */
	u8 ctx;			/* exit latency context at entry (nap.c nap_ctx()) */
	u16 pu_q8[3];		/* P(user task) after irq, remote, own timer */
	u32 rho_milli;		/* weight of latency x 1000: lambda = rho lam_unit */
	/* the other CPUs' wakeups to a user task, per second, per class of core */
	u32 uw_hz[NAP_LK];
	u8 ncls;		/* the classes in use */
	u8 corr;		/* the correction of the hazard: enum nap_corr */
};

/*
 * log2(v) in Q16, v >= 1, as e + m: the exponent and the mantissa taken as a
 * linear fraction (within 0.09 of log2).  From intfp by Masahito Suzuki
 * (u64_to_log32fp, ofp 16): the mantissa keeps its leading 1, whose carry
 * makes the exponent.
 */
static inline s32 nap_lg16(u64 v)
{
	int clz = __builtin_clzll(v);

	return (s32)(((u32)(62 - clz) << 16) + (u32)((v << clz) >> 47));
}

/*
 * The logarithmic inputs of the correction, log2(t + 1) of times in us:
 * log2(ns + 1000) - log2(1000), with no division.  They need little
 * precision, so the plain form serves.
 */
static inline void nap_in_logs(struct nap_in *in)
{
	const u64 cap = 4000000000ULL;		/* 4 s, as the float side caps ages */
	const s32 l1000 = (9 << 16) + (488 << 16) / 512;	/* nap_lg16(1000) */
	int s;

	for (s = 0; s < NAP_SRC; s++)
		in->lg_q16[s] = nap_lg16((in->age_ns[s] < cap ? in->age_ns[s] : cap) + 1000) - l1000;
	in->lg_q16[2] = nap_lg16(in->prev_ns + 1000) - l1000;
	in->lg_q16[3] = nap_lg16((in->hor_ns < cap ? in->hor_ns : cap) + 1000) - l1000;
}

/*
 * The correction of the renewal hazard: the network (16-16-32), a linear
 * map of the same inputs (16-32), or none (the renewal hazard as it is).
 */
enum nap_corr { NAP_CORR_NN, NAP_CORR_LIN, NAP_CORR_NONE, NAP_CORR_MAX };

struct nap_out {
	int plan;
	bool prewake;
	u32 lead_ns;		/* prewake: wake this long before the timer */
	u32 p_tick_q8;		/* P(no arrival before the tick), x 256 */
	u32 exp_us;		/* expected length to the end, for stats */
};

/* the end of a period */
struct nap_end {
	u64 x_ns;		/* arrival (or censoring) from the start */
	int src;		/* the arrival's source, -1: censored */
};

/* everything learned per CPU, used only on the FPU side */
struct nap_model {
	struct nap_ren ren[NAP_SRC];
	float W1[NAP_NF][NAP_HID], b1[NAP_HID];
	float W2[NAP_HID][NAP_NO], b2[NAP_NO];
	float Wl[NAP_NF][NAP_NO], bl[NAP_NO];	/* the linear correction */
	u32 seed;
	bool inited;
	/* running means of the log-likelihood per period, x 1000 */
	s32 ll_ren_m, ll_nn_m;
	float ll_ren, ll_nn;		/* of the last period */
	u32 n_learn;
	/*
	 * What the plan of a period computed, for learning from the same
	 * period: nothing the plan depends on changes in between.
	 */
	struct {
		bool valid;
		float hor;			/* the integrals stop there */
		float H[NAP_SRC][NAP_PBP];	/* hazard integrals, uncorrected (padding 0) */
		float x[NAP_NF], h[NAP_HID], c[NAP_NO], e[NAP_NO];
	} cache;
};

/*
 * The FPU side, built once per instruction set from nap_fpu_impl.h (plain
 * loops for the scalar reference, GCC vectors of 4, 8 and 16 floats for
 * SSE2, AVX2+FMA and AVX-512).  Call only between kernel_fpu_begin() and
 * kernel_fpu_end().  The model is the same in every implementation, so the
 * implementation can change between two calls.
 */
enum nap_isa {
	NAP_ISA_SCALAR,
	NAP_ISA_SSE2,
	NAP_ISA_AVX2,
	NAP_ISA_AVX512,
	NAP_ISA_MAX
};

struct nap_fpu_ops {
	const char *name;
	void (*init)(struct nap_model *m, u32 seed);
	void (*learn)(struct nap_model *m, const struct nap_in *in,
		      const struct nap_end *e, u32 lr_micro);
	void (*plan)(struct nap_model *m, const struct nap_in *in,
		     const struct nap_tables *tab, u32 plan_mask,
		     struct nap_out *out);
};

extern const struct nap_fpu_ops nap_fpu_scalar, nap_fpu_sse2, nap_fpu_avx2,
	nap_fpu_avx512;
extern const struct nap_fpu_ops *const nap_fpu_isa[NAP_ISA_MAX];

/* shared by the implementations (nap_fpu.c) */
extern float nap_ae[NAP_AB + 1];		/* age bin edges, us */
extern float nap_aw[NAP_ABP];			/* their widths (0 past the last) */
extern float nap_ael[NAP_ABP], nap_aeu[NAP_ABP];	/* lower, upper edge per bin */
extern const float nap_pb[NAP_PB + 1];		/* planning bin edges, us */
extern const float nap_rep[NAP_PB];
extern const float nap_repp[NAP_PBP];		/* nap_rep padded with 0 */
extern const float nap_pbe[NAP_PBP + 16];	/* nap_pb padded with its last */
extern const float nap_pbw_inv[NAP_PB];		/* 1 / the width of each bin */
void nap_fpu_setup(void);
/*
 * out, a copy of base, with X, TX and TS taken from the learned cells
 * where there are any, as nap_lat_near() lent them (TS their deviation),
 * and the delay after the exit (mode A) added to X and
 * set in TA where they were learned.  Returns the number of entries that
 * changed.  look[] (state, context, mode, bin flattened) marks every slot
 * looked up.  FPU section: only lookups, so that it stays short.
 */
int nap_lat_tables(const struct nap_latnear *nr,
		   const struct nap_tables *base, struct nap_tables *out, u8 *look);

/*
 * The price of a us of a user task's wait is a ratio: a profile's weight
 * (x 1000) times the tables' unit of energy per us, lam_unit (W).  So the
 * same profile means the same on a phone and on a server: the tables say
 * what a us of exit is worth on the machine.  Tables from the driver take
 * the driver's own scale (c, below) as their unit; a calibration's unit is
 * NAP_CAL_UNIT_MW until the kit measures one.  The weights: balanced 3
 * (1 is the driver's own trade, its target residencies: Zen 5's bursty
 * wakes then waited 17.5 us against teo's 9.5), performance 400/7,
 * powersave 15/7; with the calibration's unit, 7, 133 and 5 W.  Also the terms a calibration may lack: the software path
 * of an extra wakeup (nJ) and POLL's power over the deepest state (mW).
 * gen_tables8.py reads them from here.
 */
#define NAP_RHO_PERF_MILLI	57143
#define NAP_RHO_BAL_MILLI	3000
#define NAP_RHO_SAVE_MILLI	2143
#define NAP_CAL_UNIT_MW		2333
#define NAP_HAND_SW_NJ		5000
#define NAP_HAND_POLL_MW	1500

/*
 * The tables of a machine without a calibration, from its driver's states
 * (struct nap_drvst: exit latency and target residency, us), made as
 * gen_tables8.py --driver makes them from the same states, which is the
 * reference (sim -d .. -D checks the two agree).  The driver's figures are
 * read as a calibration with one unknown, c: a state's wake costs c times
 * its exit latency, an extra wakeup's software path as much as state 1's
 * wake, and each state saves over the one before it what makes the two
 * break even at its target residency.  c is the tables' unit (lam_unit,
 * 1 W): everything scales with it, so the driver's figures alone decide,
 * whatever the machine's size.  No domain saving is known, so the first
 * state is the one breakpoint.  The plans: state 1; POLL, then state 1 at
 * the break-even with its exit priced at each profile's weight; each
 * further state that saves at least 1 % of c; the deepest.  The exit is the
 * driver's bound, with the spread of a uniform delay below it (lat /
 * sqrt 12).  FPU section.
 */
struct nap_drvst {
	u32 lat_us, res_us;
};
void nap_tab_driver(struct nap_tables *t, const struct nap_drvst *st, int n);

/*
 * Boot check of one implementation against the scalar reference on a fixed
 * synthetic sequence and driver (nap_selftest.h; tab is scratch): the
 * largest relative difference of the learned parameters (x 1e6) and how
 * many plans differ; for the scalar reference itself, against the values
 * the user-space build produced.
 * Needs two models of scratch.
 */
struct nap_check {
	u32 err_ppm, plan_diff, n;
	u32 plans[NAP_NPLAN];
	float sum_w1, sum_w2, sum_r;	/* for the golden values */
	float err;
};
void nap_fpu_check(const struct nap_fpu_ops *ops, struct nap_tables *tab,
		   struct nap_model *a, struct nap_model *b, struct nap_check *c);
#endif
