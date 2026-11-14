// SPDX-License-Identifier: MIT
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <unistd.h>

static double (*volatile call_sqrt)(double) = sqrt;
static float (*volatile call_sqrtf)(float) = sqrtf;

static uint64_t as_u64(double value) {
  union {
    double f;
    uint64_t u;
  } bits = {.f = value};
  return bits.u;
}

static uint32_t as_u32(float value) {
  union {
    float f;
    uint32_t u;
  } bits = {.f = value};
  return bits.u;
}

static int is_nan64(uint64_t bits) {
  return (bits & UINT64_C(0x7ff0000000000000)) == UINT64_C(0x7ff0000000000000) &&
         (bits & UINT64_C(0x000fffffffffffff)) != 0;
}

static int is_nan32(uint32_t bits) {
  return (bits & UINT32_C(0x7f800000)) == UINT32_C(0x7f800000) && (bits & UINT32_C(0x007fffff)) != 0;
}

static void fail(void) {
  static const char message[] = "libm sqrt thunk value or errno semantics failed\n";
  const ssize_t written = write(STDERR_FILENO, message, sizeof(message) - 1);
  if (written < 0) {
    _exit(2);
  }
  _exit(1);
}

int main(void) {
  union {
    uint64_t u;
    double f;
  } double_positive_zero = {.u = UINT64_C(0x0000000000000000)};
  union {
    uint64_t u;
    double f;
  } double_negative_zero = {.u = UINT64_C(0x8000000000000000)};
  union {
    uint64_t u;
    double f;
  } double_infinity = {.u = UINT64_C(0x7ff0000000000000)};
  union {
    uint64_t u;
    double f;
  } double_nan = {.u = UINT64_C(0x7ff8123456789abc)};

  errno = E2BIG;
  if (as_u64(call_sqrt(4.0)) != UINT64_C(0x4000000000000000) || errno != E2BIG ||
      as_u64(call_sqrt(2.0)) != UINT64_C(0x3ff6a09e667f3bcd) || errno != E2BIG ||
      as_u64(call_sqrt(double_positive_zero.f)) != double_positive_zero.u || errno != E2BIG ||
      as_u64(call_sqrt(double_negative_zero.f)) != double_negative_zero.u || errno != E2BIG ||
      as_u64(call_sqrt(double_infinity.f)) != double_infinity.u || errno != E2BIG ||
      !is_nan64(as_u64(call_sqrt(double_nan.f))) || errno != E2BIG) {
    fail();
  }
  errno = 0;
  if (!is_nan64(as_u64(call_sqrt(-1.0))) || errno != EDOM) {
    fail();
  }

  union {
    uint32_t u;
    float f;
  } float_positive_zero = {.u = UINT32_C(0x00000000)};
  union {
    uint32_t u;
    float f;
  } float_negative_zero = {.u = UINT32_C(0x80000000)};
  union {
    uint32_t u;
    float f;
  } float_infinity = {.u = UINT32_C(0x7f800000)};
  union {
    uint32_t u;
    float f;
  } float_nan = {.u = UINT32_C(0x7fc12345)};

  errno = E2BIG;
  if (as_u32(call_sqrtf(4.0f)) != UINT32_C(0x40000000) || errno != E2BIG ||
      as_u32(call_sqrtf(2.0f)) != UINT32_C(0x3fb504f3) || errno != E2BIG ||
      as_u32(call_sqrtf(float_positive_zero.f)) != float_positive_zero.u || errno != E2BIG ||
      as_u32(call_sqrtf(float_negative_zero.f)) != float_negative_zero.u || errno != E2BIG ||
      as_u32(call_sqrtf(float_infinity.f)) != float_infinity.u || errno != E2BIG ||
      !is_nan32(as_u32(call_sqrtf(float_nan.f))) || errno != E2BIG) {
    fail();
  }
  errno = 0;
  if (!is_nan32(as_u32(call_sqrtf(-1.0f))) || errno != EDOM) {
    fail();
  }

  static const char message[] = "LIBM_SQRT_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
