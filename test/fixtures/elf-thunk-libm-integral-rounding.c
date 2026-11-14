// SPDX-License-Identifier: MIT
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static double (*volatile call_floor)(double) = floor;
static float (*volatile call_floorf)(float) = floorf;
static double (*volatile call_ceil)(double) = ceil;
static float (*volatile call_ceilf)(float) = ceilf;
static double (*volatile call_trunc)(double) = trunc;
static float (*volatile call_truncf)(float) = truncf;
static double (*volatile call_round)(double) = round;
static float (*volatile call_roundf)(float) = roundf;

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
  const uint64_t bits = bits64(value);
  return (bits & UINT64_C(0x7ff0000000000000)) == UINT64_C(0x7ff0000000000000) &&
         (bits & UINT64_C(0x000fffffffffffff)) != 0;
}

static int is_nan32(float value) {
  const uint32_t bits = bits32(value);
  return (bits & UINT32_C(0x7f800000)) == UINT32_C(0x7f800000) &&
         (bits & UINT32_C(0x007fffff)) != 0;
}

#define CHECK64(function, input, expected) \
  do { \
    errno = EDOM; \
    if (bits64(function(input)) != (expected) || errno != EDOM) return 0; \
  } while (0)

#define CHECK32(function, input, expected) \
  do { \
    errno = EDOM; \
    if (bits32(function(input)) != (expected) || errno != EDOM) return 0; \
  } while (0)

#define CHECK64_NAN(function, input) \
  do { \
    errno = EDOM; \
    if (!is_nan64(function(input)) || errno != EDOM) return 0; \
  } while (0)

#define CHECK32_NAN(function, input) \
  do { \
    errno = EDOM; \
    if (!is_nan32(function(input)) || errno != EDOM) return 0; \
  } while (0)

static int check_double_rounding(void) {
  union {
    uint64_t bits;
    double value;
  } negative_zero = {.bits = UINT64_C(0x8000000000000000)},
    quiet_nan = {.bits = UINT64_C(0xfff8123456789abc)};

  CHECK64(call_floor, 1.75, UINT64_C(0x3ff0000000000000));
  CHECK64(call_floor, -1.75, UINT64_C(0xc000000000000000));
  CHECK64(call_floor, negative_zero.value, UINT64_C(0x8000000000000000));
  CHECK64(call_ceil, -1.75, UINT64_C(0xbff0000000000000));
  CHECK64(call_ceil, -0.25, UINT64_C(0x8000000000000000));
  CHECK64(call_ceil, negative_zero.value, UINT64_C(0x8000000000000000));
  CHECK64(call_trunc, -1.75, UINT64_C(0xbff0000000000000));
  CHECK64(call_trunc, -0.25, UINT64_C(0x8000000000000000));
  CHECK64(call_trunc, negative_zero.value, UINT64_C(0x8000000000000000));
  CHECK64(call_round, 0.5, UINT64_C(0x3ff0000000000000));
  CHECK64(call_round, -0.5, UINT64_C(0xbff0000000000000));
  CHECK64(call_round, 1.5, UINT64_C(0x4000000000000000));
  CHECK64(call_round, -1.5, UINT64_C(0xc000000000000000));
  CHECK64(call_round, -0.25, UINT64_C(0x8000000000000000));
  CHECK64(call_round, negative_zero.value, UINT64_C(0x8000000000000000));
  CHECK64(call_floor, -INFINITY, UINT64_C(0xfff0000000000000));
  CHECK64(call_ceil, INFINITY, UINT64_C(0x7ff0000000000000));
  CHECK64(call_trunc, INFINITY, UINT64_C(0x7ff0000000000000));
  CHECK64(call_round, -INFINITY, UINT64_C(0xfff0000000000000));
  CHECK64_NAN(call_floor, quiet_nan.value);
  CHECK64_NAN(call_ceil, quiet_nan.value);
  CHECK64_NAN(call_trunc, quiet_nan.value);
  CHECK64_NAN(call_round, quiet_nan.value);
  return 1;
}

static int check_float_rounding(void) {
  union {
    uint32_t bits;
    float value;
  } negative_zero = {.bits = UINT32_C(0x80000000)},
    quiet_nan = {.bits = UINT32_C(0xffc12345)};

  CHECK32(call_floorf, 1.75f, UINT32_C(0x3f800000));
  CHECK32(call_floorf, -1.75f, UINT32_C(0xc0000000));
  CHECK32(call_floorf, negative_zero.value, UINT32_C(0x80000000));
  CHECK32(call_ceilf, -1.75f, UINT32_C(0xbf800000));
  CHECK32(call_ceilf, -0.25f, UINT32_C(0x80000000));
  CHECK32(call_ceilf, negative_zero.value, UINT32_C(0x80000000));
  CHECK32(call_truncf, -1.75f, UINT32_C(0xbf800000));
  CHECK32(call_truncf, -0.25f, UINT32_C(0x80000000));
  CHECK32(call_truncf, negative_zero.value, UINT32_C(0x80000000));
  CHECK32(call_roundf, 0.5f, UINT32_C(0x3f800000));
  CHECK32(call_roundf, -0.5f, UINT32_C(0xbf800000));
  CHECK32(call_roundf, 1.5f, UINT32_C(0x40000000));
  CHECK32(call_roundf, -1.5f, UINT32_C(0xc0000000));
  CHECK32(call_roundf, -0.25f, UINT32_C(0x80000000));
  CHECK32(call_roundf, negative_zero.value, UINT32_C(0x80000000));
  CHECK32(call_floorf, -INFINITY, UINT32_C(0xff800000));
  CHECK32(call_ceilf, INFINITY, UINT32_C(0x7f800000));
  CHECK32(call_truncf, INFINITY, UINT32_C(0x7f800000));
  CHECK32(call_roundf, -INFINITY, UINT32_C(0xff800000));
  CHECK32_NAN(call_floorf, quiet_nan.value);
  CHECK32_NAN(call_ceilf, quiet_nan.value);
  CHECK32_NAN(call_truncf, quiet_nan.value);
  CHECK32_NAN(call_roundf, quiet_nan.value);
  return 1;
}

int main(void) {
  if (!check_double_rounding() || !check_float_rounding()) {
    static const char failure[] = "LIBM_INTEGRAL_ROUNDING_FAIL\n";
    if (write(STDERR_FILENO, failure, sizeof(failure) - 1) != (ssize_t)(sizeof(failure) - 1)) {
      return 2;
    }
    return 1;
  }

  static const char success[] = "LIBM_INTEGRAL_ROUNDING_OK\n";
  if (write(STDOUT_FILENO, success, sizeof(success) - 1) != (ssize_t)(sizeof(success) - 1)) {
    return 2;
  }
  return 7;
}
