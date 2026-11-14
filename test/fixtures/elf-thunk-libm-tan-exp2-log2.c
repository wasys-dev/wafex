// SPDX-License-Identifier: MIT
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static double (*volatile call_tan)(double) = tan;
static float (*volatile call_tanf)(float) = tanf;
static double (*volatile call_exp2)(double) = exp2;
static float (*volatile call_exp2f)(float) = exp2f;
static double (*volatile call_log2)(double) = log2;
static float (*volatile call_log2f)(float) = log2f;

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

static int is_nan64(double value) {
  return (bits64(value) & UINT64_C(0x7ff0000000000000)) == UINT64_C(0x7ff0000000000000) &&
         (bits64(value) & UINT64_C(0x000fffffffffffff)) != 0;
}

static int is_nan32(float value) {
  return (bits32(value) & UINT32_C(0x7f800000)) == UINT32_C(0x7f800000) &&
         (bits32(value) & UINT32_C(0x007fffff)) != 0;
}

static int near64(double value, double expected, double tolerance) {
  return value > expected - tolerance && value < expected + tolerance;
}

static int near32(float value, float expected, float tolerance) {
  return value > expected - tolerance && value < expected + tolerance;
}

static void fail(void) {
  static const char message[] = "libm tan/exp2/log2 thunk check failed\n";
  if (write(STDERR_FILENO, message, sizeof(message) - 1) < 0) {
    _exit(2);
  }
  _exit(1);
}

static void check_tan(void) {
  union { uint64_t u; double f; } negzero64 = {.u = UINT64_C(0x8000000000000000)};
  union { uint32_t u; float f; } negzero32 = {.u = UINT32_C(0x80000000)};
  union { uint64_t u; double f; } qnan64 = {.u = UINT64_C(0x7ff8123456789abc)};
  union { uint32_t u; float f; } qnan32 = {.u = UINT32_C(0x7fc12345)};

  errno = E2BIG;
  if (bits64(call_tan(0.0)) != 0 || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_tan(negzero64.f)) != negzero64.u || errno != E2BIG) fail();
  errno = E2BIG;
  if (!near64(call_tan(0.5), 0.5463024898437905, 2e-15) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!is_nan64(call_tan(INFINITY)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!is_nan64(call_tan(qnan64.f)) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits32(call_tanf(0.0f)) != 0 || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_tanf(negzero32.f)) != negzero32.u || errno != E2BIG) fail();
  errno = E2BIG;
  if (!near32(call_tanf(0.5f), 0.5463025f, 2e-7f) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!is_nan32(call_tanf(-INFINITY)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!is_nan32(call_tanf(qnan32.f)) || errno != E2BIG) fail();
}

static void check_exp2(void) {
  union { uint64_t u; double f; } qnan64 = {.u = UINT64_C(0x7ff8123456789abc)};
  union { uint32_t u; float f; } qnan32 = {.u = UINT32_C(0x7fc12345)};

  errno = E2BIG;
  if (call_exp2(10.0) != 1024.0 || errno != E2BIG) fail();
  errno = E2BIG;
  if (call_exp2(0.0) != 1.0 || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isinf(call_exp2(1024.0)) || errno != ERANGE) fail();
  errno = E2BIG;
  if (call_exp2(-1075.0) != 0.0 || errno != ERANGE) fail();
  errno = E2BIG;
  if (!is_nan64(call_exp2(qnan64.f)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isinf(call_exp2(INFINITY)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (call_exp2(-INFINITY) != 0.0 || errno != E2BIG) fail();

  errno = E2BIG;
  if (call_exp2f(8.0f) != 256.0f || errno != E2BIG) fail();
  errno = E2BIG;
  if (call_exp2f(0.0f) != 1.0f || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isinf(call_exp2f(128.0f)) || errno != ERANGE) fail();
  errno = E2BIG;
  if (call_exp2f(-200.0f) != 0.0f || errno != ERANGE) fail();
  errno = E2BIG;
  if (!is_nan32(call_exp2f(qnan32.f)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isinf(call_exp2f(INFINITY)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (call_exp2f(-INFINITY) != 0.0f || errno != E2BIG) fail();
}

static void check_log2(void) {
  union { uint64_t u; double f; } qnan64 = {.u = UINT64_C(0x7ff8123456789abc)};
  union { uint32_t u; float f; } qnan32 = {.u = UINT32_C(0x7fc12345)};

  errno = E2BIG;
  if (call_log2(8.0) != 3.0 || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isnan(call_log2(-1.0)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isinf(call_log2(0.0)) || !signbit(call_log2(0.0)) || errno != ERANGE) fail();
  errno = E2BIG;
  if (!isinf(call_log2(INFINITY)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!is_nan64(call_log2(qnan64.f)) || errno != E2BIG) fail();

  errno = E2BIG;
  if (call_log2f(8.0f) != 3.0f || errno != E2BIG) fail();
  errno = E2BIG;
  if (!isnan(call_log2f(-1.0f)) || errno != EDOM) fail();
  errno = E2BIG;
  if (!isinf(call_log2f(0.0f)) || !signbit(call_log2f(0.0f)) || errno != ERANGE) fail();
  errno = E2BIG;
  if (!isinf(call_log2f(INFINITY)) || errno != E2BIG) fail();
  errno = E2BIG;
  if (!is_nan32(call_log2f(qnan32.f)) || errno != E2BIG) fail();
}

int main(void) {
  check_tan();
  check_exp2();
  check_log2();

  static const char message[] = "LIBM_TAN_EXP2_LOG2_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
