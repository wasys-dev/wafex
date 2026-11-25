// SPDX-License-Identifier: MIT
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdio.h>

static double (*volatile call_tgamma)(double) = tgamma;
static float (*volatile call_tgammaf)(float) = tgammaf;

static int matches(double actual, double expected, double tolerance) {
  if (isnan(expected)) {
    return isnan(actual);
  }
  if (actual == expected) {
    return !!signbit(actual) == !!signbit(expected);
  }
  if (tolerance == 0 || !isfinite(expected) || expected == 0) {
    return 0;
  }
  const double ratio = actual / expected;
  return ratio >= 1.0 - tolerance && ratio <= 1.0 + tolerance;
}

int main(void) {
  static const struct {
    double input, expected, tolerance;
    int error;
  } doubles[] = {
    {1, 1, 0, E2BIG}, {5, 24, 0, E2BIG},
    {0.5, 1.772453850905516, 4e-15, E2BIG},
    {-0.5, -3.544907701811032, 4e-15, E2BIG},
    {-1.5, 2.363271801207355, 4e-15, E2BIG},
    {0.0, INFINITY, 0, ERANGE}, {-0.0, -INFINITY, 0, ERANGE},
    {-1, NAN, 0, EDOM}, {-2, NAN, 0, EDOM},
    {INFINITY, INFINITY, 0, E2BIG}, {-INFINITY, NAN, 0, EDOM}, {NAN, NAN, 0, E2BIG},
    {DBL_TRUE_MIN, INFINITY, 0, ERANGE}, {-DBL_TRUE_MIN, -INFINITY, 0, ERANGE},
    {172, INFINITY, 0, ERANGE}, {-177.5, DBL_TRUE_MIN, 0, E2BIG},
    {-178.5, -0.0, 0, ERANGE}, {-179.5, 0.0, 0, ERANGE},
  };
  static const struct {
    float input, expected;
    double tolerance;
    int error;
  } floats[] = {
    {1, 1, 0, E2BIG}, {5, 24, 0, E2BIG},
    {0.5f, 1.772453850905516f, 3e-7, E2BIG},
    {-0.5f, -3.544907701811032f, 3e-7, E2BIG},
    {-1.5f, 2.363271801207355f, 3e-7, E2BIG},
    {0.0f, INFINITY, 0, ERANGE}, {-0.0f, -INFINITY, 0, ERANGE},
    {-1, NAN, 0, EDOM}, {-2, NAN, 0, EDOM},
    {INFINITY, INFINITY, 0, E2BIG}, {-INFINITY, NAN, 0, EDOM}, {NAN, NAN, 0, E2BIG},
    {FLT_TRUE_MIN, INFINITY, 0, ERANGE}, {-FLT_TRUE_MIN, -INFINITY, 0, ERANGE},
    {36, INFINITY, 0, ERANGE}, {-38.5f, -FLT_TRUE_MIN, 0, E2BIG},
    {-39.5f, 0.0f, 0, ERANGE}, {-40.5f, -0.0f, 0, ERANGE},
  };

  for (unsigned i = 0; i < sizeof(doubles) / sizeof(doubles[0]); ++i) {
    errno = E2BIG;
    const double actual = call_tgamma(doubles[i].input);
    if (!matches(actual, doubles[i].expected, doubles[i].tolerance) || errno != doubles[i].error) {
      fprintf(stderr, "tgamma mismatch for case %u\n", i);
      return 1;
    }
  }
  for (unsigned i = 0; i < sizeof(floats) / sizeof(floats[0]); ++i) {
    errno = E2BIG;
    const float actual = call_tgammaf(floats[i].input);
    if (!matches(actual, floats[i].expected, floats[i].tolerance) || errno != floats[i].error) {
      fprintf(stderr, "tgammaf mismatch for case %u\n", i);
      return 2;
    }
  }
  puts("LIBM_TGAMMA_THUNK_OK");
  return 7;
}
