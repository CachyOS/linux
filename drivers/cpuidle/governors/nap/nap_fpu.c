// SPDX-License-Identifier: GPL-2.0
/*
 * nap v0.7, FPU side: what the implementations share (the bin edges) and
 * the boot check of each implementation.  The implementations themselves
 * are nap_fpu_{scalar,sse2,avx2,avx512}.c, one body (nap_fpu_impl.h) each.
 * Compiled with SSE: call only between kernel_fpu_begin() and _end().
 */
#include "nap.h"
#include "nap_selftest.h"

float nap_ae[NAP_AB + 1];
float nap_aw[NAP_ABP];		/* width of each age bin, 0 for the last and the padding */
float nap_ael[NAP_ABP], nap_aeu[NAP_ABP];	/* each bin's edges; padding empty */

const float nap_pb[NAP_PB + 1] = {
	0.0f, 32.0f, 45.254834f, 64.0f, 90.509668f, 128.0f, 181.019336f,
	256.0f, 362.038672f, 512.0f, 724.077344f, 1024.0f, 1448.154688f,
	2048.0f, 2896.309376f, 4096.0f, 5792.618751f, 8192.0f, 11585.237503f,
	16384.0f, 23170.475006f, 32768.0f, 46340.950012f, 65536.0f,
	131072.0f, 262144.0f, 524288.0f, 1.0e6f,
};

/*
 * A period's length as the tables see an end in each bin: the geometric
 * mean of its edges, the first edge taken as 1 us (gen_tables8.py reads it
 * from here)
 */
const float nap_rep[NAP_PB] = {
	5.66f, 38.05f, 53.82f, 76.11f, 107.63f, 152.22f, 215.27f, 304.44f,
	430.54f, 608.87f, 861.08f, 1217.75f, 1722.16f, 2435.5f, 3444.31f,
	4870.99f, 6888.62f, 9741.98f, 13777.25f, 19483.96f, 27554.49f,
	38967.92f, 55108.98f, 92681.9f, 185363.8f, 370727.6f, 724077.3f,
};

const float nap_pbe[NAP_PBP + 16] = {
	0.0f, 32.0f, 45.254834f, 64.0f, 90.509668f, 128.0f, 181.019336f,
	256.0f, 362.038672f, 512.0f, 724.077344f, 1024.0f, 1448.154688f,
	2048.0f, 2896.309376f, 4096.0f, 5792.618751f, 8192.0f, 11585.237503f,
	16384.0f, 23170.475006f, 32768.0f, 46340.950012f, 65536.0f,
	131072.0f, 262144.0f, 524288.0f, 1.0e6f,
	[NAP_PB + 1 ... NAP_PBP + 15] = 1.0e6f,
};

const float nap_pbw_inv[NAP_PB] = {
	1.0f / 32.0f, 1.0f / (45.254834f - 32.0f), 1.0f / (64.0f - 45.254834f),
	1.0f / (90.509668f - 64.0f), 1.0f / (128.0f - 90.509668f),
	1.0f / (181.019336f - 128.0f), 1.0f / (256.0f - 181.019336f),
	1.0f / (362.038672f - 256.0f), 1.0f / (512.0f - 362.038672f),
	1.0f / (724.077344f - 512.0f), 1.0f / (1024.0f - 724.077344f),
	1.0f / (1448.154688f - 1024.0f), 1.0f / (2048.0f - 1448.154688f),
	1.0f / (2896.309376f - 2048.0f), 1.0f / (4096.0f - 2896.309376f),
	1.0f / (5792.618751f - 4096.0f), 1.0f / (8192.0f - 5792.618751f),
	1.0f / (11585.237503f - 8192.0f), 1.0f / (16384.0f - 11585.237503f),
	1.0f / (23170.475006f - 16384.0f), 1.0f / (32768.0f - 23170.475006f),
	1.0f / (46340.950012f - 32768.0f), 1.0f / (65536.0f - 46340.950012f),
	1.0f / (131072.0f - 65536.0f), 1.0f / (262144.0f - 131072.0f),
	1.0f / (524288.0f - 262144.0f), 1.0f / (1.0e6f - 524288.0f),
};

