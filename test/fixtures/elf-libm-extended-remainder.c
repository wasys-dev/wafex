// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

_Static_assert(sizeof(long double) == 16 && LDBL_MANT_DIG == 64, "x87 long double ABI");
static long double (*volatile operations[])(long double, long double) = {fmodl, remainderl};

union extended {
  struct { uint64_t significand; uint16_t sign_exponent; } raw;
  long double value;
};

enum { DENORMAL = 2 };
#define INDEFINITE {.raw = {UINT64_C(0xc000000000000000), 0xffff}}
#define VALUE(value_) {.value = value_}
#define RAW(significand_, exponent_) {.raw = {UINT64_C(significand_), exponent_}}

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
    union extended left, right, modulo, remainder;
    int error, flags;
  } cases[] = {
    {VALUE(7), VALUE(2), VALUE(1), VALUE(-1), E2BIG, 0},
    {VALUE(5), VALUE(2), VALUE(1), VALUE(1), E2BIG, 0},
    {VALUE(-7), VALUE(2), VALUE(-1), VALUE(1), E2BIG, 0},
    {VALUE(7), VALUE(-2), VALUE(1), VALUE(-1), E2BIG, 0},
    {VALUE(-4), VALUE(2), VALUE(-0.0L), VALUE(-0.0L), E2BIG, 0},
    {VALUE(-0.0L), VALUE(2), VALUE(-0.0L), VALUE(-0.0L), E2BIG, 0},
    {VALUE(0x1.0000000000000002p0L), VALUE(1), VALUE(0x1p-63L), VALUE(0x1p-63L), E2BIG, 0},
    // A true native partial-remainder chain with a nonzero final answer.
    {VALUE(0x1.0000000000000002p8192L), VALUE(5), VALUE(3), VALUE(-2), E2BIG, 0},
    {VALUE(-0x1.0000000000000002p8192L), VALUE(5), VALUE(-3), VALUE(2), E2BIG, 0},
    {VALUE(-3.25L), VALUE(INFINITY), VALUE(-3.25L), VALUE(-3.25L), E2BIG, 0},
    {VALUE(1), VALUE(-0.0L), INDEFINITE, INDEFINITE, EDOM, 0},
    {VALUE(INFINITY), VALUE(2), INDEFINITE, INDEFINITE, EDOM, 0},
    {VALUE(-INFINITY), VALUE(INFINITY), INDEFINITE, INDEFINITE, EDOM, 0},
    {RAW(1, 0), VALUE(2), RAW(1, 0), RAW(1, 0), E2BIG, DENORMAL},
    {VALUE(INFINITY), RAW(1, 0), INDEFINITE, INDEFINITE, EDOM, DENORMAL},
    {RAW(0xc000000000000123, 0x7fff), VALUE(0),
     RAW(0xc000000000000123, 0x7fff), RAW(0xc000000000000123, 0x7fff), E2BIG, 0},
    {VALUE(INFINITY), RAW(0xc000000000000789, 0xffff),
     RAW(0xc000000000000789, 0xffff), RAW(0xc000000000000789, 0xffff), E2BIG, 0},
    {VALUE(7), RAW(0x8000000000000456, 0xffff),
     RAW(0xc000000000000456, 0xffff), RAW(0xc000000000000456, 0xffff), E2BIG, FE_INVALID},
    {RAW(0xc000000000000123, 0x7fff), RAW(0x8000000000000456, 0xffff),
     RAW(0xc000000000000123, 0x7fff), RAW(0xc000000000000123, 0x7fff), E2BIG, FE_INVALID},
    {RAW(0xc000000000000123, 0x7fff), RAW(1, 0),
     RAW(0xc000000000000123, 0x7fff), RAW(0xc000000000000123, 0x7fff), E2BIG, DENORMAL},
  };
  const uint16_t saved_control = x87_control();
  const uint32_t saved_mxcsr = sse_status();
  for (unsigned mode = 0; mode < 4; ++mode) {
    const uint16_t control = 0x037f | (mode << 10);
    const uint32_t mxcsr = 0x1f80 | (mode << 13) | FE_DIVBYZERO;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
      for (unsigned op = 0; op < 2; ++op) {
        const union extended expected = op ? cases[i].remainder : cases[i].modulo;
        prepare(control, mxcsr);
        const uint16_t before = x87_status();
        errno = E2BIG;
        const union extended result = {.value = operations[op](cases[i].left.value, cases[i].right.value)};
        const uint32_t expected_mxcsr = mxcsr | (cases[i].error == EDOM ? FE_INVALID : 0);
        if (result.raw.significand != expected.raw.significand || result.raw.sign_exponent != expected.raw.sign_exponent ||
            errno != cases[i].error || (x87_status() & 0x38ffu) != ((before & 0x3800u) | (unsigned)cases[i].flags) ||
            x87_control() != control || sse_status() != expected_mxcsr) {
          fprintf(stderr, "extended remainder case %u op %u rounding %u\n", i, op, mode);
          return 1;
        }
      }
    }
  }
  prepare(saved_control, saved_mxcsr);
  puts("LIBM_EXTENDED_REMAINDER_THUNK_OK");
  return 7;
}
