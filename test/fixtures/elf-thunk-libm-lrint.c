// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

static long (*volatile call_lrint)(double) = lrint;
static long (*volatile call_lrintf)(float) = lrintf;
static long long (*volatile call_llrint)(double) = llrint;
static long long (*volatile call_llrintf)(float) = llrintf;

static uint32_t read_mxcsr(void) {
  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  return mxcsr;
}

static void write_mxcsr(uint32_t mxcsr) {
  __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr) : "memory");
}

static int flags_are(uint32_t expected) {
  return read_mxcsr() == expected && errno == E2BIG &&
         fetestexcept(FE_ALL_EXCEPT) == (int)(expected & FE_ALL_EXCEPT);
}

static int check_double(double value, int64_t expected, uint32_t mxcsr, unsigned flags) {
  errno = E2BIG;
  write_mxcsr(mxcsr);
  if (call_lrint(value) != expected || !flags_are(mxcsr | flags)) {
    return 0;
  }
  write_mxcsr(mxcsr);
  return call_llrint(value) == expected && flags_are(mxcsr | flags);
}

static int check_float(float value, int64_t expected, uint32_t mxcsr, unsigned flags) {
  errno = E2BIG;
  write_mxcsr(mxcsr);
  if (call_lrintf(value) != expected || !flags_are(mxcsr | flags)) {
    return 0;
  }
  write_mxcsr(mxcsr);
  return call_llrintf(value) == expected && flags_are(mxcsr | flags);
}

int main(void) {
  static const int modes[] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
  static const struct {
    double value;
    int64_t results[4];
  } fractions[] = {
    {1.5, {2, 1, 2, 1}}, {2.5, {2, 2, 3, 2}},
    {-1.5, {-2, -2, -1, -1}}, {-2.5, {-2, -3, -2, -2}},
    {0.25, {0, 0, 1, 0}}, {-0.25, {0, -1, 0, 0}},
  };
  static const struct {
    double value;
    int64_t expected;
    unsigned flags;
  } double_boundaries[] = {
    {0.0, 0, 0}, {-0.0, 0, 0}, {1.0, 1, 0},
    {0x1.fffffffffffffp62, INT64_MAX - 1023, 0},
    {-0x1p63, INT64_MIN, 0},
    {0x1p63, INT64_MIN, FE_INVALID}, {-0x1.0000000000001p63, INT64_MIN, FE_INVALID},
    {INFINITY, INT64_MIN, FE_INVALID}, {-INFINITY, INT64_MIN, FE_INVALID},
    {NAN, INT64_MIN, FE_INVALID},
  };
  static const struct {
    float value;
    int64_t expected;
    unsigned flags;
  } float_boundaries[] = {
    {0.0f, 0, 0}, {-0.0f, 0, 0}, {1.0f, 1, 0},
    {0x1.fffffep62f, INT64_MAX - ((INT64_C(1) << 39) - 1), 0},
    {-0x1p63f, INT64_MIN, 0},
    {0x1p63f, INT64_MIN, FE_INVALID}, {-0x1.000002p63f, INT64_MIN, FE_INVALID},
    {INFINITY, INT64_MIN, FE_INVALID}, {-INFINITY, INT64_MIN, FE_INVALID},
    {NAN, INT64_MIN, FE_INVALID},
  };
  const union { uint64_t bits; double value; } snan64 = { .bits = UINT64_C(0x7ff0123456789abc) };
  const union { uint32_t bits; float value; } snan32 = { .bits = UINT32_C(0x7f812345) };
  const int saved_mode = fegetround();
  const uint32_t saved_mxcsr = read_mxcsr();

  for (unsigned mode = 0; mode < sizeof(modes) / sizeof(modes[0]); ++mode) {
    if (fesetround(modes[mode]) != 0 || feclearexcept(FE_ALL_EXCEPT) != 0) {
      return 1;
    }
    const uint32_t mxcsr = (read_mxcsr() & ~UINT32_C(0x3f)) | FE_DIVBYZERO;
    for (unsigned i = 0; i < sizeof(fractions) / sizeof(fractions[0]); ++i) {
      const double value = fractions[i].value;
      const int64_t rounded = fractions[i].results[mode];
      if (!check_double(value, rounded, mxcsr, FE_INEXACT) || !check_float((float)value, rounded, mxcsr, FE_INEXACT)) {
        fprintf(stderr, "lrint directed rounding failed in mode %u, case %u\n", mode, i);
        return 2;
      }
    }
    for (unsigned i = 0; i < sizeof(double_boundaries) / sizeof(double_boundaries[0]); ++i) {
      if (!check_double(double_boundaries[i].value, double_boundaries[i].expected, mxcsr, double_boundaries[i].flags) ||
          !check_float(float_boundaries[i].value, float_boundaries[i].expected, mxcsr, float_boundaries[i].flags)) {
        fprintf(stderr, "lrint signed-64 boundary or flags failed in mode %u, case %u\n", mode, i);
        return 3;
      }
    }
    if (!check_double(snan64.value, INT64_MIN, mxcsr | FE_INEXACT, FE_INVALID) ||
        !check_float(snan32.value, INT64_MIN, mxcsr | FE_INEXACT, FE_INVALID) ||
        fegetround() != modes[mode]) {
      return 4;
    }
  }

  if (fesetround(saved_mode) != 0) {
    return 5;
  }
  write_mxcsr(saved_mxcsr);
  puts("LIBM_LRINT_THUNK_OK");
  return 7;
}
