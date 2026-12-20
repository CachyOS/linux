# SPDX-License-Identifier: GPL-2.0-only
#
# Makefile for the Nap cpuidle governor
#

obj-$(CONFIG_CPU_IDLE_GOV_NAP) += cpuidle_gov_nap.o

cpuidle_gov_nap-y := nap.o nap_fpu.o nap_fpu_scalar.o nap_fpu_sse2.o \
		     nap_fpu_avx2.o nap_fpu_avx512.o

# The kernel builds with -mno-sse -mno-sse2 -mno-avx -msoft-float
# -mno-80387 -mno-fp-ret-in-387.  Only the nap_fpu*.o files use floating
# point, inside kernel_fpu_begin()/kernel_fpu_end(): the flags are removed
# for them and their instruction set added.
#
# nap.o keeps the normal kernel flags (no FPU/SSE), so that the compiler
# cannot emit SSE instructions in the governor's callbacks, which would
# corrupt the user's FPU registers.  Do not add FPU flags for nap.o.
#
# One implementation per SIMD level, all built from nap_fpu_impl.h:
# nap_fpu_scalar (no vectorisation, the reference), _sse2, _avx2 (+FMA),
# _avx512; nap_fpu.c holds what they share.
FPU_KILL_FLAGS := -mno-sse -mno-sse2 -mno-mmx -mno-avx -mno-3dnow \
		  -mno-sse4a -msoft-float -mno-80387 -mno-fp-ret-in-387

CFLAGS_REMOVE_nap_fpu.o        += $(FPU_KILL_FLAGS)
CFLAGS_REMOVE_nap_fpu_scalar.o += $(FPU_KILL_FLAGS)
CFLAGS_REMOVE_nap_fpu_sse2.o   += $(FPU_KILL_FLAGS)
CFLAGS_REMOVE_nap_fpu_avx2.o   += $(FPU_KILL_FLAGS)
CFLAGS_REMOVE_nap_fpu_avx512.o += $(FPU_KILL_FLAGS)

CFLAGS_nap_fpu.o        += $(CC_FLAGS_FPU)
CFLAGS_nap_fpu_scalar.o += $(CC_FLAGS_FPU) -fno-tree-vectorize -fno-tree-slp-vectorize
CFLAGS_nap_fpu_sse2.o   += $(CC_FLAGS_FPU)
CFLAGS_nap_fpu_avx2.o   += $(CC_FLAGS_FPU) -mavx -mavx2 -mfma
CFLAGS_nap_fpu_avx512.o += $(CC_FLAGS_FPU) -mavx -mavx2 -mfma -mavx512f -mprefer-vector-width=512
