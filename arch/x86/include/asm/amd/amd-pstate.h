/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Public interface for the AMD P-state driver.
 */
#ifndef _ASM_X86_AMD_PSTATE_H_
#define _ASM_X86_AMD_PSTATE_H_

#include <linux/types.h>

#if IS_ENABLED(CONFIG_X86_AMD_PSTATE)
bool amd_pstate_cas_active(void);
#else
static inline bool amd_pstate_cas_active(void) { return false; }
#endif

#endif /* _ASM_X86_AMD_PSTATE_H_ */
