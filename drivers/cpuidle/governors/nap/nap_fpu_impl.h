/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The FPU side of nap v0.7: the arrival model and the planner.  One body for
 * every instruction set: the including file defines NAP_VL (floats per
 * vector: 1 for the scalar reference, 4, 8, 16) and NAP_SYM(name).  GCC
 * vector extensions, lowered by the compiler to SSE2 / AVX2+FMA / AVX-512
 * by the flags of the including file (no <immintrin.h> in the kernel).
 * Plain C, no kernel calls: sim/ builds the same files in user space.
 *
 * Arrival model.  What ends an idle period early is the first external
 * arrival: a device interrupt or a wakeup sent by another CPU.  Each source
 * s has a hazard r_s(age) over the time since its last arrival on this CPU
 * (a renewal process), learned as events over exposure per age bin with
 * exponential forgetting.  A small network corrects it: the hazard of s at
 * time t into the period is r_s(age_s + t) exp(c[s][bin(t)]), with c from 16
 * inputs known at entry (the ages, the EWMA and spread of each source's
 * gaps, how the last periods ended, the previous period, the timer
 * horizon).  Both are trained on the censored log-likelihood of each period:
 * an arrival of s at x scores log(rate of s at x) - sum over the sources of
 * the integrated rate to x; a period that ends otherwise (the CPU's own
 * timer, the tick, the governor) scores only the second term.
 *
 * Planner.  Integrating the hazard over the planning bins up to the timer
 * gives the probability p_b of an arrival in bin b and the probability S
 * that the timer comes first.  The cost of a plan is
 *
 *     sum_b p_b (E_b + lambda u_b X_b)  +  S (E_h + lambda' TX_h)
 *
 * with E, X the energy and exit latency of a period ending in bin b (X per
 * exit latency context at entry), u_b the chance that a
 * user task waits for that wakeup (learned per source), and for the timer
 * either the exit latency at lambda times its user share or, when that is
 * dearer than POLL, a prewake that pays POLL power for the same time.
 */
#include "nap.h"

#define NAP_GAMMA	0.998f	/* forgetting per period: half-life ~350 periods */
#ifndef NAP_BETA
#define NAP_BETA	0.05f	/* prior events per bin, at the mean rate */
#endif
#define NAP_AGE0_US	4.0e6f	/* a source never seen: as if 4 s ago */
#ifndef NAP_BATCH
#define NAP_BATCH	16	/* recompute the rates every this many periods */
#endif
#define NAP_HOR_MAX	1.0e6f
#define NAP_BIG		1.0e30f

#if defined(NAP_PROF) && !defined(__KERNEL__)
#include <x86intrin.h>
extern unsigned long long nap_prof[16];
#define PROF(i) do { unsigned long long _t = __rdtsc(); nap_prof[i] += _t - _p; _p = _t; } while (0)
#define PROF0 unsigned long long _p = __rdtsc()
#else
#define PROF(i) do { } while (0)
#define PROF0 do { } while (0)
#endif

typedef float vf __attribute__((vector_size(NAP_VL * 4)));
typedef s32 vi __attribute__((vector_size(NAP_VL * 4)));

static inline vf ld(const float *p)
{
	vf v;

	__builtin_memcpy(&v, p, sizeof(v));
	return v;
}

static inline void st(float *p, vf v)
{
	__builtin_memcpy(p, &v, sizeof(v));
}

static inline vf splat(float x)
{
	return (vf){ } + x;
}

static inline vf vsel(vi m, vf a, vf b)
{
	return (vf)(((vi)a & m) | ((vi)b & ~m));
}

/* the 8-lane gather: GCC and clang name the same instruction differently */
#ifdef __clang__
#define NAP_GATHER8(src, base, idx, mask) \
	__builtin_ia32_gatherd_ps256((vf)(src), (base), (vi)(idx), (vf)(mask), 4)
#else
#define NAP_GATHER8(src, base, idx, mask) \
	__builtin_ia32_gathersiv8sf((src), (base), (idx), (mask), 4)
#endif

/* base[idx[i]] for each lane */
static inline vf vgather(const float *base, vi idx)
{
#if NAP_VL == 16 && defined(__AVX512F__)
	return __builtin_ia32_gathersiv16sf((vf){ }, base, idx, 0xffff, 4);
#elif NAP_VL == 8 && defined(__AVX2__)
	return NAP_GATHER8((vf){ }, base, idx, (vf)((vi){ } - 1));
#else
	vf r;
	int i;

	for (i = 0; i < NAP_VL; i++)
		r[i] = base[idx[i]];
	return r;
#endif
}

/*
 * Lane shuffles.  NAP_SHUF2(a, b, i...): lane k of the result is lane i_k of
 * a (i < N) or of b (i >= N).  NAP_SHUF1(a, i...): lane k is lane i_k of a.
 * GCC spells these __builtin_shuffle with a (vi) mask, clang
 * __builtin_shufflevector with constant indices.
 */
#ifdef __clang__
#define NAP_SHUF2(a, b, ...) __builtin_shufflevector(a, b, __VA_ARGS__)
#define NAP_SHUF1(a, ...) __builtin_shufflevector(a, a, __VA_ARGS__)
#else
#define NAP_SHUF2(a, b, ...) __builtin_shuffle(a, b, (vi){ __VA_ARGS__ })
#define NAP_SHUF1(a, ...) __builtin_shuffle(a, (vi){ __VA_ARGS__ })
#endif

/* inclusive prefix sum across the lanes */
static inline vf vscan(vf v)
{
	const vf z = { };

#if NAP_VL >= 4
#if NAP_VL == 4
	v += NAP_SHUF2(v, z, 4, 0, 1, 2);
	v += NAP_SHUF2(v, z, 4, 4, 0, 1);
#elif NAP_VL == 8
	v += NAP_SHUF2(v, z, 8, 0, 1, 2, 3, 4, 5, 6);
	v += NAP_SHUF2(v, z, 8, 8, 0, 1, 2, 3, 4, 5);
	v += NAP_SHUF2(v, z, 8, 8, 8, 8, 0, 1, 2, 3);
#else
	v += NAP_SHUF2(v, z, 16, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14);
	v += NAP_SHUF2(v, z, 16, 16, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13);
	v += NAP_SHUF2(v, z, 16, 16, 16, 16, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11);
	v += NAP_SHUF2(v, z, 16, 16, 16, 16, 16, 16, 16, 16, 0, 1, 2, 3, 4, 5, 6, 7);
#endif
#endif
	(void)z;
	return v;
}

/* the sum of the lanes, as a tree of halves down to 4, then in order */
static inline float hsum(vf v)
{
	int i;
	float s = 0.0f;

#if NAP_VL == 16
	v += NAP_SHUF1(v, 8, 9, 10, 11, 12, 13, 14, 15, 8, 9, 10, 11, 12, 13, 14, 15);
	v += NAP_SHUF1(v, 4, 5, 6, 7, 4, 5, 6, 7, 4, 5, 6, 7, 4, 5, 6, 7);
#elif NAP_VL == 8
	v += NAP_SHUF1(v, 4, 5, 6, 7, 4, 5, 6, 7);
#endif
	for (i = 0; i < (NAP_VL < 4 ? NAP_VL : 4); i++)
		s += v[i];
	return s;
}

/* ---------------- math, without libm ---------------- */

/* exp, to ~2 ulp; 0 below -87 */
static inline vf vexp(vf x)
{
	vi tiny = x < splat(-87.0f), n;
	vf t, nf, r, p;

	x = vsel(x > splat(88.0f), splat(88.0f), x);
	x = vsel(tiny, splat(0.0f), x);
	t = x * 1.44269504f;
	n = __builtin_convertvector(t + vsel(t >= splat(0.0f), splat(0.5f),
					     splat(-0.5f)), vi);
	nf = __builtin_convertvector(n, vf);
	r = x - nf * 0.693145752f - nf * 1.42860677e-6f;
	p = 1.0f + r * (1.0f + r * (0.5f + r * (0.166666667f + r *
		(0.0416666667f + r * (0.00833333333f + r * 0.00138888889f)))));
	p = p * (vf)((n + 127) << 23);
	return vsel(tiny, splat(0.0f), p);
}

static inline vf vtanh(vf x)
{
	x = vsel(x > splat(9.0f), splat(9.0f), x);
	x = vsel(x < splat(-9.0f), splat(-9.0f), x);
	return 1.0f - 2.0f / (vexp(2.0f * x) + 1.0f);
}

static inline vf vclip(vf x, float lo, float hi)
{
	x = vsel(x < splat(lo), splat(lo), x);
	return vsel(x > splat(hi), splat(hi), x);
}

static inline float sexp(float x)
{
	vf v = vexp(splat(x));

	return v[0];
}

union nap_fu { float f; u32 u; };

static inline float slog2(float x)
{
	union nap_fu v = { .f = x };
	int e;
	float m, t, t2;

	if (x <= 0.0f)
		return -126.0f;
	e = (int)((v.u >> 23) & 255) - 127;
	v.u = (v.u & 0x007fffff) | 0x3f800000;
	m = v.f;			/* [1, 2) */
	if (m > 1.41421356f) {
		m *= 0.5f;
		e++;
	}
	t = (m - 1.0f) / (m + 1.0f);
	t2 = t * t;
	/* ln m = 2 (t + t^3/3 + t^5/5 + t^7/7 + t^9/9) */
	return (float)e + 2.88539008f * t * (1.0f + t2 * (0.333333333f + t2 *
		(0.2f + t2 * (0.142857143f + t2 * 0.111111111f))));
}

static inline float smin(float a, float b)
{
	return a < b ? a : b;
}

/*
 * The standard normal quantile z with P(Z < z) = q, and its density there,
 * once per plan (Abramowitz and Stegun 26.2.23, within 4.5e-4); q is kept
 * within [1e-6, 1 - 1e-6].
 */
static __attribute__((__noinline__)) float sprobit(float q, float *phi)
{
	float r = q < 0.5f ? q : 1.0f - q, t, z;

	r = r > 1e-6f ? r : 1e-6f;
	t = sexp(0.5f * 0.693147181f * slog2(-2.0f * 0.693147181f * slog2(r)));
	z = t - (2.515517f + t * (0.802853f + t * 0.010328f)) /
		(1.0f + t * (1.432788f + t * (0.189269f + t * 0.001308f)));
	z = q < 0.5f ? -z : z;
	*phi = 0.398942280f * sexp(-0.5f * z * z);
	return z;
}

/* ---------------- renewal hazard ---------------- */

static void rates(struct nap_ren *h)
{
	float bg = NAP_BETA * h->g;
	float mean = (h->N + bg) / (h->T + bg * 1e4f);	/* prior: 1 per 10 ms */
	vf vb = splat(bg), vt = splat(bg / mean);
	int k;

	float c = 0.0f;

	/* the rates, and C as the sum of rate x width over the bins below */
	for (k = 0; k < NAP_ABP; k += NAP_VL) {
		vf r = (ld(&h->n[k]) + vb) / (ld(&h->t[k]) + vt);
		vf rw = r * ld(&nap_aw[k]), in = vscan(rw) + c;

		st(&h->r[k], r);
		st(&h->C[k], in - rw);
		c = in[NAP_VL - 1];
	}
}

/*
 * sweep() over the planning bins, b = 0 .. NAP_PBP - 1 (0 past NAP_PB): the
 * integral of r over [a + e[b], a + min(e[b + 1], lim)).  With G(u) = C[k] +
 * r[k] (u - edge k), it is G at the upper edge minus G at the lower one,
 * taken as (C difference) + (r d difference): within one age bin the C
 * terms cancel exactly, and across bins C differs little, so float holds.
 * The age bin and its edge are read off u in ns, where the edges are the
 * float values with only the top two mantissa bits set.
 */
static void sweep_g(const struct nap_ren *h, float a, float lim, int hb,
		    float *out)
{
	float cg[NAP_PBP + 16], rd[NAP_PBP + 16];
	vf va = splat(a), vl = splat(lim);
	/* edges past hb + 1 are all at a + lim: their bins hold 0 */
	int b, ne = (hb + 2 + NAP_VL - 1) / NAP_VL * NAP_VL;

	if (ne > NAP_PBP)
		ne = NAP_PBP;
	for (b = 0; b < ne; b += NAP_VL) {
		vf e = ld(&nap_pbe[b]);
		vf ns = (va + vsel(e < vl, e, vl)) * 1000.0f;
		vi bits = (vi)ns;
		vi k = 1 + (((bits >> 23) & 255) - 127 - 12) * 4 + ((bits >> 21) & 3);
		vi lo = ns < splat(4096.0f), hi = k > NAP_AB - 1;
		vf edge = vsel(hi, splat(4294967296.0f), (vf)(bits & ~0x1fffff));

		edge = vsel(lo, splat(0.0f), edge);
		k = (k & ~lo & ~hi) | ((NAP_AB - 1) & hi);
		st(&cg[b], vgather(h->C, k));
		st(&rd[b], vgather(h->r, k) * ((ns - edge) * 1e-3f));
	}
	cg[ne] = cg[ne - 1];
	rd[ne] = rd[ne - 1];
	for (b = 0; b < ne; b += NAP_VL)
		st(&out[b], (ld(&cg[b + 1]) - ld(&cg[b])) +
			    (ld(&rd[b + 1]) - ld(&rd[b])));
	for (; b < NAP_PBP; b += NAP_VL)
		st(&out[b], splat(0.0f));
}

/*
 * The age bin of u (us) and u's offset into it (ns), read off u in ns as
 * sweep_g() does: the edges are the floats with two mantissa bits.
 */
static inline int abin_k(float u, float *d_ns)
{
	union nap_fu v = { .f = u * 1000.0f };
	int k = 1 + ((int)(v.u >> 23) - 127 - 12) * 4 + (int)((v.u >> 21) & 3);
	union nap_fu e = { .u = v.u & ~0x1fffffu };

	if (!(v.f >= 4096.0f)) {
		*d_ns = v.f;
		return 0;
	}
	if (k > NAP_AB - 1) {
		*d_ns = v.f - 4294967296.0f;
		return NAP_AB - 1;
	}
	*d_ns = v.f - e.f;
	return k;
}

/* the integral of r over [u0, u1], as sweep_g() takes it */
static inline float gint(const struct nap_ren *h, float u0, float u1)
{
	float d0, d1;
	int k0 = abin_k(u0, &d0), k1 = abin_k(u1, &d1);

	return (h->C[k1] - h->C[k0]) + (h->r[k1] * d1 - h->r[k0] * d0) * 1e-3f;
}

static void ren_update(struct nap_ren *h, float a, float x, bool event)
{
	float lo = a, hi = a + x, u;
	int k;

	h->g *= 1.0f / NAP_GAMMA;
	if (h->g > 1e12f) {
		vf f = splat(1.0f / h->g);

		for (k = 0; k < NAP_ABP; k += NAP_VL) {
			st(&h->n[k], ld(&h->n[k]) * f);
			st(&h->t[k], ld(&h->t[k]) * f);
		}
		h->N *= f[0];
		h->T *= f[0];
		h->g = 1.0f;
	}
	/*
	 * The exposure: each age bin gets its overlap with [lo, hi), a vector
	 * of bins at a time over the bins the period spans (the bin lookup
	 * may be one off at an edge: one bin of margin each side).
	 */
	{
		int k0 = abin_k(lo, &u) - 1, k1 = abin_k(hi, &u) + 1;
		vf vlo = splat(lo), vhi = splat(hi), vg = splat(h->g);

		k0 = (k0 > 0 ? k0 : 0) & ~(NAP_VL - 1);
		for (k = k0; k <= k1 && k < NAP_ABP; k += NAP_VL) {
			vf u0 = ld(&nap_ael[k]), u1 = ld(&nap_aeu[k]);
			vf ov = vsel(u1 < vhi, u1, vhi) - vsel(u0 > vlo, u0, vlo);

			ov = vsel(ov > splat(0.0f), ov, splat(0.0f));
			st(&h->t[k], ld(&h->t[k]) + ov * vg);
		}
	}
	h->T += x * h->g;
	if (event) {
		h->n[abin_k(hi, &u)] += h->g;
		h->N += h->g;
	}
	if (++h->pend >= NAP_BATCH) {
		h->pend = 0;
		rates(h);
	}
}

/* ---------------- the correction network ---------------- */

static u32 nrand(u32 *s)
{
	u32 x = *s ? *s : 0x9e3779b9u;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*s = x;
	return x;
}

/* roughly N(0, 1): the sum of three uniforms on (-1, 1) */
static float gauss(u32 *s)
{
	float v = 0.0f;
	int i;

	for (i = 0; i < 3; i++)
		v += (float)(nrand(s) >> 8) * (2.0f / 16777216.0f) - 1.0f;
	return v;
}

static void NAP_SYM(init)(struct nap_model *m, u32 seed)
{
	int i, j, s;

	__builtin_memset(m, 0, sizeof(*m));
	m->seed = seed;
	for (i = 0; i < NAP_NF; i++)
		for (j = 0; j < NAP_HID; j++)
			m->W1[i][j] = gauss(&m->seed) * 0.25f;	/* 1/sqrt(16) */
	for (s = 0; s < NAP_SRC; s++) {
		m->ren[s].g = 1.0f;
		rates(&m->ren[s]);
	}
	m->inited = true;
}

static inline float us(u64 ns)
{
	return (float)(s64)ns * 1e-3f;	/* < 2^63: the signed conversion is one instruction */
}

static inline float age(const struct nap_in *in, int s)
{
	return smin(us(in->age_ns[s]), NAP_AGE0_US);
}

static void features(const struct nap_in *in, float *x)
{
	int s, i = 0;

	for (s = 0; s < NAP_SRC; s++) {
		x[i++] = (float)in->lg_q16[s] * (1.0f / 65536.0f / 22.0f);
		x[i++] = (float)in->ew_lg[s] * (1.0f / 1024.0f / 22.0f);
		x[i++] = (float)in->ew_dv[s] * (1.0f / 1024.0f / 4.0f);
		x[i++] = (float)in->cnt[s] * (1.0f / 16.0f);
		x[i++] = in->prev_kind == s ? 1.0f : 0.0f;
	}
	x[i++] = (float)in->lg_q16[2] * (1.0f / 65536.0f / 22.0f);
	x[i++] = in->prev_kind == 2 ? 1.0f : 0.0f;
	x[i++] = in->prev_kind == 3 ? 1.0f : 0.0f;
	x[i++] = (float)in->lg_q16[3] * (1.0f / 65536.0f / 22.0f);
	x[i++] = (float)in->cnt[2] * (1.0f / 16.0f);
	x[i++] = (float)in->nhist * (1.0f / 16.0f);
}

/* h = tanh(x W1 + b1), c = h W2 + b2, e = exp(clip(c)) */
static void forward(const struct nap_model *m, const float *x, float *h,
		    float *c, float *e)
{
	int i, j, o;

	for (j = 0; j < NAP_HID; j += NAP_VL) {
		vf a = ld(&m->b1[j]);

		for (i = 0; i < NAP_NF; i++)
			a += x[i] * ld(&m->W1[i][j]);
		st(&h[j], vtanh(a));
	}
	for (o = 0; o < NAP_NO; o += NAP_VL) {
		vf a = ld(&m->b2[o]);

		for (j = 0; j < NAP_HID; j++)
			a += h[j] * ld(&m->W2[j][o]);
		st(&c[o], a);
		st(&e[o], vexp(vclip(a, -8.0f, 8.0f)));
	}
}

/* c = x Wl + bl, e = exp(clip(c)) */
static void forward_lin(const struct nap_model *m, const float *x, float *c,
			float *e)
{
	int i, o;

	for (o = 0; o < NAP_NO; o += NAP_VL) {
		vf a = ld(&m->bl[o]);

		for (i = 0; i < NAP_NF; i++)
			a += x[i] * ld(&m->Wl[i][o]);
		st(&c[o], a);
		st(&e[o], vexp(vclip(a, -8.0f, 8.0f)));
	}
}

/* the correction of the period, by the method it was planned with */
static void correct(const struct nap_model *m, const struct nap_in *in,
		    float *x, float *h, float *c, float *e)
{
	int o;

	switch (in->corr) {
	case NAP_CORR_LIN:
		features(in, x);
		forward_lin(m, x, c, e);
		break;
	case NAP_CORR_NONE:
		for (o = 0; o < NAP_NO; o += NAP_VL) {
			st(&c[o], splat(0.0f));
			st(&e[o], splat(1.0f));
		}
		break;
	default:
		features(in, x);
		forward(m, x, h, c, e);
	}
}

/*
 * The planning bin of x (us): the largest b < NAP_PB with nap_pb[b] <= x.
 * Half octaves from 32 us to 65536 us: read off the float's exponent and
 * whether its mantissa is past sqrt 2, then checked against the table.
 */
static inline int pbin(float x)
{
	union nap_fu v = { .f = x };
	int b;

	if (!(x >= nap_pb[1]))
		return 0;
	if (x >= nap_pb[NAP_PB - 1])
		return NAP_PB - 1;
	if (x >= 65536.0f) {
		b = 23;
	} else {
		b = 1 + 2 * ((int)((v.u >> 23) & 255) - 127 - 5) +
		    ((v.u & 0x007fffff) >= 0x003504f3u);	/* mantissa >= sqrt 2 */
	}
	while (b < NAP_PB - 1 && nap_pb[b + 1] <= x)
		b++;
	while (b > 0 && nap_pb[b] > x)
		b--;
	return b;
}

/*
 * One period has ended: score it (stats), take one SGD step of the network
 * on its log-likelihood, then add it to the renewal histograms.  The
 * network's step uses the renewal rates the period was planned with.
 */
static void NAP_SYM(learn)(struct nap_model *m, const struct nap_in *in,
			   const struct nap_end *en, u32 lr_micro)
{
	float xb[NAP_NF], hb[NAP_HID], cb[NAP_NO], ebuf[NAP_NO], g[NAP_NO];
	float gh[NAP_HID], W[NAP_SRC][NAP_PBP], Wc[NAP_NO], d;
	const float *x = xb, *h = hb, *c = cb, *e = ebuf;
	float xu = us(en->x_ns), lam[NAP_SRC], ll_r, ll_n;
	float lr = (float)lr_micro * 1e-6f;
	vf Lr = { }, Ln = { };
	int s, b, i, j, eb, pbx;
	bool reuse;

	PROF0;
	if (!m->inited)
		NAP_SYM(init)(m, m->seed);
	if (xu <= 0.0f)
		xu = 0.01f;
	/*
	 * Without a correction nothing below needs the integrals: only the
	 * log-likelihood statistics do, and a sample of 1 in 16 serves them.
	 */
	if (in->corr == NAP_CORR_NONE && (m->n_learn++ & 15)) {
		m->cache.valid = false;
		goto renewal;
	}
	if (in->corr == NAP_CORR_NONE)
		m->n_learn--;
	pbx = pbin(xu);
	eb = pbx < NAP_NB - 1 ? pbx : NAP_NB - 1;
	reuse = m->cache.valid && xu <= m->cache.hor;
	for (s = 0; s < NAP_SRC; s++) {
		const struct nap_ren *hs = &m->ren[s];
		float a = age(in, s);

		if (reuse) {
			/* the plan's bins below x */
			for (b = 0; b < NAP_PBP; b += NAP_VL)
				st(&W[s][b], ld(&m->cache.H[s][b]));
			for (b = pbx + 1; b < NAP_PB; b++)
				W[s][b] = 0.0f;
		} else {
			sweep_g(hs, a, xu, pbx, W[s]);
		}
		/* the bin of x anew, to x even past the last edge */
		W[s][pbx] = gint(hs, a + nap_pb[pbx], a + xu);
		for (b = 0; b < NAP_NB; b++)
			Wc[s * NAP_NB + b] = W[s][b];
		for (b = NAP_NB; b <= pbx; b++)
			Wc[s * NAP_NB + NAP_NB - 1] += W[s][b];
		lam[s] = hs->r[abin_k(a + xu, &d)];
	}
	PROF(8);
	if (reuse) {
		x = m->cache.x;
		h = m->cache.h;
		c = m->cache.c;
		e = m->cache.e;
	} else {
		correct(m, in, xb, hb, cb, ebuf);
	}
	m->cache.valid = false;
	for (i = 0; i < NAP_NO; i += NAP_VL) {
		vf w = ld(&Wc[i]), we = w * ld(&e[i]);

		Lr += w;
		Ln += we;
		st(&g[i], we + 1e-3f * ld(&c[i]));	/* keep the correction small */
	}
	if (en->src >= 0)
		g[en->src * NAP_NB + eb] -= 1.0f;
	/*
	 * The log-likelihood is only a statistic: the kernel samples it, 1
	 * period in 16; the replay (sim) takes every period.
	 */
#ifdef __KERNEL__
	if (!(m->n_learn & 15))
#endif
	{
		ll_r = -hsum(Lr);
		ll_n = -hsum(Ln);
		if (en->src >= 0) {
			ll_r += slog2(lam[0] + lam[1]) * 0.693147181f;
			ll_n += slog2(lam[0] * e[eb] + lam[1] * e[NAP_NB + eb]) *
				0.693147181f;
		}
		ll_r = ll_r < -1000.0f ? -1000.0f : ll_r;
		ll_n = ll_n < -1000.0f ? -1000.0f : ll_n;
		m->ll_ren_m += ((s32)(ll_r * 1000.0f) - m->ll_ren_m) / 256;
		m->ll_nn_m += ((s32)(ll_n * 1000.0f) - m->ll_nn_m) / 256;
		m->ll_ren = ll_r;
		m->ll_nn = ll_n;
	}
	m->n_learn++;
	PROF(9);

	if (lr > 0.0f && in->corr == NAP_CORR_LIN) {
		for (i = 0; i < NAP_NF; i++) {
			float k = lr * x[i];

			if (x[i] == 0.0f)	/* one-hot and count inputs: often 0 */
				continue;
			for (j = 0; j < NAP_NO; j += NAP_VL)
				st(&m->Wl[i][j], ld(&m->Wl[i][j]) - k * ld(&g[j]));
		}
		for (j = 0; j < NAP_NO; j += NAP_VL)
			st(&m->bl[j], ld(&m->bl[j]) - lr * ld(&g[j]));
	} else if (lr > 0.0f && in->corr == NAP_CORR_NN) {
		for (j = 0; j < NAP_HID; j++) {
			vf a = { };

			for (i = 0; i < NAP_NO; i += NAP_VL)
				a += ld(&m->W2[j][i]) * ld(&g[i]);
			gh[j] = hsum(a) * (1.0f - h[j] * h[j]);
		}
		for (j = 0; j < NAP_HID; j++) {
			float k = lr * h[j];

			for (i = 0; i < NAP_NO; i += NAP_VL)
				st(&m->W2[j][i], ld(&m->W2[j][i]) - k * ld(&g[i]));
		}
		for (i = 0; i < NAP_NO; i += NAP_VL)
			st(&m->b2[i], ld(&m->b2[i]) - lr * ld(&g[i]));
		for (i = 0; i < NAP_NF; i++) {
			float k = lr * x[i];

			if (x[i] == 0.0f)
				continue;
			for (j = 0; j < NAP_HID; j += NAP_VL)
				st(&m->W1[i][j], ld(&m->W1[i][j]) - k * ld(&gh[j]));
		}
		for (j = 0; j < NAP_HID; j += NAP_VL)
			st(&m->b1[j], ld(&m->b1[j]) - lr * ld(&gh[j]));
	}
	PROF(10);
renewal:
	for (s = 0; s < NAP_SRC; s++)
		ren_update(&m->ren[s], age(in, s), xu, en->src == s);
	PROF(11);
}

/* ---------------- the planner ---------------- */

static void NAP_SYM(plan)(struct nap_model *m, const struct nap_in *in,
			  const struct nap_tables *T, u32 plan_mask,
			  struct nap_out *out)
{
	float Hs[NAP_SRC][NAP_PBP], ce[NAP_PBP], cum[NAP_PBP + 1], nx[NAP_PBP + 1];
	float pb[NAP_PBP], ub[NAP_PBP];
	const float *e = m->cache.e;
	vf exv = { };
	float hor = smin(us(in->hor_ns), NAP_HOR_MAX), surv, lam, ut, z, kz, ex = 0;
	float lamx[NAP_LK];
	int xc[NAP_LK], nxc = 0;
	float pu0 = (float)in->pu_q8[0] * (1.0f / 256.0f);
	float pu1 = (float)in->pu_q8[1] * (1.0f / 256.0f);
	float pu2 = (float)in->pu_q8[2] * (1.0f / 256.0f);
	float best = NAP_BIG, tk;
	int s, b, p, hb, nb, c = in->ctx < NAP_NCTX ? in->ctx : 0;

	PROF0;
	if (!m->inited)
		NAP_SYM(init)(m, m->seed);
	lam = (float)in->rho_milli * 1e-3f * T->lam_unit;
	/*
	 * The price of the delay this CPU's state adds to the others' wakeups,
	 * per class of the CPU woken; only the classes woken at all are summed
	 */
	for (s = 0; s < in->ncls && s < NAP_LK; s++)
		if (in->uw_hz[s]) {
			lamx[nxc] = lam * (float)in->uw_hz[s] * 1e-6f;
			xc[nxc++] = s;
		}
	/* the correction, the features and its inputs go straight to the cache */
	correct(m, in, m->cache.x, m->cache.h, m->cache.c, m->cache.e);
	PROF(0);
	hb = pbin(hor);
	for (s = 0; s < NAP_SRC; s++)
		sweep_g(&m->ren[s], age(in, s), hor, hb, m->cache.H[s]);
	PROF(1);
	/* the correction of bin b is that of min(b, NAP_NB - 1) */
	for (s = 0; s < NAP_SRC; s++) {
		__builtin_memcpy(ce, &e[s * NAP_NB], NAP_NB * sizeof(float));
		for (b = NAP_NB; b < NAP_PBP; b++)
			ce[b] = e[s * NAP_NB + NAP_NB - 1];
		for (b = 0; b < NAP_PBP; b += NAP_VL)
			st(&Hs[s][b], ld(&m->cache.H[s][b]) * ld(&ce[b]));
	}
	m->cache.hor = hor;
	m->cache.valid = true;
	PROF(2);
	/*
	 * Bins past hb hold no hazard (the horizon ends in hb): only the
	 * vectors up to nb are computed; past them pb is 0 and cum constant.
	 */
	nb = (hb + 1 + NAP_VL - 1) / NAP_VL * NAP_VL;
	/* the user share per bin; the cumulative hazard at the bin edges */
	cum[0] = 0.0f;
	for (b = 0; b < nb; b += NAP_VL) {
		vf h0 = ld(&Hs[0][b]), h1 = ld(&Hs[1][b]), ht = h0 + h1;
		vi ok = ht > splat(1e-30f);

		st(&ub[b], vsel(ok, (h0 * pu0 + h1 * pu1) / vsel(ok, ht, splat(1.0f)),
				splat(0.0f)));
		st(&cum[b + 1], vscan(ht) + cum[b]);
	}
	/* nx[b] = P(no arrival before edge b); pb[b] = nx[b] - nx[b + 1] */
	nx[0] = 1.0f;
	for (b = 0; b < nb; b += NAP_VL)
		st(&nx[b + 1], vexp(-ld(&cum[b + 1])));
	for (b = 0; b < nb; b += NAP_VL) {
		vf q = ld(&nx[b]) - ld(&nx[b + 1]);
		vf rp = ld(&nap_repp[b]);

		st(&pb[b], q);
		st(&ub[b], q * lam * ld(&ub[b]));	/* now the weight of X */
		exv += q * vsel(rp < splat(hor), rp, splat(hor));
	}
	ex = hsum(exv);
	surv = nx[nb];
	PROF(3);
	/* P(no arrival before the tick) */
	tk = in->tick_ns ? us(in->tick_ns) : NAP_BIG;
	out->p_tick_q8 = 256;
	if (tk < nap_pb[NAP_PB]) {
		float f, c0, c1;

		b = pbin(tk);
		f = (tk - nap_pb[b]) * nap_pbw_inv[b];
		c0 = cum[b < nb ? b : nb];
		c1 = cum[b + 1 < nb ? b + 1 : nb];
		out->p_tick_q8 = (u32)(256.0f * sexp(-(c0 + f * (c1 - c0))));
	}
	PROF(4);
	/*
	 * The CPU's own timer, if nothing comes first.  Its exit latency X
	 * (mean TX, deviation TS) is priced ut per us late; a prewake that
	 * leads by l pays T->p_poll per us it polls, so it costs
	 * p_poll E[(l - X)+] + ut E[(X - l)+], least where P(X > l) =
	 * p_poll / (p_poll + ut): l = TX + z TS, at a cost of
	 * (p_poll + ut) phi(z) TS for a normal X.  Without a prewake the
	 * cost is ut TX; the better of the two counts.
	 */
	ut = lam * pu2;
	z = sprobit(ut / (ut + T->p_poll + 1e-9f), &kz);
	kz *= ut + T->p_poll;
	out->plan = 0;
	for (p = 0; p < T->nplan; p++) {
		const float *E = T->E[p], *X = T->X[c][p];
		vf a = { };
		float v, xt = 0.0f, tx = T->TX[c][p][hb], ts = T->TS[c][p][hb];
		int j;

		if (!(plan_mask & (1u << p)))
			continue;
		for (b = 0; b < nb; b += NAP_VL)
			a += ld(&pb[b]) * ld(&E[b]) + ld(&ub[b]) * ld(&X[b]);
		for (j = 0; j < nxc; j++) {
			const float *XD = T->XD[xc[j]][p];
			vf lx = splat(lamx[j]);

			for (b = 0; b < nb; b += NAP_VL)
				a += ld(&pb[b]) * lx * ld(&XD[b]);
			xt += lamx[j] * XD[hb];
		}
		/* the delay after the exit (TA) is the user's, prewake or not */
		v = hsum(a) + surv * (E[hb] + xt +
				      (tx + z * ts > 0.0f ? smin(ut * tx, kz * ts) : ut * tx) +
				      ut * T->TA[c][p][hb]);
		/*
		 * A plan must win by more than float noise: plans that share their
		 * tables up to the horizon tie exactly in value, and the summation
		 * order (which differs per SIMD width) must not pick between them.
		 * The value is a small difference of terms up to ~1e5 uJ, so the
		 * noise is absolute, ~1e-7 of those: within 0.01 uJ is a tie, and a
		 * tie goes to the lower index, the simpler plan.
		 */
		if (v < best - 0.01f) {
			best = v;
			out->plan = p;
		}
	}
	{
		float tx = T->TX[c][out->plan][hb], ts = T->TS[c][out->plan][hb];
		float l = tx + z * ts;

		out->prewake = l > 0.0f && kz * ts < ut * tx;
		out->lead_ns = out->prewake ? (u32)(l * 1000.0f) : 0;
	}
	out->exp_us = (u32)(ex + surv * hor);
	PROF(5);
}
