// SPDX-License-Identifier: MIT
#include <complex.h>
#include <errno.h>
#include <fenv.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

static double (*volatile magnitude)(double complex) = cabs;
static float (*volatile magnitudef)(float complex) = cabsf;
static double (*volatile phase)(double complex) = carg;
static float (*volatile phasef)(float complex) = cargf;

static double complex complex64(double real, double imaginary) {
  double complex value;
  __real__ value = real;
  __imag__ value = imaginary;
  return value;
}

static float complex complex32(float real, float imaginary) {
  float complex value;
  __real__ value = real;
  __imag__ value = imaginary;
  return value;
}

static int matches(double actual, double expected, double tolerance) {
  if (isnan(expected)) {
    return isnan(actual);
  }
  if (expected == 0 || !isfinite(expected)) {
    return actual == expected && !!signbit(actual) == !!signbit(expected);
  }
  return actual >= expected - tolerance && actual <= expected + tolerance;
}

static int check(double real, double imaginary, double abs, double arg) {
  const double complex value64 = complex64(real, imaginary);
  const float complex value32 = complex32((float)real, (float)imaginary);
  errno = E2BIG;
  return matches(magnitude(value64), abs, 1e-14) && errno == E2BIG &&
         matches(magnitudef(value32), abs, 3e-7) && errno == E2BIG &&
         matches(phase(value64), arg, 1e-14) && errno == E2BIG &&
         matches(phasef(value32), arg, 3e-7) && errno == E2BIG;
}

static int check_signaling_nan(int imaginary) {
  const union { uint64_t bits; double value; } snan = { .bits = UINT64_C(0xfff0123456789abc) };
  const union { uint32_t bits; float value; } snanf = { .bits = UINT32_C(0xff812345) };
  const double complex value64 = imaginary ? complex64(INFINITY, snan.value) : complex64(snan.value, INFINITY);
  const float complex value32 = imaginary ? complex32(INFINITY, snanf.value) : complex32(snanf.value, INFINITY);
  errno = E2BIG;
  for (int arg = 0; arg < 2; ++arg) {
    if (feclearexcept(FE_ALL_EXCEPT) != 0) {
      return 0;
    }
    const union { uint64_t bits; double value; } result64 = { .value = arg ? phase(value64) : magnitude(value64) };
    if (result64.bits != UINT64_C(0xfff8123456789abc) || fetestexcept(FE_ALL_EXCEPT) != FE_INVALID || errno != E2BIG) {
      return 0;
    }
    if (feclearexcept(FE_ALL_EXCEPT) != 0) {
      return 0;
    }
    const union { uint32_t bits; float value; } result32 = { .value = arg ? phasef(value32) : magnitudef(value32) };
    if (result32.bits != UINT32_C(0xffc12345) || fetestexcept(FE_ALL_EXCEPT) != FE_INVALID || errno != E2BIG) {
      return 0;
    }
  }
  return 1;
}

int main(void) {
  const double pi = 0x1.921fb54442d18p1;
  if (!check(3, 4, 5, 0.9272952180016122) || !check(-3, 4, 5, 2.214297435588181) ||
      !check(-3, -4, 5, -2.214297435588181) || !check(3, -4, 5, -0.9272952180016122) ||
      !check(0, 0, 0, 0) || !check(0, -0.0, 0, -0.0) ||
      !check(-0.0, 0, 0, pi) || !check(-0.0, -0.0, 0, -pi) ||
      !check(-INFINITY, INFINITY, INFINITY, 3 * pi / 4) ||
      !check(INFINITY, -1, INFINITY, -0.0) ||
      !check(NAN, INFINITY, INFINITY, NAN) || !check(INFINITY, NAN, INFINITY, NAN) ||
      !check(NAN, 1, NAN, NAN)) {
    fputs("complex magnitude or phase mismatch\n", stderr);
    return 1;
  }

  errno = E2BIG;
  if (magnitude(complex64(DBL_MAX, DBL_MAX)) != INFINITY || errno != ERANGE) {
    return 2;
  }
  errno = E2BIG;
  if (magnitudef(complex32(FLT_MAX, FLT_MAX)) != INFINITY || errno != ERANGE) {
    return 3;
  }
  errno = E2BIG;
  if (!matches(phase(complex64(DBL_MAX, -DBL_TRUE_MIN)), -0.0, 0) || errno != ERANGE) {
    return 4;
  }
  errno = E2BIG;
  if (!matches(phasef(complex32(FLT_MAX, -FLT_TRUE_MIN)), -0.0, 0) || errno != ERANGE) {
    return 5;
  }
  if (!check_signaling_nan(0) || !check_signaling_nan(1)) {
    fputs("complex signaling NaN mismatch\n", stderr);
    return 6;
  }
  puts("LIBM_COMPLEX_POLAR_THUNK_OK");
  return 7;
}
