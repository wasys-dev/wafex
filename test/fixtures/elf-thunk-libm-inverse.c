// SPDX-License-Identifier: MIT
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static double (*volatile call_asin)(double) = asin;
static double (*volatile call_acos)(double) = acos;
static double (*volatile call_asinh)(double) = asinh;
static double (*volatile call_acosh)(double) = acosh;
static double (*volatile call_atanh)(double) = atanh;
static float (*volatile call_asinf)(float) = asinf;
static float (*volatile call_acosf)(float) = acosf;
static float (*volatile call_asinhf)(float) = asinhf;
static float (*volatile call_acoshf)(float) = acoshf;
static float (*volatile call_atanhf)(float) = atanhf;

static uint64_t bits64(double value) {
  uint64_t bits;
  memcpy(&bits, &value, sizeof(bits));
  return bits;
}

static uint32_t bits32(float value) {
  uint32_t bits;
  memcpy(&bits, &value, sizeof(bits));
  return bits;
}

static int within_one_ulp32(float value, uint32_t expected_bits) {
  const uint32_t actual_bits = bits32(value);
  const uint32_t distance = actual_bits > expected_bits
    ? actual_bits - expected_bits
    : expected_bits - actual_bits;
  return distance <= 1;
}

static double from_bits64(uint64_t bits) {
  double value;
  memcpy(&value, &bits, sizeof(value));
  return value;
}

static float from_bits32(uint32_t bits) {
  float value;
  memcpy(&value, &bits, sizeof(value));
  return value;
}

static int close64(double actual, double expected, double tolerance) {
  double delta = actual - expected;
  if (delta < 0.0) delta = -delta;
  return delta <= tolerance;
}

static int close32(float actual, float expected, float tolerance) {
  float delta = actual - expected;
  if (delta < 0.0f) delta = -delta;
  return delta <= tolerance;
}

