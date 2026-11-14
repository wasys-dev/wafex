// SPDX-License-Identifier: MIT
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static double (*volatile call_sinh)(double) = sinh;
static double (*volatile call_cosh)(double) = cosh;
static double (*volatile call_tanh)(double) = tanh;
static float (*volatile call_sinhf)(float) = sinhf;
static float (*volatile call_coshf)(float) = coshf;
static float (*volatile call_tanhf)(float) = tanhf;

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
  static const char message[] = "libm hyperbolic thunk result or errno mismatch\n";
  if (write(STDERR_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(1);
}

static void check_double(void) {
  const double qnan = from_bits64(UINT64_C(0x7ff8123456789abc));

  errno = E2BIG;
  if (bits64(call_sinh(0.0)) != UINT64_C(0x0000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_sinh(-0.0)) != UINT64_C(0x8000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_cosh(0.0)) != UINT64_C(0x3ff0000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_cosh(-0.0)) != UINT64_C(0x3ff0000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_tanh(0.0)) != UINT64_C(0x0000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_tanh(-0.0)) != UINT64_C(0x8000000000000000) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits64(call_sinh(INFINITY)) != UINT64_C(0x7ff0000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_sinh(-INFINITY)) != UINT64_C(0xfff0000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_cosh(INFINITY)) != UINT64_C(0x7ff0000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_cosh(-INFINITY)) != UINT64_C(0x7ff0000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_tanh(INFINITY)) != UINT64_C(0x3ff0000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_tanh(-INFINITY)) != UINT64_C(0xbff0000000000000) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits64(call_sinh(qnan)) != UINT64_C(0x7ff8123456789abc) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_cosh(qnan)) != UINT64_C(0x7ff8123456789abc) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_tanh(qnan)) != UINT64_C(0x7ff8123456789abc) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits64(call_sinh(DBL_TRUE_MIN)) != UINT64_C(0x0000000000000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_sinh(-DBL_TRUE_MIN)) != UINT64_C(0x8000000000000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_cosh(DBL_TRUE_MIN)) != UINT64_C(0x3ff0000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_tanh(DBL_TRUE_MIN)) != UINT64_C(0x0000000000000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_tanh(-DBL_TRUE_MIN)) != UINT64_C(0x8000000000000001) || errno != E2BIG) fail();

  errno = E2BIG;
  if (!close64(call_sinh(1.0), 1.1752011936438014569, 2.0e-15) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!close64(call_cosh(1.0), 1.5430806348152437785, 2.0e-15) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!close64(call_tanh(1.0), 0.7615941559557648881, 2.0e-15) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!signbit(call_sinh(-1.0)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!close64(call_sinh(710.0) / 1.0e308, 1.1169973830808555, 2.0e-14) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits64(call_sinh(1000.0)) != UINT64_C(0x7ff0000000000000) || errno != ERANGE) fail();
  errno = E2BIG;
  if (bits64(call_sinh(-1000.0)) != UINT64_C(0xfff0000000000000) || errno != ERANGE) fail();
  errno = E2BIG;
  if (bits64(call_cosh(1000.0)) != UINT64_C(0x7ff0000000000000) || errno != ERANGE) fail();
  errno = E2BIG;
  if (bits64(call_cosh(-1000.0)) != UINT64_C(0x7ff0000000000000) || errno != ERANGE) fail();
  errno = E2BIG;
  if (bits64(call_tanh(1000.0)) != UINT64_C(0x3ff0000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_tanh(-1000.0)) != UINT64_C(0xbff0000000000000) || errno != E2BIG) fail();
}

static void check_float(void) {
  const float qnan = from_bits32(UINT32_C(0x7fc12345));

  errno = E2BIG;
  if (bits32(call_sinhf(0.0f)) != UINT32_C(0x00000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_sinhf(-0.0f)) != UINT32_C(0x80000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_coshf(0.0f)) != UINT32_C(0x3f800000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_coshf(-0.0f)) != UINT32_C(0x3f800000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_tanhf(0.0f)) != UINT32_C(0x00000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_tanhf(-0.0f)) != UINT32_C(0x80000000) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits32(call_sinhf(INFINITY)) != UINT32_C(0x7f800000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_sinhf(-INFINITY)) != UINT32_C(0xff800000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_coshf(INFINITY)) != UINT32_C(0x7f800000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_coshf(-INFINITY)) != UINT32_C(0x7f800000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_tanhf(INFINITY)) != UINT32_C(0x3f800000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_tanhf(-INFINITY)) != UINT32_C(0xbf800000) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits32(call_sinhf(qnan)) != UINT32_C(0x7fc12345) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_coshf(qnan)) != UINT32_C(0x7fc12345) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_tanhf(qnan)) != UINT32_C(0x7fc12345) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits32(call_sinhf(FLT_TRUE_MIN)) != UINT32_C(0x00000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_sinhf(-FLT_TRUE_MIN)) != UINT32_C(0x80000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_coshf(FLT_TRUE_MIN)) != UINT32_C(0x3f800000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_tanhf(FLT_TRUE_MIN)) != UINT32_C(0x00000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_tanhf(-FLT_TRUE_MIN)) != UINT32_C(0x80000001) || errno != E2BIG) fail();

  errno = E2BIG;
  if (!close32(call_sinhf(1.0f), 1.1752011936f, 2.0e-7f) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!close32(call_coshf(1.0f), 1.5430806348f, 2.0e-7f) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!close32(call_tanhf(1.0f), 0.7615941559f, 2.0e-7f) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!signbit(call_sinhf(-1.0f)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!close32(call_sinhf(80.0f) / 5.5e34f, 0.503692925f, 2.0e-6f) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits32(call_sinhf(90.0f)) != UINT32_C(0x7f800000) || errno != ERANGE) fail();
  errno = E2BIG;
  if (bits32(call_sinhf(-90.0f)) != UINT32_C(0xff800000) || errno != ERANGE) fail();
  errno = E2BIG;
  if (bits32(call_coshf(90.0f)) != UINT32_C(0x7f800000) || errno != ERANGE) fail();
  errno = E2BIG;
  if (bits32(call_coshf(-90.0f)) != UINT32_C(0x7f800000) || errno != ERANGE) fail();
  errno = E2BIG;
  if (bits32(call_tanhf(90.0f)) != UINT32_C(0x3f800000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_tanhf(-90.0f)) != UINT32_C(0xbf800000) || errno != E2BIG) fail();
}

int main(void) {
  check_double();
  check_float();
  static const char message[] = "LIBM_HYPERBOLIC_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
