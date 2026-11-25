// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

enum bessel_function { J0, J1, JN, Y0, Y1, YN };

static double (*volatile unary64[])(double) = {j0, j1, y0, y1};
static float (*volatile unary32[])(float) = {j0f, j1f, y0f, y1f};
static double (*volatile ordered64[])(int, double) = {jn, yn};
static float (*volatile ordered32[])(int, float) = {jnf, ynf};

union number64 { double value; uint64_t bits; };
union number32 { float value; uint32_t bits; };

static double run64(enum bessel_function function, int order, double input) {
  if (function == JN || function == YN) {
    return ordered64[function == YN](order, input);
  }
  return unary64[function >= Y0 ? function - 1 : function](input);
}

static float run32(enum bessel_function function, int order, float input) {
  if (function == JN || function == YN) {
    return ordered32[function == YN](order, input);
  }
  return unary32[function >= Y0 ? function - 1 : function](input);
}

static int check_exact(enum bessel_function function, int order, union number64 input64, union number32 input32,
                       union number64 expected64, union number32 expected32, int error, int flags) {
  const int observed = FE_INVALID | FE_DIVBYZERO;
  feclearexcept(FE_ALL_EXCEPT);
  errno = E2BIG;
  const union number64 result64 = {.value = run64(function, order, input64.value)};
  if (result64.bits != expected64.bits || errno != error || fetestexcept(observed) != flags) {
    return 0;
  }
  feclearexcept(FE_ALL_EXCEPT);
  errno = E2BIG;
  const union number32 result32 = {.value = run32(function, order, input32.value)};
  return result32.bits == expected32.bits && errno == error && fetestexcept(observed) == flags;
}

int main(void) {
  static const double expected[] = {
    0.7651976865579666, 0.4400505857449335, 0.0195633539826684,
    0.088256964215677, -0.7812128213002887, -5.821517605964729,
  };
  const union number64 snan64 = {.bits = UINT64_C(0xfff0000000000042)};
  const union number32 snan32 = {.bits = UINT32_C(0xff800042)};
  const union number64 qnan64 = {.bits = UINT64_C(0xfff8000000000042)};
  const union number32 qnan32 = {.bits = UINT32_C(0xffc00042)};
  for (enum bessel_function op = J0; op <= YN; ++op) {
    const int order = op == JN || op == YN ? -3 : 0;
    const double target = order < 0 ? -expected[op] : expected[op];
    errno = E2BIG;
    const double result64 = run64(op, order, 1.0);
    if (!(fabs(result64 - target) <= 1e-13) || errno != E2BIG) {
      fprintf(stderr, "Bessel f64 normal result op %d\n", op);
      return 1;
    }
    errno = E2BIG;
    const float result32 = run32(op, order, 1.0f);
    if (!(fabs((double)result32 - target) <= 2e-6) || errno != E2BIG) {
      fprintf(stderr, "Bessel f32 normal result op %d\n", op);
      return 2;
    }
    if (!check_exact(op, order, qnan64, qnan32, qnan64, qnan32, E2BIG, 0) ||
        !check_exact(op, order, snan64, snan32, qnan64, qnan32, E2BIG, FE_INVALID)) {
      fprintf(stderr, "Bessel NaN payload or exception op %d\n", op);
      return 3;
    }
  }

  static const struct {
    enum bessel_function op;
    int order;
    double input;
    double result;
    int error, flags;
  } exact[] = {
    {J0, 0, -0.0, 1, E2BIG, 0},
    {J1, 0, -INFINITY, -0.0, E2BIG, 0},
    {J1, 0, -0.0, -0.0, E2BIG, 0},
    {JN, -3, 0.0, -0.0, E2BIG, 0},
    {JN, -3, -0.0, 0.0, E2BIG, 0},
    {JN, -3, INFINITY, -0.0, E2BIG, 0},
    {JN, -1, INFINITY, -0.0, E2BIG, 0},
    {JN, -1, -INFINITY, 0.0, E2BIG, 0},
    {JN, INT_MIN, 0.0, 0.0, E2BIG, 0},
    {JN, INT_MAX, -0.0, -0.0, E2BIG, 0},
    {JN, -1001, 1.0, -0.0, ERANGE, 0},
    {Y0, 0, -0.0, -INFINITY, ERANGE, FE_DIVBYZERO},
    {Y1, 0, 0.0, -INFINITY, ERANGE, FE_DIVBYZERO},
    {YN, -3, -0.0, INFINITY, ERANGE, FE_DIVBYZERO},
    {YN, INT_MIN, 0.0, -INFINITY, ERANGE, FE_DIVBYZERO},
    {YN, -3, INFINITY, 0.0, E2BIG, 0},
    {YN, -1001, 1.0, INFINITY, ERANGE, 0},
  };
  for (unsigned i = 0; i < sizeof(exact) / sizeof(exact[0]); ++i) {
    if (!check_exact(exact[i].op, exact[i].order, (union number64){.value = exact[i].input},
                     (union number32){.value = (float)exact[i].input}, (union number64){.value = exact[i].result},
                     (union number32){.value = (float)exact[i].result}, exact[i].error, exact[i].flags)) {
      fprintf(stderr, "Bessel exact case %u\n", i);
      return 4;
    }
  }

  const union number64 domain64 = {.bits = UINT64_C(0x7ff8000000000000)};
  const union number32 domain32 = {.bits = UINT32_C(0x7fc00000)};
  for (enum bessel_function op = Y0; op <= YN; ++op) {
    if (!check_exact(op, -3, (union number64){.value = -1}, (union number32){.value = -1},
                     domain64, domain32, EDOM, FE_INVALID) ||
        !check_exact(op, -3, (union number64){.value = -INFINITY}, (union number32){.value = -INFINITY},
                     domain64, domain32, EDOM, FE_INVALID)) {
      fprintf(stderr, "Bessel Y domain op %d\n", op);
      return 5;
    }
  }
  puts("LIBM_BESSEL_THUNK_OK");
  return 7;
}
