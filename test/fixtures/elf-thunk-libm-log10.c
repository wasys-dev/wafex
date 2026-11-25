// SPDX-License-Identifier: MIT
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdio.h>

static double (*volatile call_log10)(double) = log10;
static float (*volatile call_log10f)(float) = log10f;

int main(void) {
  static const double double_inputs[] = {1.0, 100.0, 0.125, DBL_TRUE_MIN, INFINITY, -NAN,
                                        0.0, -0.0, -1.0, -INFINITY};
  static const double double_expected[] = {0.0, 2.0, -0.9030899869919435, -323.3062153431158, INFINITY, NAN,
                                          -INFINITY, -INFINITY, NAN, NAN};
  static const float float_inputs[] = {1.0f, 100.0f, 0.125f, FLT_TRUE_MIN, INFINITY, -NAN,
                                      0.0f, -0.0f, -1.0f, -INFINITY};
  static const float float_expected[] = {0.0f, 2.0f, -0.9030900f, -44.853469f, INFINITY, NAN,
                                        -INFINITY, -INFINITY, NAN, NAN};
  static const int expected_errno[] = {E2BIG, E2BIG, E2BIG, E2BIG, E2BIG, E2BIG,
                                       ERANGE, ERANGE, EDOM, EDOM};

  for (unsigned i = 0; i < sizeof(expected_errno) / sizeof(expected_errno[0]); ++i) {
    errno = E2BIG;
    const double d = call_log10(double_inputs[i]);
    const int double_errno = errno;
    errno = E2BIG;
    const float f = call_log10f(float_inputs[i]);
    const int float_errno = errno;
    if (double_errno != expected_errno[i] || float_errno != expected_errno[i]) {
      fprintf(stderr, "log10/log10f errno mismatch at case %u: %d, %d\n", i, double_errno, float_errno);
      return 1;
    }
    const double de = double_expected[i];
    const float fe = float_expected[i];
    if (isnan(de)) {
      if (!isnan(d) || !isnan(f)) {
        return 2;
      }
    } else if (!isfinite(de) || de == 0.0) {
      if (d != de || f != fe || (!!signbit(d) != !!signbit(de)) || (!!signbit(f) != !!signbit(fe))) {
        return 3;
      }
    } else if (!(d >= de - 1e-13 && d <= de + 1e-13) ||
               !(f >= fe - 1e-5f && f <= fe + 1e-5f)) {
      return 4;
    }
  }
  puts("LIBM_LOG10_THUNK_OK");
  return 7;
}
