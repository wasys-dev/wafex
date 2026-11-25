// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdio.h>

extern double compat_exp10(double);
extern float compat_exp10f(float);
__asm__(".symver compat_exp10, exp10@GLIBC_2.2.5");
__asm__(".symver compat_exp10f, exp10f@GLIBC_2.2.5");

static double (*volatile call_exp10)(double) = exp10;
static float (*volatile call_exp10f)(float) = exp10f;
static double (*volatile call_compat_exp10)(double) = compat_exp10;
static float (*volatile call_compat_exp10f)(float) = compat_exp10f;

static int matches(double value, double expected, double relative) {
  if (isnan(expected)) {
    return isnan(value);
  }
  if (value == expected) {
    return !!signbit(value) == !!signbit(expected);
  }
  if (!isfinite(expected) || expected == 0.0 || relative == 0.0) {
    return 0;
  }
  return value >= expected * (1.0 - relative) && value <= expected * (1.0 + relative);
}

int main(void) {
  static const struct {
    double input, expected, relative;
    int error;
  } doubles[] = {
    {0.0, 1, 0, E2BIG}, {-0.0, 1, 0, E2BIG},
    {-2, 0.01, 2e-15, E2BIG}, {4, 10000, 2e-15, E2BIG},
    {0.5, 3.162277660168379, 2e-15, E2BIG},
    {308, 1e308, 2e-15, E2BIG}, {309, INFINITY, 0, ERANGE},
    {-308, 1e-308, 2e-15, E2BIG}, {-323.6, DBL_TRUE_MIN, 0, E2BIG}, {-324, 0, 0, ERANGE},
    {INFINITY, INFINITY, 0, E2BIG}, {-INFINITY, 0, 0, E2BIG}, {NAN, NAN, 0, E2BIG},
  };
  static const struct {
    float input, expected;
    double relative;
    int error;
  } floats[] = {
    {0.0f, 1, 0, E2BIG}, {-0.0f, 1, 0, E2BIG},
    {-2, 0.01f, 2e-7, E2BIG}, {4, 10000, 2e-7, E2BIG},
    {0.5f, 3.162277660168379f, 2e-7, E2BIG},
    {38, 1e38f, 2e-7, E2BIG}, {39, INFINITY, 0, ERANGE},
    {-38, 1e-38f, 2e-7, E2BIG}, {-44, 1e-44f, 0, E2BIG},
    {-0x1.66d3e6p5f, FLT_TRUE_MIN, 0, E2BIG},
    {-0x1.66d3e8p5f, FLT_TRUE_MIN, 0, ERANGE},
    {-45, FLT_TRUE_MIN, 0, ERANGE}, {-46, 0, 0, ERANGE},
    {INFINITY, INFINITY, 0, E2BIG}, {-INFINITY, 0, 0, E2BIG}, {NAN, NAN, 0, E2BIG},
  };
  for (int compat = 0; compat < 2; ++compat) {
    for (unsigned i = 0; i < sizeof(doubles) / sizeof(doubles[0]); ++i) {
      errno = E2BIG;
      const double actual = compat ? call_compat_exp10(doubles[i].input) : call_exp10(doubles[i].input);
      if (!matches(actual, doubles[i].expected, doubles[i].relative) || errno != doubles[i].error) {
        fprintf(stderr, "exp10 mismatch for case %u, compatibility %d\n", i, compat);
        return 1;
      }
    }
    for (unsigned i = 0; i < sizeof(floats) / sizeof(floats[0]); ++i) {
      errno = E2BIG;
      const float actual = compat ? call_compat_exp10f(floats[i].input) : call_exp10f(floats[i].input);
      if (!matches(actual, floats[i].expected, floats[i].relative) || errno != floats[i].error) {
        fprintf(stderr, "exp10f mismatch for case %u, compatibility %d\n", i, compat);
        return 2;
      }
    }
  }
  puts("LIBM_EXP10_THUNK_OK");
  return 7;
}
