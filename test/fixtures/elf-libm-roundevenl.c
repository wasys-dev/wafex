// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

_Static_assert(sizeof(long double) == 16 && LDBL_MANT_DIG == 64, "x87 long double ABI");
static long double (*volatile round_extended)(long double) = roundevenl;

union extended {
  struct { uint64_t significand; uint16_t sign_exponent; } raw;
  long double value;
};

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

static uint32_t sse_control(void) {
  uint32_t word;
  __asm__ volatile("stmxcsr %0" : "=m"(word));
  return word;
}

static void prepare(uint16_t control, uint32_t mxcsr) {
  __asm__ volatile("fnclex\n\tfldcw %0\n\tldmxcsr %1" : : "m"(control), "m"(mxcsr) : "memory");
}

int main(void) {
  static const struct {
    uint64_t significand, want_significand;
    uint16_t exponent, want_exponent;
    uint16_t flags;
  } cases[] = {
    {0, 0, 0, 0, 0},
    {1, 0, 0, 0, 0},
    {0x8000000000000001, 0, 0, 0, 0},
    {UINT64_MAX, 0, 0x3ffd, 0, 0}, // Just below one half.
    {0x8000000000000000, 0, 0x3ffe, 0, 0},
    {0x8000000000000001, 0x8000000000000000, 0x3ffe, 0x3fff, 0},
    {0xc000000000000000, 0x8000000000000000, 0x3fff, 0x4000, 0}, // 1.5 → 2.
    {0xa000000000000000, 0x8000000000000000, 0x4000, 0x4000, 0}, // 2.5 → 2.
    {0xe000000000000000, 0x8000000000000000, 0x4000, 0x4001, 0}, // 3.5 → 4.
    {0xafffffffffffffff, 0xa000000000000000, 0x4001, 0x4001, 0}, // Just below 5.5.
    {0xb000000000000000, 0xc000000000000000, 0x4001, 0x4001, 0},
    {0x8000000000000001, 0x8000000000000000, 0x403d, 0x403d, 0}, // 2^62 + 0.5.
    {0x8000000000000003, 0x8000000000000004, 0x403d, 0x403d, 0}, // 2^62 + 1.5.
    {UINT64_MAX, 0x8000000000000000, 0x403d, 0x403e, 0}, // Carry at 2^63 - 0.5.
    {0x8000000000000001, 0x8000000000000001, 0x403e, 0x403e, 0},
    {UINT64_MAX, UINT64_MAX, 0x7ffe, 0x7ffe, 0},
    {0x8000000000000000, 0x8000000000000000, 0x7fff, 0x7fff, 0},
    {0xc000000000123456, 0xc000000000123456, 0x7fff, 0x7fff, 0},
    {0x8000000000654321, 0xc000000000654321, 0x7fff, 0x7fff, FE_INVALID},
    {1, 0xc000000000000000, 0x7fff, 0xffff, FE_INVALID}, // Unsupported pseudo-NaN.
  };
  const uint16_t saved_x87 = x87_control();
  const uint32_t saved_sse = sse_control();
  const unsigned precision_modes[] = {0, 2, 3};
  for (unsigned precision = 0; precision < 3; ++precision) {
    for (unsigned mode = 0; mode < 4; ++mode) {
      // Unmask precision while keeping invalid masked for the sNaN test.
      const uint16_t control = 0x005f | (precision_modes[precision] << 8) | (mode << 10);
      const uint32_t mxcsr = 0x1f80 | (mode << 13) | FE_DIVBYZERO | FE_INEXACT;
      for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        for (unsigned negative = 0; negative < 2; ++negative) {
          const uint16_t sign = negative << 15;
          const union extended input = {.raw = {cases[i].significand, cases[i].exponent | sign}};
          prepare(control, mxcsr);
          const uint16_t before = x87_status();
          errno = E2BIG;
          const union extended result = {.value = round_extended(input.value)};
          if (result.raw.significand != cases[i].want_significand || result.raw.sign_exponent != (cases[i].want_exponent | sign) ||
              (x87_status() & 0x38ffu) != ((before & 0x3800u) | cases[i].flags) ||
              x87_control() != control || sse_control() != mxcsr || errno != E2BIG) {
            fprintf(stderr, "roundevenl case %u sign %u precision %u rounding %u\n", i, negative, precision, mode);
            return 1;
          }
        }
      }
    }
  }
  prepare(saved_x87, saved_sse);
  puts("LIBM_ROUNDEVENL_THUNK_OK");
  return 7;
}
