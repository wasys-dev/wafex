// SPDX-License-Identifier: MIT
#include <math.h>
#include <stdint.h>
#include <unistd.h>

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

static void fail(void) {
  static const char message[] = "libm thunk bit semantics failed\n";
  if (write(STDERR_FILENO, message, sizeof(message) - 1) < 0) {
    _exit(2);
  }
  _exit(1);
}

int main(void) {
  double (*volatile call_fabs)(double) = fabs;
  float (*volatile call_fabsf)(float) = fabsf;
  double (*volatile call_copysign)(double, double) = copysign;
  float (*volatile call_copysignf)(float, float) = copysignf;
  double (*volatile call_fmin)(double, double) = fmin;
  double (*volatile call_fmax)(double, double) = fmax;
  float (*volatile call_fminf)(float, float) = fminf;
  float (*volatile call_fmaxf)(float, float) = fmaxf;

  union {
    uint64_t u;
    double f;
  } double_nan = {.u = UINT64_C(0xfff8123456789abc)};
  union {
    uint32_t u;
    float f;
  } float_nan = {.u = UINT32_C(0xffc12345)};
  union {
    uint64_t u;
    double f;
  } double_sign = {.u = UINT64_C(0x8000000000000000)};
  union {
    uint32_t u;
    float f;
  } float_sign = {.u = UINT32_C(0x80000000)};

  union {
    uint64_t u;
    double f;
  } double_positive_zero = {.u = UINT64_C(0x0000000000000000)};
  union {
    uint32_t u;
    float f;
  } float_positive_zero = {.u = UINT32_C(0x00000000)};

  if (as_u64(call_fabs(double_sign.f)) != UINT64_C(0x0000000000000000) ||
      as_u64(call_fabs(double_nan.f)) != UINT64_C(0x7ff8123456789abc) ||
      as_u64(call_copysign(double_nan.f, 1.0)) != UINT64_C(0x7ff8123456789abc) ||
      as_u64(call_copysign(1.5, double_sign.f)) != UINT64_C(0xbff8000000000000) ||
      as_u64(call_fmin(1.25, 2.5)) != UINT64_C(0x3ff4000000000000) ||
      as_u64(call_fmax(1.25, 2.5)) != UINT64_C(0x4004000000000000) ||
      as_u64(call_fmin(double_nan.f, 1.25)) != UINT64_C(0x3ff4000000000000) ||
      as_u64(call_fmin(1.25, double_nan.f)) != UINT64_C(0x3ff4000000000000) ||
      as_u64(call_fmax(double_nan.f, 1.25)) != UINT64_C(0x3ff4000000000000) ||
      as_u64(call_fmax(1.25, double_nan.f)) != UINT64_C(0x3ff4000000000000) ||
      as_u64(call_fmin(double_positive_zero.f, double_sign.f)) != UINT64_C(0x8000000000000000) ||
      as_u64(call_fmax(double_sign.f, double_positive_zero.f)) != UINT64_C(0x0000000000000000)) {
    fail();
  }

  if (as_u32(call_fabsf(float_sign.f)) != UINT32_C(0x00000000) ||
      as_u32(call_fabsf(float_nan.f)) != UINT32_C(0x7fc12345) ||
      as_u32(call_copysignf(float_nan.f, 1.0f)) != UINT32_C(0x7fc12345) ||
      as_u32(call_copysignf(1.5f, float_sign.f)) != UINT32_C(0xbfc00000) ||
      as_u32(call_fminf(1.25f, 2.5f)) != UINT32_C(0x3fa00000) ||
      as_u32(call_fmaxf(1.25f, 2.5f)) != UINT32_C(0x40200000) ||
      as_u32(call_fminf(float_nan.f, 1.25f)) != UINT32_C(0x3fa00000) ||
      as_u32(call_fminf(1.25f, float_nan.f)) != UINT32_C(0x3fa00000) ||
      as_u32(call_fmaxf(float_nan.f, 1.25f)) != UINT32_C(0x3fa00000) ||
      as_u32(call_fmaxf(1.25f, float_nan.f)) != UINT32_C(0x3fa00000) ||
      as_u32(call_fminf(float_positive_zero.f, float_sign.f)) != UINT32_C(0x80000000) ||
      as_u32(call_fmaxf(float_sign.f, float_positive_zero.f)) != UINT32_C(0x00000000)) {
    fail();
  }

  static const char message[] = "LIBM_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