const float nap_repp[NAP_PBP] = {
	5.66f, 38.05f, 53.82f, 76.11f, 107.63f, 152.22f, 215.27f, 304.44f,
	430.54f, 608.87f, 861.08f, 1217.75f, 1722.16f, 2435.5f, 3444.31f,
	4870.99f, 6888.62f, 9741.98f, 13777.25f, 19483.96f, 27554.49f,
	38967.92f, 55108.98f, 92681.9f, 185363.8f, 370727.6f, 724077.3f,
};

const struct nap_fpu_ops *const nap_fpu_isa[NAP_ISA_MAX] = {
	&nap_fpu_scalar, &nap_fpu_sse2, &nap_fpu_avx2, &nap_fpu_avx512,
};

/* the learned delay (us) a cell lends, if any: its mean and deviation */
static u8 *lat_look;	/* nap_lat_tables()'s look[], or NULL */

static int lat_cell(const struct nap_latnear *nr, int s, int c, int m, int xb,
		    float *v, float *dv)
{
	s32 ns = nr->ns[s][c][m][xb];

	if (lat_look)
		lat_look[((s * NAP_LC + c) * NAP_LM + m) * NAP_XB + xb] = 1;

	if (ns < 0)
		return 0;
	*v = (float)ns * 1e-3f;
	*dv = (float)nr->dv[s][c][m][xb] * 1e-3f;
	return 1;
}

/*
 * The software path of mode m: POLL's short stays, else 0.  Mode A: the
 * path with warm caches (nap_lat_near()), else 0.
 */
static float lat_base(const struct nap_latnear *nr, int m)
{
	float v = 0.0f, dv;
	int c;

	if (m == 2)
		return nr->a_base >= 0 ? (float)nr->a_base * 1e-3f : 0.0f;
	for (c = 0; c < NAP_LC; c++)
		if (lat_cell(nr, 0, c, m, 0, &v, &dv))
			break;
	return v;
}

int nap_lat_tables(const struct nap_latnear *nr,
		   const struct nap_tables *base, struct nap_tables *out, u8 *look)
{
	float b0[NAP_LM];
	int cx, p, b, m, changed = 0;

	lat_look = look;

	for (m = 0; m < NAP_LM; m++)
		b0[m] = lat_base(nr, m);
	for (cx = 0; cx < NAP_NCTX; cx++)
		for (p = 0; p < base->nplan; p++) {
			const struct nap_plan *pl = &base->plan[p];

			for (b = 0; b < NAP_PB; b++) {
				float t = nap_rep[b], reset = 0.0f, v, dv;
				bool late = pl->p_us != NAP_NOPROMO && t > (float)pl->p_us;
				int k = late ? pl->k2 : pl->k1, c;
				bool got[2] = { false, false };

				if (late)
					reset = (float)pl->p_us;
				if (pl->r_us && !late) {
					float R = (float)pl->r_us;

					reset = (float)(int)(t / R) * R;
				}
				if (!k || k >= NAP_LS)
					continue;	/* POLL: no exit */
				/* below the first breakpoint the CPU's domains stay up */
				c = k < base->brk[0] ? 0 : cx;

				for (m = 0; m < NAP_LM; m++) {
					/*
					 * A refresh wakes the core, not the package:
					 * the exit at the timer, after a refresh,
					 * is that of the whole stay in the state.
					 * The delay after the exit is filed by the
					 * time since the period began, as at the
					 * timer.
					 */
					float st = m && !late ? t : t - reset;
					int xb = nap_xbin((u64)(st * 1000.0f));
					float *dst = m == 1 ? &out->TX[cx][p][b] : &out->X[cx][p][b];

					if (!lat_cell(nr, k, c, m, xb, &v, &dv))
						continue;
					v -= b0[m];
					v = v > 0.0f ? v : 0.0f;
					if (m == 1)
						out->TS[cx][p][b] = dv;
					if (m < 2) {
						*dst = v;
						got[m] = true;
						changed++;
						continue;
					}
					/*
					 * After an arrival, and after the timer
					 * whatever the prewake; only where the
					 * exit itself was learned (the calibrated
					 * exit holds it)
					 */
					if (got[0])
						out->X[cx][p][b] += v;
					if (got[1])
						out->TA[cx][p][b] = v;
					changed += got[0] + got[1];
				}
			}
		}
	lat_look = NULL;
	return changed;
}

