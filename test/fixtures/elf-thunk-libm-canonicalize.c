// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

static int (*volatile canonical64)(double*, const double*) = canonicalize;
static int (*volatile canonical32)(float*, const float*) = canonicalizef;

union binary64 { uint64_t bits; double value; };
union binary32 { uint32_t bits; float value; };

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

static int environment_is(uint32_t mxcsr, uint16_t status) {
  return read_mxcsr() == mxcsr && x87_status() == status && errno == E2BIG;
}

static int check64(uint64_t bits, int signaling, uint32_t mxcsr, uint16_t x87) {
  union binary64 source = { .bits = bits };
  struct {
    uint64_t before;
    union binary64 value;
    uint64_t after;
  } destination = { .before = 0x1234, .value.bits = 0xdeadbeef, .after = 0x5678 };
  const uint64_t expected = signaling ? bits | UINT64_C(0x0008000000000000) : bits;
  const uint32_t after = signaling ? mxcsr | FE_INVALID : mxcsr;
  errno = E2BIG;
  write_mxcsr(mxcsr);
  if (canonical64(&destination.value.value, &source.value) != 0 ||
      destination.before != 0x1234 || destination.after != 0x5678 ||
      destination.value.bits != expected || source.bits != bits || !environment_is(after, x87)) {
    return 0;
  }
  write_mxcsr(mxcsr);
  return canonical64(&source.value, &source.value) == 0 && source.bits == expected && environment_is(after, x87);
}

static int check32(uint32_t bits, int signaling, uint32_t mxcsr, uint16_t x87) {
  union binary32 source = { .bits = bits };
  struct {
    uint32_t before;
    union binary32 value;
    uint32_t after;
  } destination = { .before = 0x1234, .value.bits = 0xdeadbeef, .after = 0x5678 };
  const uint32_t expected = signaling ? bits | UINT32_C(0x00400000) : bits;
  const uint32_t after = signaling ? mxcsr | FE_INVALID : mxcsr;
  errno = E2BIG;
  write_mxcsr(mxcsr);
  if (canonical32(&destination.value.value, &source.value) != 0 ||
      destination.before != 0x1234 || destination.after != 0x5678 ||
      destination.value.bits != expected || source.bits != bits || !environment_is(after, x87)) {
    return 0;
  }
  write_mxcsr(mxcsr);
  return canonical32(&source.value, &source.value) == 0 && source.bits == expected && environment_is(after, x87);
}

int main(void) {
  static const struct {
    uint64_t bits64;
    uint32_t bits32;
    int signaling;
  } cases[] = {
    {0, 0, 0},
    {1, 1, 0},
    {0x3ff0000000000000ULL, 0x3f800000U, 0},
    {0x7fefffffffffffffULL, 0x7f7fffffU, 0},
    {0x7ff0000000000000ULL, 0x7f800000U, 0},
    {0x7ff8000000000000ULL, 0x7fc00000U, 0},
    {0x7ff8123456789abcULL, 0x7fc12345U, 0},
    {0x7ff0000000000001ULL, 0x7f800001U, 1},
    {0x7ff123456789abcdULL, 0x7f812345U, 1},
    {0x7ff7ffffffffffffULL, 0x7fbfffffU, 1},
  };
  const uint32_t saved = read_mxcsr();
  const uint16_t status = x87_status();
  const uint32_t masked = (saved & ~0x7fu) | 0x1f80u | FE_DIVBYZERO | FE_INEXACT;
  for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    const uint32_t modes[] = {masked, cases[i].signaling ? masked | 0x40u : masked & ~(FE_INVALID << 7)};
    for (unsigned mode = 0; mode < 2; ++mode) {
      for (unsigned sign = 0; sign < 2; ++sign) {
        const uint64_t bits64 = cases[i].bits64 | ((uint64_t)sign << 63);
        const uint32_t bits32 = cases[i].bits32 | (sign << 31);
        if (!check64(bits64, cases[i].signaling, modes[mode], status) ||
            !check32(bits32, cases[i].signaling, modes[mode], status)) {
          fprintf(stderr, "canonicalize value, alias or FP state mismatch for case %u sign %u mode %u\n", i, sign, mode);
          return 1;
        }
      }
    }
  }
  write_mxcsr(saved);
  puts("LIBM_CANONICALIZE_THUNK_OK");
  return 7;
}
