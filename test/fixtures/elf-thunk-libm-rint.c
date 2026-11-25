// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

static double (*volatile call_rint)(double) = rint;
static float (*volatile call_rintf)(float) = rintf;
static double (*volatile call_nearbyint)(double) = nearbyint;
static float (*volatile call_nearbyintf)(float) = nearbyintf;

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

static int check_environment(uint32_t mxcsr, uint16_t status) {
  return read_mxcsr() == mxcsr && x87_status() == status && errno == E2BIG &&
         fetestexcept(FE_ALL_EXCEPT) == (int)((mxcsr | status) & FE_ALL_EXCEPT);
}

static int check_pair(uint32_t mxcsr, double input64, float input32,
                      uint64_t expected64, uint32_t expected32, uint32_t flags, int suppress) {
  const uint16_t status = x87_status();
  errno = E2BIG;
  write_mxcsr(mxcsr);
  const union binary64 result64 = { .value = suppress ? call_nearbyint(input64) : call_rint(input64) };
  if (result64.bits != expected64 || !check_environment(mxcsr | flags, status)) {
    return 0;
  }
  write_mxcsr(mxcsr);
  const union binary32 result32 = { .value = suppress ? call_nearbyintf(input32) : call_rintf(input32) };
  return result32.bits == expected32 && check_environment(mxcsr | flags, status);
}

int main(void) {
  static const int modes[] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
  static const struct {
    double input;
    double results[4];
  } fractions[] = {
    {1.5, {2, 1, 2, 1}},
    {2.5, {2, 2, 3, 2}},
    {-1.5, {-2, -2, -1, -1}},
    {0.25, {0, 0, 1, 0}},
    {-0.25, {-0.0, -1, -0.0, -0.0}},
  };
  static const double exact64[] = {-0.0, 0.0, 1.0, -0x1.000002p53, INFINITY, -INFINITY};
  static const float exact32[] = {-0.0f, 0.0f, 1.0f, -0x1.000002p24f, INFINITY, -INFINITY};
  const union binary64 qnan64 = { .bits = UINT64_C(0xfff8123456789abc) };
  const union binary32 qnan32 = { .bits = UINT32_C(0xffc12345) };
  const union binary64 snan64 = { .bits = UINT64_C(0xfff0123456789abc) };
  const union binary32 snan32 = { .bits = UINT32_C(0xff812345) };
  const int saved_mode = fegetround();
  const uint32_t saved_mxcsr = read_mxcsr();
  for (unsigned mode = 0; mode < sizeof(modes) / sizeof(modes[0]); ++mode) {
    if (fesetround(modes[mode]) != 0) {
      return 1;
    }
    const uint32_t mxcsr = (read_mxcsr() & ~UINT32_C(0x3f)) | FE_DIVBYZERO;
    for (unsigned i = 0; i < sizeof(fractions) / sizeof(fractions[0]); ++i) {
      const union binary64 expected64 = { .value = fractions[i].results[mode] };
      const union binary32 expected32 = { .value = (float)expected64.value };
      if (!check_pair(mxcsr, fractions[i].input, (float)fractions[i].input,
                      expected64.bits, expected32.bits, FE_INEXACT, 0) ||
          !check_pair(mxcsr, fractions[i].input, (float)fractions[i].input,
                      expected64.bits, expected32.bits, 0, 1)) {
        fprintf(stderr, "rint/nearbyint flag or result mismatch in mode %u, case %u\n", mode, i);
        return 2;
      }
    }
    for (unsigned i = 0; i < sizeof(exact64) / sizeof(exact64[0]); ++i) {
      const union binary64 input64 = { .value = exact64[i] };
      const union binary32 input32 = { .value = exact32[i] };
      if (!check_pair(mxcsr, input64.value, input32.value, input64.bits, input32.bits, 0, 0) ||
          !check_pair(mxcsr | FE_INEXACT, input64.value, input32.value, input64.bits, input32.bits, 0, 0)) {
        return 3;
      }
    }
    if (!check_pair(mxcsr, qnan64.value, qnan32.value, qnan64.bits, qnan32.bits, 0, 0) ||
        !check_pair(mxcsr, snan64.value, snan32.value, qnan64.bits, qnan32.bits, FE_INVALID, 0) ||
        fegetround() != modes[mode]) {
      return 4;
    }
  }
  if (fesetround(saved_mode) != 0) {
    return 5;
  }
  write_mxcsr(saved_mxcsr);
  puts("LIBM_RINT_THUNK_OK");
  return 7;
}