static void tab_add(struct nap_tables *t, int k1, u32 p_us, int k2)
{
	int i;

	for (i = 0; i < t->nplan; i++)
		if (t->plan[i].k1 == k1 && t->plan[i].k2 == k2 && t->plan[i].p_us == p_us)
			return;
	if (t->nplan == NAP_NPLAN)
		return;
	t->plan[t->nplan].k1 = (u8)k1;
	t->plan[t->nplan].k2 = (u8)k2;
	t->plan[t->nplan].p_us = p_us;
	t->plan[t->nplan].r_us = 0;
	t->nplan++;
}

void nap_tab_driver(struct nap_tables *t, const struct nap_drvst *st, int n)
{
	/* the profiles' weights; c, the unit, is 1 W */
	static const float lam[2] = { NAP_RHO_BAL_MILLI * 1e-3f, NAP_RHO_PERF_MILLI * 1e-3f };
	float P[NAP_LS], w[NAP_LS], gain[NAP_LS], sw;
	int k, d, b, i, j, cx;

	__builtin_memset(t, 0, sizeof(*t));
	n = n < NAP_LS ? n : NAP_LS;
	d = n - 1;
	t->magic = NAP_TAB_MAGIC;
	t->size = NAP_TAB_BYTES;
	t->nst = (u8)n;
	t->lam_unit = 1.0f;
	/* each state saves over the one before what breaks even at its residency */
	gain[0] = 0.0f;
	for (k = 1; k < n; k++) {
		float dl = (float)st[k].lat_us - (float)st[k - 1].lat_us;

		gain[k] = dl > 0.0f ? dl / (float)(st[k].res_us ? st[k].res_us : 1) : 0.0f;
	}
	P[d] = 0.0f;
	for (k = d; k > 0; k--)
		P[k - 1] = P[k] + gain[k];
	for (k = 0; k < n; k++) {
		t->st_lat[k] = st[k].lat_us;
		w[k] = (float)st[k].lat_us;
	}
	sw = d >= 1 ? w[1] : 0.0f;
	/* no domain saving known: the first state is the breakpoint */
	t->nbrk = 1;
	t->brk[0] = 1;
	/* the plans, in gen_tables8.py's order */
	if (d >= 1) {
		tab_add(t, 1, NAP_NOPROMO, 1);
		/*
		 * POLL, then state 1, at the break-even (ski rental, gen_tables8.py
		 * promote_at()): the extra wakeup and state 1's exit, priced at
		 * each profile, paid back by the power saved; none earlier than
		 * the first bin's time (it is state 1 held plus a wakeup)
		 */
		for (j = 0; j < 2 && P[0] > P[1]; j++) {
			float p = (sw + w[1] + lam[j] * (float)st[1].lat_us) / (P[0] - P[1]);

			if (p < 1.0e6f && (float)(u32)(p + 0.5f) > nap_rep[0])
				tab_add(t, 0, (u32)(p + 0.5f), 1);
		}
	}
	for (k = 2; k < n; k++)		/* the states whose own power saves (1 %) */
		if (P[k - 1] - P[k] >= 0.01f)
			tab_add(t, k, NAP_NOPROMO, k);
	tab_add(t, d, NAP_NOPROMO, d);
	for (i = 0; i < t->nplan; i++) {
		const struct nap_plan *pl = &t->plan[i];

		for (b = 0; b < NAP_PB; b++) {
			float tb = nap_rep[b], p = (float)pl->p_us, e;
			bool late = pl->p_us != NAP_NOPROMO && tb > p;
			int ke = late ? pl->k2 : pl->k1;

			e = late ? P[pl->k1] * p + P[pl->k2] * (tb - p) + w[pl->k1] + sw :
				   P[pl->k1] * tb;
			t->E[i][b] = e + w[ke];
			/*
			 * The driver states a bound on the exit, not the exit:
			 * the spread of a uniform delay below it, so that a
			 * prewake pays for its lead (sqrt 12 = 3.4641)
			 */
			for (cx = 0; cx < NAP_NCTX; cx++) {
				t->X[cx][i][b] = t->TX[cx][i][b] = ke ? (float)st[ke].lat_us : 0.0f;
				t->TS[cx][i][b] = t->TX[cx][i][b] * (1.0f / 3.4641016f);
			}
		}
	}
	t->p_poll = P[0];
}

