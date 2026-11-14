// SPDX-License-Identifier: MIT
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static double (*volatile call_atan)(double) = atan;
static float (*volatile call_atanf)(float) = atanf;
static double (*volatile call_atan2)(double, double) = atan2;
static float (*volatile call_atan2f)(float, float) = atan2f;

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

static void fail(void) {
  static const char message[] = "libm atan thunk result or errno mismatch\n";
  if (write(STDERR_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(1);
}

static void check_atan(void) {
  const double qnan64 = from_bits64(UINT64_C(0x7ff8123456789abc));
  const float qnan32 = from_bits32(UINT32_C(0x7fc12345));

  errno = E2BIG;
  if (bits64(call_atan(0.0)) != UINT64_C(0x0000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan(-0.0)) != UINT64_C(0x8000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan(INFINITY)) != UINT64_C(0x3ff921fb54442d18) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan(-INFINITY)) != UINT64_C(0xbff921fb54442d18) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan(qnan64)) != UINT64_C(0x7ff8123456789abc) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan(1.0)) != UINT64_C(0x3fe921fb54442d18) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits32(call_atanf(0.0f)) != UINT32_C(0x00000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atanf(-0.0f)) != UINT32_C(0x80000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atanf(INFINITY)) != UINT32_C(0x3fc90fdb) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atanf(-INFINITY)) != UINT32_C(0xbfc90fdb) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atanf(qnan32)) != UINT32_C(0x7fc12345) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atanf(1.0f)) != UINT32_C(0x3f490fdb) || errno != E2BIG) fail();
}

static void check_atan2(void) {
  const double qnan64 = from_bits64(UINT64_C(0x7ff8123456789abc));
  const float qnan32 = from_bits32(UINT32_C(0x7fc12345));

  errno = E2BIG;
  if (bits64(call_atan2(0.0, 0.0)) != UINT64_C(0x0000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(-0.0, 0.0)) != UINT64_C(0x8000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(0.0, -0.0)) != UINT64_C(0x400921fb54442d18) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(-0.0, -0.0)) != UINT64_C(0xc00921fb54442d18) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(INFINITY, INFINITY)) != UINT64_C(0x3fe921fb54442d18) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(-INFINITY, INFINITY)) != UINT64_C(0xbfe921fb54442d18) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(INFINITY, -INFINITY)) != UINT64_C(0x4002d97c7f3321d2) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(1.0, 1.0)) != UINT64_C(0x3fe921fb54442d18) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(qnan64, 1.0)) != UINT64_C(0x7ff8123456789abc) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(1.0, qnan64)) != UINT64_C(0x7ff8123456789abc) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(DBL_MIN, DBL_MAX)) != UINT64_C(0x0000000000000000) || errno != ERANGE) fail();
  errno = E2BIG;
  if (bits64(call_atan2(-DBL_MIN, DBL_MAX)) != UINT64_C(0x8000000000000000) || errno != ERANGE) fail();
  errno = E2BIG;
  if (bits64(call_atan2(DBL_MIN, 2.0)) != UINT64_C(0x0008000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(DBL_TRUE_MIN, 1.0)) != UINT64_C(0x0000000000000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(DBL_MIN, -DBL_MAX)) != UINT64_C(0x400921fb54442d18) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(-DBL_MIN, -DBL_MAX)) != UINT64_C(0xc00921fb54442d18) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(DBL_MIN, INFINITY)) != UINT64_C(0x0000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(-DBL_MIN, INFINITY)) != UINT64_C(0x8000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(DBL_MIN, -INFINITY)) != UINT64_C(0x400921fb54442d18) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(-DBL_MIN, -INFINITY)) != UINT64_C(0xc00921fb54442d18) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(0.0, INFINITY)) != UINT64_C(0x0000000000000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits64(call_atan2(-0.0, -INFINITY)) != UINT64_C(0xc00921fb54442d18) || errno != E2BIG) fail();

  errno = E2BIG;
  if (bits32(call_atan2f(0.0f, 0.0f)) != UINT32_C(0x00000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(-0.0f, 0.0f)) != UINT32_C(0x80000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(0.0f, -0.0f)) != UINT32_C(0x40490fdb) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(-0.0f, -0.0f)) != UINT32_C(0xc0490fdb) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(INFINITY, INFINITY)) != UINT32_C(0x3f490fdb) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(-INFINITY, INFINITY)) != UINT32_C(0xbf490fdb) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(INFINITY, -INFINITY)) != UINT32_C(0x4016cbe4) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(1.0f, 1.0f)) != UINT32_C(0x3f490fdb) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(qnan32, 1.0f)) != UINT32_C(0x7fc12345) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(1.0f, qnan32)) != UINT32_C(0x7fc12345) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(FLT_MIN, FLT_MAX)) != UINT32_C(0x00000000) || errno != ERANGE) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(-FLT_MIN, FLT_MAX)) != UINT32_C(0x80000000) || errno != ERANGE) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(FLT_MIN, 2.0f)) != UINT32_C(0x00400000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(FLT_TRUE_MIN, 1.0f)) != UINT32_C(0x00000001) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(FLT_MIN, -FLT_MAX)) != UINT32_C(0x40490fdb) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(-FLT_MIN, -FLT_MAX)) != UINT32_C(0xc0490fdb) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(FLT_MIN, INFINITY)) != UINT32_C(0x00000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(-FLT_MIN, INFINITY)) != UINT32_C(0x80000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(FLT_MIN, -INFINITY)) != UINT32_C(0x40490fdb) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(-FLT_MIN, -INFINITY)) != UINT32_C(0xc0490fdb) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(0.0f, INFINITY)) != UINT32_C(0x00000000) || errno != E2BIG) fail();
  errno = E2BIG;
  if (bits32(call_atan2f(-0.0f, -INFINITY)) != UINT32_C(0xc0490fdb) || errno != E2BIG) fail();
}

int main(void) {
  check_atan();
  check_atan2();
  static const char message[] = "LIBM_ATAN_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
