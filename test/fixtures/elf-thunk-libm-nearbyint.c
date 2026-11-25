// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

static double (*volatile round_double)(double) = nearbyint;
static float (*volatile round_float)(float) = nearbyintf;

union number64 {
  uint64_t bits;
  double value;
};

union number32 {
  uint32_t bits;
  float value;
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

static int check_pair(uint32_t mxcsr, double input64, float input32,
                      uint64_t expected64, uint32_t expected32, uint32_t added_flags) {
  const uint16_t status = x87_status();
  errno = E2BIG;
  write_mxcsr(mxcsr);
  const union number64 rounded64 = { .value = round_double(input64) };
  if (rounded64.bits != expected64 || read_mxcsr() != (mxcsr | added_flags) ||
      x87_status() != status || errno != E2BIG) {
    return 0;
  }
  write_mxcsr(mxcsr);
  const union number32 rounded32 = { .value = round_float(input32) };
  return rounded32.bits == expected32 && read_mxcsr() == (mxcsr | added_flags) &&
         x87_status() == status && errno == E2BIG;
}

int main(void) {
  static const int modes[] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
  static const double exact_inputs[] = {-0.0, 0.0, -0x1.000002p53, INFINITY, -INFINITY};
  static const float exact_float_inputs[] = {-0.0f, 0.0f, -0x1.000002p24f, INFINITY, -INFINITY};
  static const struct {
    double input;
    double expected[4];
  } fractions[] = {
    {1.5, {2, 1, 2, 1}},
    {2.5, {2, 2, 3, 2}},
    {-1.5, {-2, -2, -1, -1}},
    {0.25, {0, 0, 1, 0}},
    {-0.25, {-0.0, -1, -0.0, -0.0}},
  };
  const union number64 qnan64 = { .bits = UINT64_C(0xfff8123456789abc) };
  const union number32 qnan32 = { .bits = UINT32_C(0xffc12345) };
  const union number64 snan64 = { .bits = UINT64_C(0xfff0123456789abc) };
  const union number32 snan32 = { .bits = UINT32_C(0xff812345) };
  const int saved_mode = fegetround();
  const uint32_t saved_mxcsr = read_mxcsr();

  for (unsigned mode = 0; mode < sizeof(modes) / sizeof(modes[0]); ++mode) {
    if (fesetround(modes[mode]) != 0) {
      return 1;
    }
    const uint32_t mxcsr = (read_mxcsr() & ~UINT32_C(0x3f)) | FE_DIVBYZERO;
    for (unsigned i = 0; i < sizeof(fractions) / sizeof(fractions[0]); ++i) {
      const union number64 expected64 = { .value = fractions[i].expected[mode] };
      const union number32 expected32 = { .value = (float)fractions[i].expected[mode] };
      if (!check_pair(mxcsr, fractions[i].input, (float)fractions[i].input,
                      expected64.bits, expected32.bits, 0)) {
        fprintf(stderr, "nearbyint fraction or environment mismatch in mode %u, case %u\n", mode, i);
        return 2;
      }
    }
    for (unsigned i = 0; i < sizeof(exact_inputs) / sizeof(exact_inputs[0]); ++i) {
      const union number64 expected64 = { .value = exact_inputs[i] };
      const union number32 expected32 = { .value = exact_float_inputs[i] };
      if (!check_pair(mxcsr | FE_INEXACT, expected64.value, expected32.value, expected64.bits, expected32.bits, 0)) {
        return 3;
      }
    }
    if (!check_pair(mxcsr, qnan64.value, qnan32.value, qnan64.bits, qnan32.bits, 0) ||
        !check_pair(mxcsr, snan64.value, snan32.value, qnan64.bits, qnan32.bits, FE_INVALID) ||
        fegetround() != modes[mode]) {
      return 4;
    }
  }

  if (fesetround(saved_mode) != 0) {
    return 5;
  }
  write_mxcsr(saved_mxcsr);
  puts("LIBM_NEARBYINT_THUNK_OK");
  return 7;
}