void nap_fpu_setup(void)
{
	int k;

	for (k = 0; k < NAP_AB; k++)
		nap_ae[k] = (float)nap_aedge(k) * 1e-3f;
	nap_ae[NAP_AB] = 1.0e30f;
	for (k = 0; k < NAP_ABP; k++) {
		nap_aw[k] = k < NAP_AB - 1 ? nap_ae[k + 1] - nap_ae[k] : 0.0f;
		nap_ael[k] = k < NAP_AB ? nap_ae[k] : 1.0e30f;
		nap_aeu[k] = k < NAP_AB ? nap_ae[k + 1] : 1.0e30f;
	}
}

static float nap_abs(float x)
{
	return x < 0.0f ? -x : x;
}

static float nap_asum(const float *v, int n)
{
	float s = 0.0f;
	int i;

	for (i = 0; i < n; i++)
		s += nap_abs(v[i]);
	return s;
}

/* largest difference relative to the largest value of the array */
static float nap_rel(const float *a, const float *b, int n)
{
	float d = 0.0f, m = 1e-6f;
	int i;

	for (i = 0; i < n; i++) {
		if (nap_abs(a[i] - b[i]) > d)
			d = nap_abs(a[i] - b[i]);
		if (nap_abs(a[i]) > m)
			m = nap_abs(a[i]);
	}
	return d / m;
}

static float nap_gold(float v, float g)
{
	return nap_abs(v - g) / (nap_abs(g) + 1e-6f);
}

void nap_fpu_check(const struct nap_fpu_ops *ops, struct nap_tables *tab,
		   struct nap_model *a, struct nap_model *b, struct nap_check *c)
{
	static const u32 gold_plans[NAP_NPLAN] = NAP_GOLD_PLANS;
	const struct nap_fpu_ops *ref = &nap_fpu_scalar;
	u32 s = NAP_CHECK_SEED, hist[NAP_NPLAN] = { };
	struct nap_in in;
	struct nap_end en;
	struct nap_out oa, ob;
	float e = 0.0f, v;
	int i;

	nap_fpu_setup();
	nap_tab_driver(tab, nap_st_drv, NAP_ST_NDRV);
	/* a spread of the exit at the timer, which the driver does not give */
	for (i = 0; i < NAP_NCTX * NAP_NPLAN * NAP_PBP; i++)
		(&tab->TS[0][0][0])[i] = 0.3f * (&tab->TX[0][0][0])[i];
	ref->init(a, 1);
	ops->init(b, 1);
	c->plan_diff = 0;
	c->n = NAP_CHECK_N;
	for (i = 0; i < NAP_CHECK_N; i++) {
		nap_st_gen(&s, &in, &en);
		ref->plan(a, &in, tab, ~0u, &oa);
		hist[oa.plan]++;
		if (ops != ref) {
			ops->plan(b, &in, tab, ~0u, &ob);
			c->plan_diff += oa.plan != ob.plan;
			ops->learn(b, &in, &en, 10000);
		}
		ref->learn(a, &in, &en, 10000);
	}
	c->sum_w1 = nap_asum(&a->W1[0][0], NAP_NF * NAP_HID);
	c->sum_w2 = nap_asum(&a->W2[0][0], NAP_HID * NAP_NO);
	c->sum_r = nap_asum(a->ren[0].r, NAP_AB) + nap_asum(a->ren[1].r, NAP_AB);
	for (i = 0; i < NAP_NPLAN; i++)
		c->plans[i] = hist[i];
	if (ops == ref) {
		/* the reference against what the user-space build made */
		e = nap_gold(c->sum_w1, NAP_GOLD_W1);
		v = nap_gold(c->sum_w2, NAP_GOLD_W2);
		e = v > e ? v : e;
		v = nap_gold(c->sum_r, NAP_GOLD_R);
		e = v > e ? v : e;
		for (i = 0; i < NAP_NPLAN; i++)
			if (hist[i] > gold_plans[i] + 2 || hist[i] + 2 < gold_plans[i])
				c->plan_diff++;
	} else {
		e = nap_rel(&a->W1[0][0], &b->W1[0][0], NAP_NF * NAP_HID);
		v = nap_rel(&a->W2[0][0], &b->W2[0][0], NAP_HID * NAP_NO);
		e = v > e ? v : e;
		for (i = 0; i < NAP_SRC; i++) {
			v = nap_rel(a->ren[i].r, b->ren[i].r, NAP_AB);
			e = v > e ? v : e;
		}
	}
	c->err = e;
	c->err_ppm = e < 1.0f ? (u32)(e * 1e6f) : 1000000;
}
