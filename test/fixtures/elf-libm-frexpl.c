// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

_Static_assert(sizeof(long double) == 16 && LDBL_MANT_DIG == 64, "x87 long double ABI");
static long double (*volatile split)(long double, int*) = frexpl;

union extended {
  struct { uint64_t significand; uint16_t sign_exponent; } raw;
  long double value;
};

enum { DENORMAL = 2 };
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

static int check(union extended input, union extended expected, int exponent, unsigned flags,
                 uint16_t control, uint32_t mxcsr) {
  struct { uint32_t before; int exponent; uint32_t after; } destination = {0x87654321, 0x12345678, 0x12345678};
  prepare(control, mxcsr);
  const uint16_t top = x87_status() & 0x3800;
  errno = E2BIG;
  const union extended result = {.value = split(input.value, &destination.exponent)};
  return result.raw.significand == expected.raw.significand && result.raw.sign_exponent == expected.raw.sign_exponent &&
         destination.exponent == exponent && destination.before == 0x87654321 && destination.after == 0x12345678 &&
         errno == E2BIG && (x87_status() & 0x38ffu) == (top | flags) && x87_control() == control && sse_status() == mxcsr;
}

int main(void) {
  static const struct {
    union extended input, expected;
    int exponent;
    unsigned flags;
  } cases[] = {
    {VALUE(0), VALUE(0), 0, 0},
    {VALUE(1), VALUE(0.5L), 1, 0},
    {VALUE(13.625L), VALUE(0.8515625L), 4, 0},
    {RAW(0x8000000000000001, 0x3fff), RAW(0x8000000000000001, 0x3ffe), 1, 0},
    {VALUE(0x1p12000L), VALUE(0.5L), 12001, 0},
    {RAW(0xffffffffffffffff, 0x7ffe), RAW(0xffffffffffffffff, 0x3ffe), 16384, 0},
    {VALUE(0x1p-16382L), VALUE(0.5L), -16381, 0},
    {RAW(1, 0), VALUE(0.5L), -16444, DENORMAL},
    {RAW(0x100000001, 0), RAW(0x8000000080000000, 0x3ffe), -16412, DENORMAL},
    {RAW(0x7fffffffffffffff, 0), RAW(0xfffffffffffffffe, 0x3ffe), -16382, DENORMAL},
    {RAW(0x8000000000000001, 0), RAW(0x8000000000000001, 0x3ffe), -16381, DENORMAL},
    {VALUE(INFINITY), VALUE(INFINITY), 0, 0},
    {RAW(0xc000000000004321, 0x7fff), RAW(0xc000000000004321, 0x7fff), 0, 0},
    {RAW(0x8000000000004321, 0x7fff), RAW(0xc000000000004321, 0x7fff), 0, FE_INVALID},
    {RAW(1, 0x7fff), RAW(0xc000000000000000, 0xffff), 0, FE_INVALID},
  };
  const uint16_t saved_control = x87_control();
  const uint32_t saved_mxcsr = sse_status();
  for (unsigned mode = 0; mode < 4; ++mode) {
    const uint16_t control = 0x037f | (mode << 10);
    const uint32_t mxcsr = 0x1f80 | (((mode + 1) & 3) << 13) | FE_DIVBYZERO;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
      for (unsigned negative = 0; negative < 2; ++negative) {
        const uint16_t sign = negative << 15;
        union extended input = cases[i].input, expected = cases[i].expected;
        input.raw.sign_exponent |= sign;
        expected.raw.sign_exponent |= sign;
        if (!check(input, expected, cases[i].exponent, cases[i].flags, control, mxcsr)) {
          fprintf(stderr, "frexpl case %u sign %u rounding %u\n", i, negative, mode);
          return 1;
        }
      }
    }
  }
  // With x87 PC=53, glibc's subnormal normalization rounds upward here.
  const union extended largest_subnormal = RAW(0x7fffffffffffffff, 0);
  if (!check(largest_subnormal, (union extended){.value = 0.5L}, -16381,
             DENORMAL | FE_INEXACT, 0x027f, 0x1f84)) {
    return 2;
  }
  prepare(saved_control, saved_mxcsr);
  puts("LIBM_FREXPL_THUNK_OK");
  return 7;
}
