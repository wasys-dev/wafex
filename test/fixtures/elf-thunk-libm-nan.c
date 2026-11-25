// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

static double (*volatile make_nan)(const char*) = nan;
static float (*volatile make_nanf)(const char*) = nanf;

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
    const char* tag;
    uint64_t mantissa;
    int error;
  } cases[] = {
    {"", 0, E2BIG}, {"0", 0, E2BIG}, {"17", 17, E2BIG}, {"0123", 83, E2BIG},
    {"0xAb4", 0xab4, E2BIG}, {"0X2F", 0x2f, E2BIG},
    {"0x8000000000000", UINT64_C(1) << 51, E2BIG}, {"0x400000", 0x400000, E2BIG},
    {"0x200000", 0x200000, E2BIG}, {"0xffffffffffff", UINT64_C(0xffffffffffff), E2BIG},
    {"09", 0, E2BIG}, {"0x", 0, E2BIG}, {"0b101", 0, E2BIG}, {"0B1", 0, E2BIG},
    {"+12", 0, E2BIG}, {"-12", 0, E2BIG}, {" 12", 0, E2BIG}, {"12 ", 0, E2BIG},
    {"12)", 0, E2BIG}, {"12x", 0, E2BIG}, {"12_3", 0, E2BIG}, {"9e1", 0, E2BIG},
    {"name", 0, E2BIG}, {"n\xc2\xa9", 0, E2BIG},
    {"18446744073709551615", UINT64_MAX, E2BIG}, {"0xFFFFFFFFFFFFFFFF", UINT64_MAX, E2BIG},
    {"18446744073709551616", UINT64_MAX, ERANGE}, {"0x10000000000000000", UINT64_MAX, ERANGE},
    {"18446744073709551616x", 0, ERANGE}, {"18446744073709551616_", 0, ERANGE},
    {"18446744073709551616 ", 0, E2BIG}, {"18446744073709551616x)", 0, E2BIG},
  };
  const uint32_t saved = read_mxcsr();
  const uint32_t mxcsr = (saved & ~0x3fu) | 0x1f80u | FE_INEXACT;
  const uint16_t status = x87_status();
  write_mxcsr(mxcsr);
  for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    errno = E2BIG;
    const union { uint64_t bits; double value; } d = { .value = make_nan(cases[i].tag) };
    const uint64_t expected64 = UINT64_C(0x7ff8000000000000) | (cases[i].mantissa & UINT64_C(0x0007ffffffffffff));
    if (d.bits != expected64 || errno != cases[i].error || read_mxcsr() != mxcsr || x87_status() != status) {
      fprintf(stderr, "nan payload, errno or FP state mismatch for case %u\n", i);
      return 1;
    }

    errno = E2BIG;
    const union { uint32_t bits; float value; } f = { .value = make_nanf(cases[i].tag) };
    const uint32_t expected32 = UINT32_C(0x7fc00000) | ((uint32_t)cases[i].mantissa & UINT32_C(0x003fffff));
    if (f.bits != expected32 || errno != cases[i].error || read_mxcsr() != mxcsr || x87_status() != status) {
      fprintf(stderr, "nanf payload, errno or FP state mismatch for case %u\n", i);
      return 2;
    }
  }
  write_mxcsr(saved);
  puts("LIBM_NAN_THUNK_OK");
  return 7;
}
