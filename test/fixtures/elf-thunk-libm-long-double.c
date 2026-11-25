// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

_Static_assert(sizeof(long double) == 16 && LDBL_MANT_DIG == 64 && LDBL_MAX_EXP == 16384, "x87 long double ABI");

static long double (*volatile magnitude)(long double) = fabsl;
static long double (*volatile copy_sign)(long double, long double) = copysignl;
static int (*volatile classify)(long double) = __fpclassifyl;
static int (*volatile finite_impl)(long double) = __finitel;
static int (*volatile finite_api)(long double) = finitel;
static int (*volatile sign_bit)(long double) = __signbitl;
static int (*volatile is_signaling)(long double) = __issignalingl;

union extended {
  long double value;
  struct {
    uint64_t significand;
    uint16_t sign_exponent;
  } raw;
};

static const uint16_t sign_mask = UINT16_C(0x8000);
static const int sticky = FE_DIVBYZERO;

static int matching(union extended result, uint64_t significand, uint16_t sign_exponent) {
  return result.raw.significand == significand && result.raw.sign_exponent == sign_exponent &&
         errno == E2BIG && fetestexcept(FE_ALL_EXCEPT) == sticky;
}

int main(void) {
  static const struct {
    uint64_t significand;
    uint16_t exponent;
    int category, finite, signaling;
  } cases[] = {
    {UINT64_C(0x0000000000000000), 0x0000, FP_ZERO, 1, 0},
    {UINT64_C(0x0000000000000001), 0x0000, FP_SUBNORMAL, 1, 0},
    {UINT64_C(0x7fffffffffffffff), 0x0000, FP_SUBNORMAL, 1, 0},
    {UINT64_C(0x8000000000000001), 0x0000, FP_NORMAL, 1, 0}, // Pseudo-denormal.
    {UINT64_C(0x8000000000000000), 0x0001, FP_NORMAL, 1, 0},
    {UINT64_C(0x8000000000000001), 0x3fff, FP_NORMAL, 1, 0}, // Bit beyond binary64 precision.
    {UINT64_C(0xffffffffffffffff), 0x7ffe, FP_NORMAL, 1, 0},
    {UINT64_C(0x4000000000001234), 0x3fff, FP_NAN, 1, 1}, // Unnormal.
    {UINT64_C(0x0000000000000000), 0x7fff, FP_NAN, 0, 1}, // Pseudo-infinity.
    {UINT64_C(0x4000000000001234), 0x7fff, FP_NAN, 0, 1}, // Pseudo-NaN.
    {UINT64_C(0x8000000000000000), 0x7fff, FP_INFINITE, 0, 0},
    {UINT64_C(0x8000000000001234), 0x7fff, FP_NAN, 0, 1},
    {UINT64_C(0xc000000000001234), 0x7fff, FP_NAN, 0, 0},
  };
  if (feclearexcept(FE_ALL_EXCEPT) != 0) {
    return 1;
  }
  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  const uint32_t with_sticky = mxcsr | sticky;
  __asm__ volatile("ldmxcsr %0" : : "m"(with_sticky) : "memory");
  for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    for (unsigned sign = 0; sign < 2; ++sign) {
      const union extended x = {
        .raw = {.significand = cases[i].significand, .sign_exponent = cases[i].exponent | (sign ? sign_mask : 0)},
      };
      errno = E2BIG;
      if (classify(x.value) != cases[i].category || finite_impl(x.value) != cases[i].finite ||
          finite_api(x.value) != cases[i].finite || sign_bit(x.value) != (sign ? 0x200 : 0) ||
          is_signaling(x.value) != cases[i].signaling || errno != E2BIG || fetestexcept(FE_ALL_EXCEPT) != sticky) {
        fprintf(stderr, "x87 long double classification case %u sign %u\n", i, sign);
        return 2;
      }

      const union extended opposite_sign = {
        .raw = {.significand = x.raw.significand, .sign_exponent = x.raw.sign_exponent ^ sign_mask},
      };
      const union extended absolute = {.value = magnitude(x.value)};
      const union extended copied = {.value = copy_sign(x.value, opposite_sign.value)};
      if (!matching(absolute, x.raw.significand, cases[i].exponent) ||
          !matching(copied, x.raw.significand, opposite_sign.raw.sign_exponent)) {
        fprintf(stderr, "x87 long double return bits case %u sign %u\n", i, sign);
        return 3;
      }
    }
  }
  if (feclearexcept(FE_ALL_EXCEPT) != 0) {
    return 4;
  }
  puts("LIBM_LONG_DOUBLE_THUNK_OK");
  return 7;
}
