// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fenv.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

_Static_assert(sizeof(long double) == 16 && LDBL_MANT_DIG == 64, "x87 long double ABI");
static long double (*volatile split)(long double, long double*) = modfl;

union extended {
  struct { uint64_t significand; uint16_t sign_exponent; } raw;
  long double value;
};

#define RAW(significand_, exponent_) {.raw = {UINT64_C(significand_), exponent_}}
#define VALUE(value_) {.value = value_}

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

static int equals(union extended value, union extended expected) {
  return value.raw.significand == expected.raw.significand && value.raw.sign_exponent == expected.raw.sign_exponent;
}

int main(void) {
  static const struct {
    union extended input, fraction, integral;
    unsigned flags;
  } cases[] = {
    {VALUE(0), VALUE(0), VALUE(0), 0},
    {RAW(1, 0), RAW(1, 0), VALUE(0), 0},
    {RAW(0x7fffffffffffffff, 0), RAW(0x7fffffffffffffff, 0), VALUE(0), 0},
    {RAW(0x8000000000000001, 0), RAW(0x8000000000000001, 0), VALUE(0), 0},
    {VALUE(0x1.fffffffffffffffep-1L), VALUE(0x1.fffffffffffffffep-1L), VALUE(0), 0},
    {VALUE(1), VALUE(0), VALUE(1), 0},
    {VALUE(0x1.0000000000000002p0L), VALUE(0x1p-63L), VALUE(1), 0},
    {VALUE(13.625L), VALUE(0.625L), VALUE(13), 0},
    {RAW(0xffffffffffffffff, 0x403d), VALUE(0.5L), RAW(0xfffffffffffffffe, 0x403d), 0},
    {RAW(0xffffffffffffffff, 0x403e), VALUE(0), RAW(0xffffffffffffffff, 0x403e), 0},
    {VALUE(LDBL_MAX), VALUE(0), VALUE(LDBL_MAX), 0},
    {VALUE(INFINITY), VALUE(0), VALUE(INFINITY), 0},
    {RAW(0xc000000000004321, 0x7fff), RAW(0xc000000000004321, 0x7fff), RAW(0xc000000000004321, 0x7fff), 0},
    {RAW(0x8000000000004321, 0x7fff), RAW(0xc000000000004321, 0x7fff), RAW(0xc000000000004321, 0x7fff), FE_INVALID},
    {RAW(1, 0x7fff), RAW(0xc000000000000000, 0xffff), RAW(0xc000000000000000, 0xffff), FE_INVALID},
    {RAW(0, 0x7fff), VALUE(0), RAW(0xc000000000000000, 0xffff), FE_INVALID},
    {RAW(1, 0x3ffe), RAW(1, 0x3ffe), VALUE(0), 0},
    {RAW(1, 0x3fff), RAW(0xc000000000000000, 0xffff), RAW(0, 0x3fff), FE_INVALID},
    {RAW(0, 0x3fff), VALUE(0), RAW(0, 0x3fff), 0},
    {RAW(1, 0x403e), VALUE(0), RAW(1, 0x403e), 0},
    {RAW(1, 0x403f), VALUE(0), RAW(0xc000000000000000, 0xffff), FE_INVALID},
  };

  const uint16_t saved_control = x87_control();
  const uint32_t saved_mxcsr = sse_status();
  for (unsigned mode = 0; mode < 4; ++mode) {
    const uint16_t control = 0x037f | (mode << 10);
    const uint32_t mxcsr = 0x1f80 | (((mode + 1) & 3) << 13) | FE_DIVBYZERO;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
      for (unsigned negative = 0; negative < 2; ++negative) {
        const uint16_t sign = negative << 15;
        union extended input = cases[i].input, fraction = cases[i].fraction, integral = cases[i].integral;
        input.raw.sign_exponent |= sign;
        fraction.raw.sign_exponent |= sign;
        integral.raw.sign_exponent |= sign;
        struct {
          uint64_t before[2];
          union extended integral;
          uint64_t after[2];
        } destination = {{23, 42}, VALUE(-1), {37, 19}};
        prepare(control, mxcsr);
        const uint16_t top = x87_status() & 0x3800;
        errno = E2BIG;
        const union extended result = {.value = split(input.value, &destination.integral.value)};
        if (!equals(result, fraction) || !equals(destination.integral, integral) ||
            destination.before[0] != 23 || destination.before[1] != 42 ||
            destination.after[0] != 37 || destination.after[1] != 19 ||
            errno != E2BIG || (x87_status() & 0x38ffu) != (top | cases[i].flags) ||
            x87_control() != control || sse_status() != mxcsr) {
          fprintf(stderr, "modfl case %u sign %u rounding %u\n", i, negative, mode);
          return 1;
        }
      }
    }
  }
  prepare(saved_control, saved_mxcsr);
  puts("LIBM_MODFL_THUNK_OK");
  return 7;
}
