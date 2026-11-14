// SPDX-License-Identifier: MIT
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <unistd.h>

static double (*volatile call_pow)(double, double) = pow;
static float (*volatile call_powf)(float, float) = powf;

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
  return (bits & UINT32_C(0x7f800000)) == UINT32_C(0x7f800000) &&
         (bits & UINT32_C(0x007fffff)) != 0;
}

static int is_infinite64(uint64_t bits) {
  return (bits & UINT64_C(0x7fffffffffffffff)) == UINT64_C(0x7ff0000000000000);
}

static void fail(void) {
  static const char message[] = "libm pow thunk value or errno semantics failed\n";
  const ssize_t written = write(STDERR_FILENO, message, sizeof(message) - 1);
  if (written < 0) {
    _exit(2);
  }
  _exit(1);
}

static int check_double(void) {
  union {
    uint64_t u;
    double f;
  } positive_zero = {.u = UINT64_C(0x0000000000000000)};
  union {
    uint64_t u;
    double f;
  } negative_zero = {.u = UINT64_C(0x8000000000000000)};
  union {
    uint64_t u;
    double f;
  } positive_infinity = {.u = UINT64_C(0x7ff0000000000000)};
  union {
    uint64_t u;
    double f;
  } negative_infinity = {.u = UINT64_C(0xfff0000000000000)};
  union {
    uint64_t u;
    double f;
  } nan = {.u = UINT64_C(0x7ff8123456789abc)};

  errno = E2BIG;
  if (as_u64(call_pow(2.0, 3.0)) != UINT64_C(0x4020000000000000) || errno != E2BIG) return 0;
  errno = E2BIG;
  if (as_u64(call_pow(-2.0, 3.0)) != UINT64_C(0xc020000000000000) || errno != E2BIG) return 0;
  errno = E2BIG;
  if (as_u64(call_pow(9.0, 0.5)) != UINT64_C(0x4008000000000000) || errno != E2BIG) return 0;
  errno = E2BIG;
  if (as_u64(call_pow(negative_zero.f, 3.0)) != negative_zero.u || errno != E2BIG) return 0;
  errno = 0;
  const uint64_t negative_pole = as_u64(call_pow(negative_zero.f, -3.0));
  if (!is_infinite64(negative_pole) || negative_pole != negative_infinity.u || errno != ERANGE) return 0;
  errno = 0;
  if (!is_nan64(as_u64(call_pow(-2.0, 0.5))) || errno != EDOM) return 0;
  errno = 0;
  if (as_u64(call_pow(0.0, -2.0)) != positive_infinity.u || errno != ERANGE) return 0;
  errno = 0;
  if (as_u64(call_pow(2.0, 1024.0)) != positive_infinity.u || errno != ERANGE) return 0;
  errno = 0;
  if (as_u64(call_pow(2.0, -1075.0)) != positive_zero.u || errno != ERANGE) return 0;
  errno = E2BIG;
  if (as_u64(call_pow(2.0, -1074.0)) != UINT64_C(1) || errno != E2BIG) return 0;
  errno = E2BIG;
  if (as_u64(call_pow(1.0, nan.f)) != UINT64_C(0x3ff0000000000000) || errno != E2BIG) return 0;
  errno = E2BIG;
  if (as_u64(call_pow(nan.f, 0.0)) != UINT64_C(0x3ff0000000000000) || errno != E2BIG) return 0;
  errno = E2BIG;
  if (!is_nan64(as_u64(call_pow(nan.f, 2.0))) || errno != E2BIG) return 0;
  errno = E2BIG;
  if (as_u64(call_pow(-1.0, INFINITY)) != UINT64_C(0x3ff0000000000000) || errno != E2BIG) return 0;
  errno = E2BIG;
  if (as_u64(call_pow(INFINITY, -1.0)) != positive_zero.u || errno != E2BIG) return 0;
  return 1;
}

static int check_float(void) {
  union {
    uint32_t u;
    float f;
  } positive_zero = {.u = UINT32_C(0x00000000)};
  union {
    uint32_t u;
    float f;
  } negative_zero = {.u = UINT32_C(0x80000000)};
  union {
    uint32_t u;
    float f;
  } positive_infinity = {.u = UINT32_C(0x7f800000)};
  union {
    uint32_t u;
    float f;
  } negative_infinity = {.u = UINT32_C(0xff800000)};
  union {
    uint32_t u;
    float f;
  } nan = {.u = UINT32_C(0x7fc12345)};

  errno = E2BIG;
  if (as_u32(call_powf(2.0f, 3.0f)) != UINT32_C(0x41000000) || errno != E2BIG) return 0;
  errno = E2BIG;
  if (as_u32(call_powf(-2.0f, 3.0f)) != UINT32_C(0xc1000000) || errno != E2BIG) return 0;
  errno = E2BIG;
  if (as_u32(call_powf(9.0f, 0.5f)) != UINT32_C(0x40400000) || errno != E2BIG) return 0;
  errno = E2BIG;
  if (as_u32(call_powf(negative_zero.f, 3.0f)) != negative_zero.u || errno != E2BIG) return 0;
  errno = 0;
  const uint32_t negative_pole = as_u32(call_powf(negative_zero.f, -3.0f));
  if (negative_pole != negative_infinity.u || errno != ERANGE) return 0;
  errno = 0;
  if (!is_nan32(as_u32(call_powf(-2.0f, 0.5f))) || errno != EDOM) return 0;
  errno = 0;
  if (as_u32(call_powf(0.0f, -2.0f)) != positive_infinity.u || errno != ERANGE) return 0;
  errno = 0;
  if (as_u32(call_powf(2.0f, 128.0f)) != positive_infinity.u || errno != ERANGE) return 0;
  errno = 0;
  if (as_u32(call_powf(2.0f, -150.0f)) != positive_zero.u || errno != ERANGE) return 0;
  errno = E2BIG;
  if (as_u32(call_powf(2.0f, -149.0f)) != UINT32_C(1) || errno != E2BIG) return 0;
  errno = E2BIG;
  if (as_u32(call_powf(1.0f, nan.f)) != UINT32_C(0x3f800000) || errno != E2BIG) return 0;
  errno = E2BIG;
  if (as_u32(call_powf(nan.f, 0.0f)) != UINT32_C(0x3f800000) || errno != E2BIG) return 0;
  errno = E2BIG;
  if (!is_nan32(as_u32(call_powf(nan.f, 2.0f))) || errno != E2BIG) return 0;
  errno = E2BIG;
  if (as_u32(call_powf(-1.0f, INFINITY)) != UINT32_C(0x3f800000) || errno != E2BIG) return 0;
  errno = E2BIG;
  if (as_u32(call_powf(INFINITY, -1.0f)) != positive_zero.u || errno != E2BIG) return 0;
  return 1;
}

int main(void) {
  if (!check_double() || !check_float()) {
    fail();
  }

  static const char message[] = "LIBM_POW_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
