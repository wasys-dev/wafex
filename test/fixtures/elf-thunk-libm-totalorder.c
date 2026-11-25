// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

extern int old_totalorder(double, double);
extern int old_totalorderf(float, float);
__asm__(".symver old_totalorder,totalorder@GLIBC_2.25");
__asm__(".symver old_totalorderf,totalorderf@GLIBC_2.25");

static int (*volatile order64)(const double*, const double*) = totalorder;
static int (*volatile order32)(const float*, const float*) = totalorderf;
static int (*volatile old_order64)(double, double) = old_totalorder;
static int (*volatile old_order32)(float, float) = old_totalorderf;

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
  // In increasing IEEE total order, including both NaN classes and
  // decreasing payloads within each negative class.
  static const struct {
    uint64_t bits64;
    uint32_t bits32;
  } values[] = {
    {0xffffffffffffffffULL, 0xffffffffU},
    {0xfff8000000000002ULL, 0xffc00002U},
    {0xfff8000000000000ULL, 0xffc00000U},
    {0xfff7ffffffffffffULL, 0xffbfffffU},
    {0xfff0000000000002ULL, 0xff800002U},
    {0xfff0000000000001ULL, 0xff800001U},
    {0xfff0000000000000ULL, 0xff800000U},
    {0xbff0000000000000ULL, 0xbf800000U},
    {0x8010000000000000ULL, 0x80800000U},
    {0x8000000000000001ULL, 0x80000001U},
    {0x8000000000000000ULL, 0x80000000U},
    {0, 0},
    {1, 1},
    {0x0010000000000000ULL, 0x00800000U},
    {0x3ff0000000000000ULL, 0x3f800000U},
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
  for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
    for (unsigned j = 0; j < sizeof(values) / sizeof(values[0]); ++j) {
      const union { uint64_t bits; double value; } x64 = { .bits = values[i].bits64 }, y64 = { .bits = values[j].bits64 };
      const union { uint32_t bits; float value; } x32 = { .bits = values[i].bits32 }, y32 = { .bits = values[j].bits32 };
      const int expected = i <= j;
      errno = E2BIG;
      if (order64(&x64.value, &y64.value) != expected || order32(&x32.value, &y32.value) != expected ||
          old_order64(x64.value, y64.value) != expected || old_order32(x32.value, y32.value) != expected ||
          read_mxcsr() != mxcsr || x87_status() != status || errno != E2BIG) {
        fprintf(stderr, "totalorder ABI, NaN ordering or fenv mismatch for pair %u,%u\n", i, j);
        return 1;
      }
    }
  }
  write_mxcsr(saved);
  puts("LIBM_TOTALORDER_THUNK_OK");
  return 7;
}
