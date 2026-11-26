// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

_Static_assert(sizeof(long double) == 16 && LDBL_MANT_DIG == 64, "x87 long double ABI");
static long double (*volatile square_root)(long double) = sqrtl;

union extended {
  struct { uint64_t significand; uint16_t sign_exponent; } raw;
  long double value;
};

enum { DENORMAL = 2 };
#define RAW(significand_, exponent_) {.raw = {UINT64_C(significand_), exponent_}}
#define VALUE(value_) {.value = value_}
#define INDEFINITE RAW(0xc000000000000000, 0xffff)

static uint16_t x87_status(void) {
  uint16_t word;
  __asm__ volatile("fnstsw %0" : "=m"(word));
  return word;
}

static uint16_t x87_control(void) {
  uint16_t word;
  __asm__ volatile("fnstcw %0" : "=m"(word));
  return word;
}

static uint32_t sse_status(void) {
  uint32_t word;
  __asm__ volatile("stmxcsr %0" : "=m"(word));
  return word;
}

static void prepare(uint16_t control, uint32_t mxcsr) {
  __asm__ volatile("fnclex\n\tfldcw %0\n\tldmxcsr %1" : : "m"(control), "m"(mxcsr) : "memory");
}

int main(void) {
  static const struct {
    union extended input, nearest, upward;
    int error, x87_flags, sse_flags;
  } cases[] = {
    {VALUE(0), VALUE(0), VALUE(0), E2BIG, 0, 0},
    {VALUE(-0.0L), VALUE(-0.0L), VALUE(-0.0L), E2BIG, 0, 0},
    {VALUE(4), VALUE(2), VALUE(2), E2BIG, 0, 0},
    {VALUE(2), RAW(0xb504f333f9de6484, 0x3fff), RAW(0xb504f333f9de6485, 0x3fff), E2BIG, FE_INEXACT, 0},
    {RAW(0x8000000000000001, 0x3fff), VALUE(1), RAW(0x8000000000000001, 0x3fff), E2BIG, FE_INEXACT, 0},
    {VALUE(0x1p12000L), VALUE(0x1p6000L), VALUE(0x1p6000L), E2BIG, 0, 0},
    {VALUE(INFINITY), VALUE(INFINITY), VALUE(INFINITY), E2BIG, 0, 0},
    {VALUE(-1), INDEFINITE, INDEFINITE, EDOM, 0, FE_INVALID},
    {VALUE(-INFINITY), INDEFINITE, INDEFINITE, EDOM, 0, FE_INVALID},
    {RAW(1, 0), RAW(0xb504f333f9de6484, 0x1fe0), RAW(0xb504f333f9de6485, 0x1fe0), E2BIG, DENORMAL | FE_INEXACT, 0},
    {RAW(1, 0x8000), INDEFINITE, INDEFINITE, EDOM, DENORMAL, FE_INVALID},
    {RAW(0x8000000000000000, 0), VALUE(0x1p-8191L), VALUE(0x1p-8191L), E2BIG, DENORMAL, 0},
    {RAW(0xc000000000004321, 0xffff), RAW(0xc000000000004321, 0xffff), RAW(0xc000000000004321, 0xffff), E2BIG, 0, 0},
    {RAW(0x8000000000004321, 0xffff), RAW(0xc000000000004321, 0xffff), RAW(0xc000000000004321, 0xffff), E2BIG, FE_INVALID, 0},
  };
  const uint16_t saved_control = x87_control();
  const uint32_t saved_mxcsr = sse_status();
  for (unsigned mode = 0; mode < 4; ++mode) {
    const uint16_t control = 0x037f | (mode << 10);
    // Give SSE a different rounding mode, and preserve its unrelated sticky bit.
    const uint32_t mxcsr = 0x1f80 | (((mode + 1) & 3) << 13) | FE_DIVBYZERO;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
      const union extended expected = mode == 2 ? cases[i].upward : cases[i].nearest;
      prepare(control, mxcsr);
      const uint16_t top = x87_status() & 0x3800;
      errno = E2BIG;
      const union extended result = {.value = square_root(cases[i].input.value)};
      if (result.raw.significand != expected.raw.significand || result.raw.sign_exponent != expected.raw.sign_exponent ||
          errno != cases[i].error || (x87_status() & 0x38ffu) != (top | (unsigned)cases[i].x87_flags) ||
          x87_control() != control || sse_status() != (mxcsr | (unsigned)cases[i].sse_flags)) {
        fprintf(stderr, "sqrtl case %u rounding %u\n", i, mode);
        return 1;
      }
    }
  }
  prepare(saved_control, saved_mxcsr);
  puts("LIBM_SQRTL_THUNK_OK");
  return 7;
}
