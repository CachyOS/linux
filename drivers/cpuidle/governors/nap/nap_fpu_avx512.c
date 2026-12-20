// SPDX-License-Identifier: GPL-2.0
/* avx512 implementation: 16-lane vectors (flags set in the Makefile). */
#define NAP_VL 16
#define NAP_SYM(n) nap_avx512_##n
#include "nap_fpu_impl.h"

const struct nap_fpu_ops nap_fpu_avx512 = {
	.name = "avx512",
	.init = nap_avx512_init,
	.learn = nap_avx512_learn,
	.plan = nap_avx512_plan,
};
