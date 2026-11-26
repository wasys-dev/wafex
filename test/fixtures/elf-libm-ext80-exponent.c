// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fenv.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

_Static_assert(sizeof(long double) == 16 && LDBL_MANT_DIG == 64, "x87 long double ABI");

static int (*volatile integer_exponent)(long double) = ilogbl;
static long double (*volatile floating_exponent)(long double) = logbl;

union extended {
  struct { uint64_t significand; uint16_t sign_exponent; } raw;
  long double value;
};

enum { X87_DENORMAL = 2 };
#define RAW(significand_, exponent_) {.raw = {UINT64_C(significand_), exponent_}}
#define VALUE(value_) {.value = value_}

static uint16_t x87_status(void) {
  uint16_t status;
  __asm__ volatile("fnstsw %0" : "=m"(status));
  return status;
}

static uint16_t x87_control(void) {
  uint16_t control;
  __asm__ volatile("fnstcw %0" : "=m"(control));
  return control;
}

static uint32_t sse_status(void) {
  uint32_t status;
  __asm__ volatile("stmxcsr %0" : "=m"(status));
  return status;
}

static void prepare(uint16_t control, uint32_t sse) {
  __asm__ volatile("fnclex\n\tfldcw %0\n\tldmxcsr %1" : : "m"(control), "m"(sse) : "memory");
}

int main(void) {
  static const struct {
    union extended input, floating;
    int integer;
    unsigned integer_flags, floating_flags;
    int preserve_nan_sign;
  } cases[] = {
    {VALUE(0x1.23456p-32L), VALUE(-32), -32, 0, 0, 0},
    {VALUE(1.625L), VALUE(0), 0, 0, 0, 0},
    {VALUE(LDBL_MAX), VALUE(16383), 16383, 0, 0, 0},
    {VALUE(LDBL_MIN), VALUE(-16382), -16382, 0, 0, 0},
    {RAW(1, 0), VALUE(-16445), -16445, X87_DENORMAL, X87_DENORMAL, 0},
    {RAW(0x100000001, 0), VALUE(-16413), -16413, X87_DENORMAL, X87_DENORMAL, 0},
    {RAW(0x7fffffffffffffff, 0), VALUE(-16383), -16383, X87_DENORMAL, X87_DENORMAL, 0},
    {RAW(0x8000000000000001, 0), VALUE(-16382), -16382, X87_DENORMAL, X87_DENORMAL, 0},
    {VALUE(0), VALUE(-INFINITY), FP_ILOGB0, 0, FE_DIVBYZERO, 0},
    {VALUE(INFINITY), VALUE(INFINITY), INT_MAX, 0, 0, 0},
    {RAW(0xc000000000004321, 0x7fff), RAW(0xc000000000004321, 0x7fff), FP_ILOGBNAN, FE_INVALID, 0, 1},
    {RAW(0x8000000000004321, 0x7fff), RAW(0xc000000000004321, 0x7fff), FP_ILOGBNAN, FE_INVALID, FE_INVALID, 1},
    {RAW(1, 0x3fff), RAW(0xc000000000000000, 0xffff), FP_ILOGBNAN, FE_INVALID, FE_INVALID, 0},
    {RAW(0, 0x7fff), RAW(0xc000000000000000, 0xffff), FP_ILOGBNAN, FE_INVALID, FE_INVALID, 0},
    {RAW(1, 0x7fff), RAW(0xc000000000000000, 0xffff), FP_ILOGBNAN, FE_INVALID, FE_INVALID, 0},
  };

  const uint16_t saved_control = x87_control();
  const uint32_t saved_sse = sse_status();
  for (unsigned mode = 0; mode < 4; ++mode) {
    const uint16_t control = 0x037f | (mode << 10);
    const uint32_t sse = 0x1f80 | (((mode + 1) & 3) << 13) | FE_OVERFLOW;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
      for (unsigned negative = 0; negative < 2; ++negative) {
        const uint16_t sign = negative << 15;
        union extended input = cases[i].input, expected = cases[i].floating;
        input.raw.sign_exponent |= sign;
        if (cases[i].preserve_nan_sign) {
          expected.raw.sign_exponent |= sign;
        }
        const int exceptional = cases[i].integer == INT_MIN || cases[i].integer == INT_MAX;

        prepare(control, sse);
        const uint16_t top = x87_status() & 0x3800;
        errno = E2BIG;
        const int integer = integer_exponent(input.value);
        if (integer != cases[i].integer || errno != (exceptional ? EDOM : E2BIG) ||
            (x87_status() & 0x38ffu) != (top | cases[i].integer_flags) ||
            x87_control() != control || sse_status() != (sse | (exceptional ? FE_INVALID : 0))) {
          fprintf(stderr, "ilogbl case %u sign %u rounding %u\n", i, negative, mode);
          return 1;
        }

        prepare(control, sse);
        errno = E2BIG;
        const union extended floating = {.value = floating_exponent(input.value)};
        if (floating.raw.significand != expected.raw.significand ||
            floating.raw.sign_exponent != expected.raw.sign_exponent ||
            errno != E2BIG || (x87_status() & 0x38ffu) != (top | cases[i].floating_flags) ||
            x87_control() != control || sse_status() != sse) {
          fprintf(stderr, "logbl case %u sign %u rounding %u\n", i, negative, mode);
          return 2;
        }
      }
    }
  }
  prepare(saved_control, saved_sse);
  puts("LIBM_EXT80_EXPONENT_THUNK_OK");
  return 7;
}
