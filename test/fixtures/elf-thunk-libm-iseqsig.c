// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

union number64 { uint64_t bits; double value; };
union number32 { uint32_t bits; float value; };

enum value { POS_ZERO, NEG_ZERO, POS_ONE, NEG_ONE, POS_INF, NEG_INF, SUBNORMAL, NEG_SUBNORMAL, QUIET_NAN, SIGNALING_NAN };
enum { DAZ = 0x40, DENORMAL = 0x02 };

static const uint64_t bits64[] = {
  0, 0x8000000000000000ULL, 0x3ff0000000000000ULL, 0xbff0000000000000ULL,
  0x7ff0000000000000ULL, 0xfff0000000000000ULL, 1, 0x8000000000000001ULL,
  0x7ff8123456789abcULL, 0xfff0123456789abcULL,
};
static const uint32_t bits32[] = {
  0, 0x80000000U, 0x3f800000U, 0xbf800000U,
  0x7f800000U, 0xff800000U, 1, 0x80000001U,
  0x7fc12345U, 0xff812345U,
};

static uint16_t x87_status(void) {
  uint16_t status;
  __asm__ volatile("fnstsw %0" : "=m"(status));
  return status;
}

static uint32_t read_mxcsr(void) {
  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  return mxcsr;
}

static void write_mxcsr(uint32_t mxcsr) {
  __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr) : "memory");
}

static int check(enum value a, enum value b, int equal, uint32_t raised, uint32_t mxcsr, uint16_t status) {
  const union number64 a64 = { .bits = bits64[a] }, b64 = { .bits = bits64[b] };
  const union number32 a32 = { .bits = bits32[a] }, b32 = { .bits = bits32[b] };
  const int expected_errno = raised & FE_INVALID ? EDOM : E2BIG;
  errno = E2BIG;
  write_mxcsr(mxcsr);
  if (!!iseqsig(a64.value, b64.value) != equal || errno != expected_errno ||
      read_mxcsr() != (mxcsr | raised) || x87_status() != status) {
    return 0;
  }
  errno = E2BIG;
  write_mxcsr(mxcsr);
  return !!iseqsig(a32.value, b32.value) == equal && errno == expected_errno &&
         read_mxcsr() == (mxcsr | raised) && x87_status() == status;
}

int main(void) {
  static const struct {
    enum value a, b;
    int equal, equal_with_daz;
    uint32_t flags;
  } cases[] = {
    {POS_ZERO, NEG_ZERO, 1, 1, 0},
    {POS_ONE, POS_ONE, 1, 1, 0},
    {POS_ONE, NEG_ONE, 0, 0, 0},
    {POS_INF, POS_INF, 1, 1, 0},
    {POS_INF, NEG_INF, 0, 0, 0},
    {SUBNORMAL, POS_ZERO, 0, 1, DENORMAL},
    {NEG_SUBNORMAL, NEG_ZERO, 0, 1, DENORMAL},
    {SUBNORMAL, SUBNORMAL, 1, 1, DENORMAL},
    {SUBNORMAL, NEG_SUBNORMAL, 0, 1, DENORMAL},
    {SUBNORMAL, POS_ONE, 0, 0, DENORMAL},
    {QUIET_NAN, POS_ONE, 0, 0, FE_INVALID},
    {SIGNALING_NAN, POS_ONE, 0, 0, FE_INVALID},
    {QUIET_NAN, QUIET_NAN, 0, 0, FE_INVALID},
    {QUIET_NAN, SIGNALING_NAN, 0, 0, FE_INVALID},
    {QUIET_NAN, SUBNORMAL, 0, 0, FE_INVALID},
    {SIGNALING_NAN, SUBNORMAL, 0, 0, FE_INVALID},
  };
  const uint32_t saved = read_mxcsr();
  const uint32_t mxcsr = (saved & ~0x7fu) | 0x1f80u | FE_DIVBYZERO | FE_INEXACT;
  const uint16_t status = x87_status();
  for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    const enum value a = cases[i].a, b = cases[i].b;
    const uint32_t flags_with_daz = cases[i].flags & ~DENORMAL;
    if (!check(a, b, cases[i].equal, cases[i].flags, mxcsr, status) ||
        !check(b, a, cases[i].equal, cases[i].flags, mxcsr, status) ||
        !check(a, b, cases[i].equal_with_daz, flags_with_daz, mxcsr | DAZ, status) ||
        !check(b, a, cases[i].equal_with_daz, flags_with_daz, mxcsr | DAZ, status)) {
      fprintf(stderr, "iseqsig result, errno or FP state mismatch for case %u\n", i);
      return 1;
    }
  }
  write_mxcsr(saved);
  puts("LIBM_ISEQSIG_THUNK_OK");
  return 7;
}
