// SPDX-License-Identifier: GPL-2.0
/*
 * Scalar implementation: one-lane vectors, no vectorisation.  It is the
 * reference the other implementations are checked against at boot.
 */
#define NAP_VL 1
#define NAP_SYM(n) nap_scalar_##n
#include "nap_fpu_impl.h"

const struct nap_fpu_ops nap_fpu_scalar = {
	.name = "scalar",
	.init = nap_scalar_init,
	.learn = nap_scalar_learn,
	.plan = nap_scalar_plan,
};
