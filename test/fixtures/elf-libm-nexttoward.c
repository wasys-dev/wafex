// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

_Static_assert(sizeof(long double) == 16 && LDBL_MANT_DIG == 64, "x87 long double ABI");
static double (*volatile advance64)(double, long double) = nexttoward;
static float (*volatile advance32)(float, long double) = nexttowardf;

union binary64 { uint64_t bits; double value; };
union binary32 { uint32_t bits; float value; };
union extended {
  struct { uint64_t significand; uint16_t sign_exponent; } raw;
  long double value;
};
enum { DENORMAL = 2 };

static uint16_t x87_status(void) {
  uint16_t value;
  __asm__ volatile("fnstsw %0" : "=m"(value));
  return value & 0x3f;
}

static uint32_t sse_status(void) {
  uint32_t value;
  __asm__ volatile("stmxcsr %0" : "=m"(value));
  return value;
}

static void baseline(uint32_t mxcsr, uint16_t control) {
  __asm__ volatile("fnclex\n\tfldcw %0\n\tldmxcsr %1" : : "m"(control), "m"(mxcsr) : "memory");
}

int main(void) {
  static const struct {
    uint64_t from64, want64;
    uint32_t from32, want32;
    union extended target64, target32;
    int error, sse, x87;
  } cases[] = {
    // A direction rounded to the source in the narrower format still steps.
    {0x3ff0000000000000, 0x3ff0000000000001, 0x3f800000, 0x3f800001,
     {.raw = {0x8000000000000400, 0x3fff}}, {.raw = {0x8000008000000000, 0x3fff}}, E2BIG, 0, 0},
    {0x3ff0000000000000, 0x3fefffffffffffff, 0x3f800000, 0x3f7fffff,
     {.raw = {UINT64_MAX, 0x3ffe}}, {.raw = {UINT64_MAX, 0x3ffe}}, E2BIG, 0, 0},
    {0xbff0000000000000, 0xbff0000000000001, 0xbf800000, 0xbf800001,
     {.raw = {0x8000000000000400, 0xbfff}}, {.raw = {0x8000008000000000, 0xbfff}}, E2BIG, 0, 0},
    {0x3ff0000000000000, 0x3ff0000000000000, 0x3f800000, 0x3f800000,
     {.value = 1}, {.value = 1}, E2BIG, 0, 0},
    {0, 0x8000000000000000, 0, 0x80000000, {.value = -0.0L}, {.value = -0.0L}, E2BIG, 0, 0},
    {0x8000000000000000, 0, 0x80000000, 0, {.value = 0}, {.value = 0}, E2BIG, 0, 0},
    {0, 0x8000000000000001, 0, 0x80000001,
     {.value = -1}, {.value = -1}, E2BIG, FE_UNDERFLOW | FE_INEXACT | DENORMAL, 0},
    {1, 0, 1, 0, {.value = 0}, {.value = 0}, ERANGE, FE_UNDERFLOW | FE_INEXACT | DENORMAL, DENORMAL},
    {0x0010000000000000, 0x000fffffffffffff, 0x00800000, 0x007fffff,
     {.value = 0}, {.value = 0}, ERANGE, FE_UNDERFLOW | FE_INEXACT, 0},
    {0x7fefffffffffffff, 0x7ff0000000000000, 0x7f7fffff, 0x7f800000,
     {.value = INFINITY}, {.value = INFINITY}, ERANGE, FE_OVERFLOW | FE_INEXACT, 0},
    {0x7ff0000000000000, 0x7fefffffffffffff, 0x7f800000, 0x7f7fffff,
     {.value = 0}, {.value = 0}, E2BIG, 0, 0},
    {0xfff8000000000042, 0xfff8000000000042, 0xffc00042, 0xffc00042,
     {.value = 1}, {.value = 1}, E2BIG, 0, 0},
    {0xfff0000000000042, 0xfff8000000000042, 0xff800042, 0xffc00042,
     {.value = 1}, {.value = 1}, E2BIG, 0, FE_INVALID},
    {0x3ff0000000000000, 0xfff8000084000000, 0x3f800000, 0xffc00004,
     {.raw = {0xc000042000000000, 0xffff}}, {.raw = {0xc000042000000000, 0xffff}}, E2BIG, 0, 0},
    {0x3ff0000000000000, 0x7ff8000084000000, 0x3f800000, 0x7fc00004,
     {.raw = {0x8000042000000000, 0x7fff}}, {.raw = {0x8000042000000000, 0x7fff}}, E2BIG, 0, FE_INVALID},
  };

  for (unsigned mode = 0; mode < 4; ++mode) {
    const uint16_t control = 0x037f | (mode << 10);
    const uint32_t mxcsr = 0x1f80 | (mode << 13) | FE_DIVBYZERO;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
      baseline(mxcsr, control);
      errno = E2BIG;
      const union binary64 result64 = {.value = advance64(((union binary64){.bits = cases[i].from64}).value, cases[i].target64.value)};
      if (result64.bits != cases[i].want64 || errno != cases[i].error ||
          sse_status() != (mxcsr | (uint32_t)cases[i].sse) || x87_status() != cases[i].x87) {
        fprintf(stderr, "nexttoward case %u rounding %u\n", i, mode);
        return 1;
      }
      baseline(mxcsr, control);
      errno = E2BIG;
      const union binary32 result32 = {.value = advance32(((union binary32){.bits = cases[i].from32}).value, cases[i].target32.value)};
      if (result32.bits != cases[i].want32 || errno != cases[i].error ||
          sse_status() != (mxcsr | (uint32_t)cases[i].sse) || x87_status() != cases[i].x87) {
        fprintf(stderr, "nexttowardf case %u rounding %u\n", i, mode);
        return 2;
      }
    }
  }
  baseline(0x1f80, 0x037f);
  puts("LIBM_NEXTTOWARD_THUNK_OK");
  return 7;
}
