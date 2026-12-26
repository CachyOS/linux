// SPDX-License-Identifier: GPL-2.0
/* sse2 implementation: 4-lane vectors (flags set in the Makefile). */
#define NAP_VL 4
#define NAP_SYM(n) nap_sse2_##n
#include "nap_fpu_impl.h"

const struct nap_fpu_ops nap_fpu_sse2 = {
	.name = "sse2",
	.init = nap_sse2_init,
	.learn = nap_sse2_learn,
	.plan = nap_sse2_plan,
};
