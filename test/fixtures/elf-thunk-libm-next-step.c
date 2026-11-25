// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

static double (*volatile up64)(double) = nextup;
static double (*volatile down64)(double) = nextdown;
static float (*volatile up32)(float) = nextupf;
static float (*volatile down32)(float) = nextdownf;

enum { DENORMAL = 2, DAZ = 0x40 };
union binary64 { uint64_t bits; double value; };
union binary32 { uint32_t bits; float value; };

static uint16_t x87_exceptions(void) {
  uint16_t status;
  __asm__ volatile("fnstsw %0" : "=m"(status));
  return status & 0x3fu;
}

static uint32_t read_mxcsr(void) {
  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  return mxcsr;
}

static void write_mxcsr(uint32_t mxcsr) {
  __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr) : "memory");
}

static int check64(double (*call)(double), uint64_t input, uint64_t expected, uint32_t mxcsr,
                   uint32_t raised, uint16_t x87) {
  const union binary64 value = { .bits = input };
  errno = E2BIG;
  write_mxcsr(mxcsr);
  const union binary64 result = { .value = call(value.value) };
  return result.bits == expected && errno == E2BIG && read_mxcsr() == (mxcsr | raised) && x87_exceptions() == x87;
}

static int check32(float (*call)(float), uint32_t input, uint32_t expected, uint32_t mxcsr,
                   uint32_t raised, uint16_t x87) {
  const union binary32 value = { .bits = input };
  errno = E2BIG;
  write_mxcsr(mxcsr);
  const union binary32 result = { .value = call(value.value) };
  return result.bits == expected && errno == E2BIG && read_mxcsr() == (mxcsr | raised) && x87_exceptions() == x87;
}

int main(void) {
  static const struct {
    uint64_t input64, up64, down64;
    uint32_t input32, up32, down32;
    uint32_t up_flags, down_flags;
  } cases[] = {
    {0, 1, 0x8000000000000001ULL, 0, 1, 0x80000001U, 0, 0},
    {1, 2, 0, 1, 2, 0, DENORMAL, 0},
    {0x000fffffffffffffULL, 0x0010000000000000ULL, 0x000ffffffffffffeULL,
     0x007fffffU, 0x00800000U, 0x007ffffeU, DENORMAL, 0},
    {0x0010000000000000ULL, 0x0010000000000001ULL, 0x000fffffffffffffULL,
     0x00800000U, 0x00800001U, 0x007fffffU, 0, 0},
    {0x3ff0000000000000ULL, 0x3ff0000000000001ULL, 0x3fefffffffffffffULL,
     0x3f800000U, 0x3f800001U, 0x3f7fffffU, 0, 0},
    {0x7fefffffffffffffULL, 0x7ff0000000000000ULL, 0x7feffffffffffffeULL,
     0x7f7fffffU, 0x7f800000U, 0x7f7ffffeU, 0, 0},
    {0x7ff0000000000000ULL, 0x7ff0000000000000ULL, 0x7fefffffffffffffULL,
     0x7f800000U, 0x7f800000U, 0x7f7fffffU, 0, 0},
    {0x7ff8123456789abcULL, 0x7ff8123456789abcULL, 0x7ff8123456789abcULL,
     0x7fc12345U, 0x7fc12345U, 0x7fc12345U, 0, 0},
    {0x7ff0123456789abcULL, 0x7ff8123456789abcULL, 0x7ff8123456789abcULL,
     0x7f812345U, 0x7fc12345U, 0x7fc12345U, FE_INVALID, FE_INVALID},
  };
  const uint32_t saved = read_mxcsr();
  const uint32_t base = (saved & ~0x7fu) | 0x1f80u | FE_DIVBYZERO | FE_INEXACT;
  const uint16_t x87 = x87_exceptions();
  for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    for (unsigned sign = 0; sign < 2; ++sign) {
      const uint64_t negative64 = (uint64_t)sign << 63;
      const uint32_t negative32 = sign << 31;
      const uint64_t input64 = cases[i].input64 ^ negative64;
      const uint32_t input32 = cases[i].input32 ^ negative32;
      const uint64_t expect_up64 = (sign ? cases[i].down64 : cases[i].up64) ^ negative64;
      const uint64_t expect_down64 = (sign ? cases[i].up64 : cases[i].down64) ^ negative64;
      const uint32_t expect_up32 = (sign ? cases[i].down32 : cases[i].up32) ^ negative32;
      const uint32_t expect_down32 = (sign ? cases[i].up32 : cases[i].down32) ^ negative32;
      for (unsigned daz = 0; daz < 2; ++daz) {
        const uint32_t mxcsr = base | (daz ? DAZ : 0);
        const uint32_t allowed = daz ? ~(uint32_t)DENORMAL : UINT32_MAX;
        const uint32_t up_flags = (sign ? cases[i].down_flags : cases[i].up_flags) & allowed;
        const uint32_t down_flags = (sign ? cases[i].up_flags : cases[i].down_flags) & allowed;
        if (!check64(up64, input64, expect_up64, mxcsr, up_flags, x87) ||
            !check64(down64, input64, expect_down64, mxcsr, down_flags, x87) ||
            !check32(up32, input32, expect_up32, mxcsr, up_flags, x87) ||
            !check32(down32, input32, expect_down32, mxcsr, down_flags, x87)) {
          fprintf(stderr, "nextup/nextdown result or FP state mismatch for case %u sign %u DAZ %u\n", i, sign, daz);
          return 1;
        }
      }
    }
  }
  write_mxcsr(saved);
  puts("LIBM_NEXT_STEP_THUNK_OK");
  return 7;
}
