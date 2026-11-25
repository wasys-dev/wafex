// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

extern int old_totalordermag(double, double);
extern int old_totalordermagf(float, float);
__asm__(".symver old_totalordermag,totalordermag@GLIBC_2.25");
__asm__(".symver old_totalordermagf,totalordermagf@GLIBC_2.25");

static int (*volatile order64)(const double*, const double*) = totalordermag;
static int (*volatile order32)(const float*, const float*) = totalordermagf;
static int (*volatile old_order64)(double, double) = old_totalordermag;
static int (*volatile old_order32)(float, float) = old_totalordermagf;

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
  } magnitudes[] = {
    {0, 0},
    {1, 1},
    {0x0010000000000000ULL, 0x00800000U},
    {0x3ff0000000000000ULL, 0x3f800000U},
    {0x7fefffffffffffffULL, 0x7f7fffffU},
    {0x7ff0000000000000ULL, 0x7f800000U},
    {0x7ff0000000000001ULL, 0x7f800001U},
    {0x7ff0000000000002ULL, 0x7f800002U},
    {0x7ff7ffffffffffffULL, 0x7fbfffffU},
    {0x7ff8000000000000ULL, 0x7fc00000U},
    {0x7ff8000000000002ULL, 0x7fc00002U},
    {0x7fffffffffffffffULL, 0x7fffffffU},
  };
  const uint32_t saved = read_mxcsr();
  const uint32_t mxcsr = (saved & ~0x7fu) | 0x1f80u | FE_DIVBYZERO | FE_INEXACT;
  const uint16_t status = x87_status();
  write_mxcsr(mxcsr);
  for (unsigned i = 0; i < sizeof(magnitudes) / sizeof(magnitudes[0]); ++i) {
    for (unsigned j = 0; j < sizeof(magnitudes) / sizeof(magnitudes[0]); ++j) {
      for (unsigned signs = 0; signs < 4; ++signs) {
        const union { uint64_t bits; double value; } x64 = { .bits = magnitudes[i].bits64 | ((uint64_t)(signs & 1u) << 63) };
        const union { uint64_t bits; double value; } y64 = { .bits = magnitudes[j].bits64 | ((uint64_t)(signs >> 1) << 63) };
        const union { uint32_t bits; float value; } x32 = { .bits = magnitudes[i].bits32 | ((signs & 1u) << 31) };
        const union { uint32_t bits; float value; } y32 = { .bits = magnitudes[j].bits32 | ((signs >> 1) << 31) };
        const int expected = i <= j;
        errno = E2BIG;
        if (order64(&x64.value, &y64.value) != expected || order32(&x32.value, &y32.value) != expected ||
            old_order64(x64.value, y64.value) != expected || old_order32(x32.value, y32.value) != expected ||
            read_mxcsr() != mxcsr || x87_status() != status || errno != E2BIG) {
          fprintf(stderr, "totalordermag mismatch for pair %u,%u with signs %u\n", i, j, signs);
          return 1;
        }
      }
    }
  }
  write_mxcsr(saved);
  puts("LIBM_TOTALORDERMAG_THUNK_OK");
  return 7;
}