static void fail(void) {
  static const char message[] = "libm inverse thunk result or errno mismatch\n";
  if (write(STDERR_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(1);
}

static void check_double(void) {
  const double qnan = from_bits64(UINT64_C(0x7ff8123456789abc));
  const double below_one = from_bits64(UINT64_C(0x3fefffffffffffff));
  const double above_one = from_bits64(UINT64_C(0x3ff0000000000001));
  const double above_negative_one = from_bits64(UINT64_C(0xbfefffffffffffff));
  const double below_negative_one = from_bits64(UINT64_C(0xbff0000000000001));

  errno = E2BIG;
  if (bits64(call_asin(0.0)) != UINT64_C(0x0000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_asin(-0.0)) != UINT64_C(0x8000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_asin(DBL_TRUE_MIN)) != UINT64_C(0x0000000000000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_asin(-DBL_TRUE_MIN)) != UINT64_C(0x8000000000000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_asin(1.0)) != UINT64_C(0x3ff921fb54442d18) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_asin(-1.0)) != UINT64_C(0xbff921fb54442d18) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!close64(call_asin(0.5), 0.52359877559829887308, 2.0e-15) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isfinite(call_asin(below_one)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isnan(call_asin(above_one)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_asin(below_negative_one)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_asin(INFINITY)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_asin(-INFINITY)) || errno != EDOM) fail();
  errno = E2BIG;
  if (bits64(call_asin(qnan)) != UINT64_C(0x7ff8123456789abc) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits64(call_acos(0.0)) != UINT64_C(0x3ff921fb54442d18) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_acos(-0.0)) != UINT64_C(0x3ff921fb54442d18) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_acos(1.0)) != UINT64_C(0x0000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_acos(-1.0)) != UINT64_C(0x400921fb54442d18) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!close64(call_acos(0.5), 1.04719755119659774615, 2.0e-15) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isfinite(call_acos(below_one)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isnan(call_acos(above_one)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_acos(below_negative_one)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_acos(INFINITY)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_acos(qnan)) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits64(call_asinh(0.0)) != UINT64_C(0x0000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_asinh(-0.0)) != UINT64_C(0x8000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_asinh(DBL_TRUE_MIN)) != UINT64_C(0x0000000000000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_asinh(-DBL_TRUE_MIN)) != UINT64_C(0x8000000000000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!close64(call_asinh(0.5), 0.48121182505960344750, 2.0e-15) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isfinite(call_asinh(DBL_MAX)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_asinh(INFINITY)) != UINT64_C(0x7ff0000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_asinh(-INFINITY)) != UINT64_C(0xfff0000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isnan(call_asinh(qnan)) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits64(call_acosh(1.0)) != UINT64_C(0x0000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isfinite(call_acosh(above_one)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!close64(call_acosh(2.0), 1.31695789692481670863, 2.0e-15) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isfinite(call_acosh(DBL_MAX)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_acosh(INFINITY)) != UINT64_C(0x7ff0000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isnan(call_acosh(below_one)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_acosh(-0.0)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_acosh(-INFINITY)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_acosh(qnan)) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits64(call_atanh(0.0)) != UINT64_C(0x0000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atanh(-0.0)) != UINT64_C(0x8000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atanh(DBL_TRUE_MIN)) != UINT64_C(0x0000000000000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atanh(-DBL_TRUE_MIN)) != UINT64_C(0x8000000000000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atanh(1.0)) != UINT64_C(0x7ff0000000000000) || errno != ERANGE) fail();
  errno = E2BIG;
  if (bits64(call_atanh(-1.0)) != UINT64_C(0xfff0000000000000) || errno != ERANGE) fail();
  errno = E2BIG;
  if (!close64(call_atanh(0.5), 0.54930614433405484570, 2.0e-15) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isfinite(call_atanh(below_one)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isfinite(call_atanh(above_negative_one)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isnan(call_atanh(above_one)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_atanh(below_negative_one)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_atanh(INFINITY)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_atanh(qnan)) || errno != E2BIG) fail();
}

static void check_float(void) {
  const float qnan = from_bits32(UINT32_C(0x7fc12345));
  const float below_one = from_bits32(UINT32_C(0x3f7fffff));
  const float above_one = from_bits32(UINT32_C(0x3f800001));
  const float above_negative_one = from_bits32(UINT32_C(0xbf7fffff));
  const float below_negative_one = from_bits32(UINT32_C(0xbf800001));

  errno = E2BIG;
  if (bits32(call_asinf(0.0f)) != UINT32_C(0x00000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_asinf(-0.0f)) != UINT32_C(0x80000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_asinf(FLT_TRUE_MIN)) != UINT32_C(0x00000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_asinf(-FLT_TRUE_MIN)) != UINT32_C(0x80000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_asinf(1.0f)) != UINT32_C(0x3fc90fdb) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_asinf(-1.0f)) != UINT32_C(0xbfc90fdb) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!close32(call_asinf(0.5f), 0.5235987756f, 2.0e-7f) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isfinite(call_asinf(below_one)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isnan(call_asinf(above_one)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_asinf(below_negative_one)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_asinf(INFINITY)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_asinf(-INFINITY)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_asinf(qnan)) || errno != E2BIG) fail();

  errno = E2BIG;
  if (!within_one_ulp32(call_acosf(0.0f), UINT32_C(0x3fc90fdb)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!within_one_ulp32(call_acosf(-0.0f), UINT32_C(0x3fc90fdb)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_acosf(1.0f)) != UINT32_C(0x00000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!within_one_ulp32(call_acosf(-1.0f), UINT32_C(0x40490fdb)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!close32(call_acosf(0.5f), 1.0471975512f, 2.0e-7f) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isfinite(call_acosf(below_one)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isnan(call_acosf(above_one)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_acosf(below_negative_one)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_acosf(INFINITY)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_acosf(qnan)) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits32(call_asinhf(0.0f)) != UINT32_C(0x00000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_asinhf(-0.0f)) != UINT32_C(0x80000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_asinhf(FLT_TRUE_MIN)) != UINT32_C(0x00000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_asinhf(-FLT_TRUE_MIN)) != UINT32_C(0x80000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!close32(call_asinhf(0.5f), 0.4812118251f, 2.0e-7f) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isfinite(call_asinhf(FLT_MAX)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_asinhf(INFINITY)) != UINT32_C(0x7f800000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_asinhf(-INFINITY)) != UINT32_C(0xff800000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isnan(call_asinhf(qnan)) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits32(call_acoshf(1.0f)) != UINT32_C(0x00000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isfinite(call_acoshf(above_one)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!close32(call_acoshf(2.0f), 1.3169578969f, 2.0e-7f) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isfinite(call_acoshf(FLT_MAX)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_acoshf(INFINITY)) != UINT32_C(0x7f800000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isnan(call_acoshf(below_one)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_acoshf(-0.0f)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_acoshf(-INFINITY)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_acoshf(qnan)) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits32(call_atanhf(0.0f)) != UINT32_C(0x00000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atanhf(-0.0f)) != UINT32_C(0x80000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atanhf(FLT_TRUE_MIN)) != UINT32_C(0x00000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atanhf(-FLT_TRUE_MIN)) != UINT32_C(0x80000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atanhf(1.0f)) != UINT32_C(0x7f800000) || errno != ERANGE) fail();
  errno = E2BIG;
  if (bits32(call_atanhf(-1.0f)) != UINT32_C(0xff800000) || errno != ERANGE) fail();
  errno = E2BIG;
  if (!close32(call_atanhf(0.5f), 0.5493061443f, 2.0e-7f) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isfinite(call_atanhf(below_one)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isfinite(call_atanhf(above_negative_one)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isnan(call_atanhf(above_one)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_atanhf(below_negative_one)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_atanhf(INFINITY)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isnan(call_atanhf(qnan)) || errno != E2BIG) fail();
}

int main(void) {
  check_double();
  check_float();
  static const char message[] = "LIBM_INVERSE_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
