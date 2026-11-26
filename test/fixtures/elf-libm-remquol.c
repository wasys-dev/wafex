// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

_Static_assert(sizeof(long double) == 16 && LDBL_MANT_DIG == 64, "x87 long double ABI");
static long double (*volatile call_remquo)(long double, long double, int*) = remquol;

union extended {
  struct { uint64_t significand; uint16_t sign_exponent; } raw;
  long double value;
};

enum { DENORMAL = 2, UNTOUCHED = 0x12345678 };
#define VALUE(value_) {.value = value_}
#define RAW(significand_, exponent_) {.raw = {UINT64_C(significand_), exponent_}}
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
    union extended left, right, expected;
    int quotient, flags;
  } cases[] = {
    {VALUE(7), VALUE(2), VALUE(-1), 4, 0},
    {VALUE(5), VALUE(2), VALUE(1), 2, 0},
    {VALUE(-7), VALUE(2), VALUE(1), -4, 0},
    {VALUE(7), VALUE(-2), VALUE(-1), -4, 0},
    {VALUE(-7), VALUE(-2), VALUE(1), 4, 0},
    {VALUE(3), VALUE(2), VALUE(-1), 2, 0},
    {VALUE(1), VALUE(2), VALUE(1), 0, 0},
    {VALUE(15), VALUE(2), VALUE(-1), 0, 0}, // glibc may write 8 rather than 0.
    {VALUE(-15), VALUE(2), VALUE(1), 0, 0},
    {VALUE(23), VALUE(2), VALUE(-1), 4, 0}, // Quotient 12, low three bits 4.
    {VALUE(-23), VALUE(2), VALUE(1), -4, 0},
    {VALUE(-4), VALUE(2), VALUE(-0.0L), -2, 0},
    {VALUE(-0.0L), VALUE(-2), VALUE(-0.0L), 0, 0},
    {VALUE(0x1.0000000000000002p0L), VALUE(1), VALUE(0x1p-63L), 1, 0},
    {VALUE(0x1.0000000000000002p8192L), VALUE(5), VALUE(-2), 2, 0},
    {VALUE(-0x1.0000000000000002p8192L), VALUE(5), VALUE(2), -2, 0},
    {VALUE(-3.25L), VALUE(INFINITY), VALUE(-3.25L), 0, 0},
    {RAW(1, 0), VALUE(2), RAW(1, 0), 0, DENORMAL},
    {RAW(1, 0), RAW(1, 0), VALUE(0), 1, DENORMAL},
    {VALUE(7), VALUE(-0.0L), INDEFINITE, UNTOUCHED, FE_INVALID},
    {VALUE(-INFINITY), VALUE(2), INDEFINITE, UNTOUCHED, FE_INVALID},
    {VALUE(INFINITY), RAW(1, 0), INDEFINITE, UNTOUCHED, FE_INVALID | DENORMAL},
    {RAW(0xc000000000000123, 0x7fff), VALUE(0), RAW(0xc000000000000123, 0x7fff), UNTOUCHED, 0},
    {VALUE(INFINITY), RAW(0xc000000000000789, 0xffff), RAW(0xc000000000000789, 0xffff), UNTOUCHED, 0},
    {VALUE(7), RAW(0x8000000000000456, 0xffff), RAW(0xc000000000000456, 0xffff), UNTOUCHED, FE_INVALID},
    {RAW(0xc000000000000123, 0x7fff), RAW(0x8000000000000456, 0xffff),
     RAW(0xc000000000000123, 0x7fff), UNTOUCHED, FE_INVALID},
  };
  const uint16_t saved_control = x87_control();
  const uint32_t saved_mxcsr = sse_status();
  for (unsigned mode = 0; mode < 4; ++mode) {
    const uint16_t control = 0x037f | (mode << 10);
    const uint32_t mxcsr = 0x1f80 | (mode << 13) | FE_DIVBYZERO;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
      struct { uint32_t before; int quotient; uint32_t after; } destination = {0x87654321, UNTOUCHED, 0x12345678};
      prepare(control, mxcsr);
      const uint16_t before = x87_status();
      errno = E2BIG;
      const union extended result = {.value = call_remquo(cases[i].left.value, cases[i].right.value, &destination.quotient)};
      const int q = destination.quotient;
      const int expected_q = cases[i].quotient;
      const int bad_quotient = expected_q == UNTOUCHED ? q != UNTOUCHED : q == UNTOUCHED || q % 8 != expected_q;
      if (result.raw.significand != cases[i].expected.raw.significand || result.raw.sign_exponent != cases[i].expected.raw.sign_exponent ||
          bad_quotient || destination.before != 0x87654321 || destination.after != 0x12345678 ||
          errno != E2BIG || (x87_status() & 0x38ffu) != ((before & 0x3800u) | (unsigned)cases[i].flags) ||
          x87_control() != control || sse_status() != mxcsr) {
        fprintf(stderr, "remquol case %u rounding %u quotient %d\n", i, mode, q);
        return 1;
      }
    }
  }
  prepare(saved_control, saved_mxcsr);
  puts("LIBM_REMQUOL_THUNK_OK");
  return 7;
}
