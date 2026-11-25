// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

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
    {0x7ff0000000000001ULL, 0x7f800001U, 1},
    {0x7ff123456789abcdULL, 0x7f812345U, 1},
    {0x7ff7ffffffffffffULL, 0x7fbfffffU, 1},
    {0x7ff8000000000000ULL, 0x7fc00000U, 0},
    {0x7ff812345678abcdULL, 0x7fc12345U, 0},
    {0x7fffffffffffffffULL, 0x7fffffffU, 0},
  };
  const uint32_t saved = read_mxcsr();
  const uint16_t status = x87_status();
  const uint32_t masked = (saved & ~0x3fu) | 0x1f80u | FE_DIVBYZERO | FE_INEXACT;
  for (unsigned trap = 0; trap < 2; ++trap) {
    const uint32_t mxcsr = masked & ~(trap << 7);
    write_mxcsr(mxcsr);
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
      for (unsigned sign = 0; sign < 2; ++sign) {
        const union { uint64_t bits; double value; } d = { .bits = cases[i].bits64 | ((uint64_t)sign << 63) };
        const union { uint32_t bits; float value; } f = { .bits = cases[i].bits32 | (sign << 31) };
        errno = E2BIG;
        if (!!issignaling(d.value) != cases[i].signaling || read_mxcsr() != mxcsr ||
            x87_status() != status || errno != E2BIG ||
            !!issignaling(f.value) != cases[i].signaling || read_mxcsr() != mxcsr ||
            x87_status() != status || errno != E2BIG) {
          fprintf(stderr, "issignaling classification or FP state mismatch at case %u sign %u trap %u\n", i, sign, trap);
          return 1;
        }
      }
    }
  }
  write_mxcsr(saved);
  puts("LIBM_ISSIGNALING_THUNK_OK");
  return 7;
}
