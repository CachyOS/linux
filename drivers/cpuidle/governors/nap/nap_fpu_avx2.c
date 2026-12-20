// SPDX-License-Identifier: GPL-2.0
/* avx2 implementation: 8-lane vectors (flags set in the Makefile). */
#define NAP_VL 8
#define NAP_SYM(n) nap_avx2_##n
#include "nap_fpu_impl.h"

const struct nap_fpu_ops nap_fpu_avx2 = {
	.name = "avx2",
	.init = nap_avx2_init,
	.learn = nap_avx2_learn,
	.plan = nap_avx2_plan,
};
