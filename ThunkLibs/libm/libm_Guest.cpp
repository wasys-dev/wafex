// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|libm
$end_info$
*/

#define _GNU_SOURCE 1
#include <math.h>

#include "common/Guest.h"

#include "thunkgen_guest_libm.inl"

extern "C" {
__attribute__((visibility("default"))) int __signgam = 0;
extern __attribute__((weak, alias("__signgam"), visibility("default"))) int signgam;

double lgamma(double value) noexcept {
  return fexfn_pack_lgamma_r(value, &signgam);
}

float lgammaf(float value) noexcept {
  return fexfn_pack_lgammaf_r(value, &signgam);
}
}

// glibc keeps compatibility versions for symbols whose default ABI was
// updated after GLIBC_2.2.5. The guest wrappers currently share the same
// implementation across those symbol versions.
#define FEX_LIBM_COMPAT_VERSION(name, default_version) \
  __asm__(".symver " #name "," #name "@GLIBC_2.2.5"); \
  __asm__(".symver " #name "," #name "@@" #default_version)
FEX_LIBM_COMPAT_VERSION(exp, GLIBC_2.29);
FEX_LIBM_COMPAT_VERSION(expf, GLIBC_2.27);
FEX_LIBM_COMPAT_VERSION(exp2, GLIBC_2.29);
FEX_LIBM_COMPAT_VERSION(exp2f, GLIBC_2.27);
FEX_LIBM_COMPAT_VERSION(fmod, GLIBC_2.38);
FEX_LIBM_COMPAT_VERSION(fmodf, GLIBC_2.38);
FEX_LIBM_COMPAT_VERSION(hypot, GLIBC_2.35);
FEX_LIBM_COMPAT_VERSION(hypotf, GLIBC_2.35);
FEX_LIBM_COMPAT_VERSION(lgamma, GLIBC_2.23);
FEX_LIBM_COMPAT_VERSION(lgammaf, GLIBC_2.23);
FEX_LIBM_COMPAT_VERSION(log, GLIBC_2.29);
FEX_LIBM_COMPAT_VERSION(logf, GLIBC_2.27);
FEX_LIBM_COMPAT_VERSION(log2, GLIBC_2.29);
FEX_LIBM_COMPAT_VERSION(log2f, GLIBC_2.27);
FEX_LIBM_COMPAT_VERSION(pow, GLIBC_2.29);
FEX_LIBM_COMPAT_VERSION(powf, GLIBC_2.27);
#undef FEX_LIBM_COMPAT_VERSION

LOAD_LIB(libm)
