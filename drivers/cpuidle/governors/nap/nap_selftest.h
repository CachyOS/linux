/* SPDX-License-Identifier: GPL-2.0 */
/*
 * A fixed synthetic sequence of periods for the boot check of the FPU
 * implementations (integer only), planned with the tables nap_tab_driver()
 * makes of a fixed driver, and what the scalar reference built in user space
 * (sim/sim -c) makes of it.
 */
#ifndef NAP_SELFTEST_H
#define NAP_SELFTEST_H
#include "nap.h"

#define NAP_CHECK_N	1000
#define NAP_CHECK_SEED	0x6e617037u

/* the driver: intel_idle on Comet Lake (POLL, C1, C1E, C3, C6, C7s, C8, C9, C10) */
static const struct nap_drvst nap_st_drv[] __attribute__((__unused__)) = {
	{ 0, 0 }, { 2, 2 }, { 10, 20 }, { 70, 100 }, { 85, 200 },
	{ 124, 800 }, { 200, 800 }, { 480, 5000 }, { 890, 5000 },
};
#define NAP_ST_NDRV	(int)(sizeof(nap_st_drv) / sizeof(nap_st_drv[0]))

static inline u32 nap_st_rand(u32 *s)
{
	u32 x = *s;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*s = x;
	return x;
}

/* a log-uniform length in ns, 2^lo .. 2^hi */
static inline u64 nap_st_len(u32 *s, int lo, int hi)
{
	int o = lo + (int)(nap_st_rand(s) % (u32)(hi - lo));

	return ((u64)1 << o) + (nap_st_rand(s) & (((u64)1 << o) - 1));
}

static inline void nap_st_gen(u32 *s, struct nap_in *in, struct nap_end *en)
{
	int i, left = 16;

	__builtin_memset(in, 0, sizeof(*in));
	for (i = 0; i < NAP_SRC; i++) {
		in->age_ns[i] = nap_st_len(s, 10, 32);
		in->ew_lg[i] = (s32)(nap_st_rand(s) % (20 * 1024));
		in->ew_dv[i] = (s32)(nap_st_rand(s) % (4 * 1024));
	}
	in->hor_ns = nap_st_len(s, 12, 32);
	in->tick_ns = nap_st_rand(s) & 1 ? nap_st_len(s, 10, 22) : 0;
	in->prev_ns = nap_st_len(s, 8, 28);
	nap_in_logs(in);
	for (i = 0; i < 4; i++) {
		in->cnt[i] = (u8)(nap_st_rand(s) % (u32)(left + 1));
		left -= in->cnt[i];
	}
	in->nhist = (u8)(16 - left);
	in->prev_kind = (u8)(nap_st_rand(s) & 3);
	in->ctx = (u8)(nap_st_rand(s) % NAP_NCTX);
	for (i = 0; i < 3; i++)
		in->pu_q8[i] = (u16)(nap_st_rand(s) % 257);
	in->rho_milli = 30000;
	en->x_ns = nap_st_len(s, 8, 26);
	en->src = (int)(nap_st_rand(s) % 3) - 1;
}

/* sim/sim --check, scalar build (-O2 -fno-tree-vectorize) */
#define NAP_GOLD_W1	54.01853f
#define NAP_GOLD_W2	20.31942f
#define NAP_GOLD_R	0.0565604f
#define NAP_GOLD_PLANS	{ 145, 85, 0, 191, 94, 205, 0, 255, 0, 25, 0, 0 }
#endif
