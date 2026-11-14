// SPDX-License-Identifier: MIT
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static double (*volatile call_sin)(double) = sin;
static double (*volatile call_cos)(double) = cos;
static float (*volatile call_sinf)(float) = sinf;
static float (*volatile call_cosf)(float) = cosf;

static uint64_t as_u64(double value) {
  uint64_t bits;
  memcpy(&bits, &value, sizeof(bits));
  return bits;
}

static uint32_t as_u32(float value) {
  uint32_t bits;
  memcpy(&bits, &value, sizeof(bits));
  return bits;
}

static uint64_t ordered_u64(uint64_t bits) {
  return (bits >> 63) ? ~bits : (bits | (UINT64_C(1) << 63));
}

static uint32_t ordered_u32(uint32_t bits) {
  return (bits >> 31) ? ~bits : (bits | (UINT32_C(1) << 31));
}

static uint64_t ulp_distance64(uint64_t left, uint64_t right) {
  const uint64_t ordered_left = ordered_u64(left);
  const uint64_t ordered_right = ordered_u64(right);
  return ordered_left > ordered_right ? ordered_left - ordered_right : ordered_right - ordered_left;
}

static uint32_t ulp_distance32(uint32_t left, uint32_t right) {
  const uint32_t ordered_left = ordered_u32(left);
  const uint32_t ordered_right = ordered_u32(right);
  return ordered_left > ordered_right ? ordered_left - ordered_right : ordered_right - ordered_left;
}

static int is_nan64(uint64_t bits) {
  return (bits & UINT64_C(0x7ff0000000000000)) == UINT64_C(0x7ff0000000000000) &&
         (bits & UINT64_C(0x000fffffffffffff)) != 0;
}

static int is_nan32(uint32_t bits) {
  return (bits & UINT32_C(0x7f800000)) == UINT32_C(0x7f800000) &&
         (bits & UINT32_C(0x007fffff)) != 0;
}

static void fail(void) {
  static const char message[] = "libm trig thunk value or errno semantics failed\n";
  const ssize_t written = write(STDERR_FILENO, message, sizeof(message) - 1);
  if (written < 0) {
    _exit(2);
  }
  _exit(1);
}

static int check_trig64(void) {
  union {
    uint64_t u;
    double f;
  } qnan = {.u = UINT64_C(0x7ff8123456789abc)};
  union {
    uint64_t u;
    double f;
  } infinity = {.u = UINT64_C(0x7ff0000000000000)};
  union {
    uint64_t u;
    double f;
  } negative_zero = {.u = UINT64_C(0x8000000000000000)};

  errno = E2BIG;
  if (ulp_distance64(as_u64(call_sin(0.5)), UINT64_C(0x3fdeaee8744b05f0)) > 4 || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (ulp_distance64(as_u64(call_cos(2.5)), UINT64_C(0xbfe9a2f7ef858b7d)) > 4 || errno != E2BIG) {
    return 0;
  }
  if (as_u64(call_sin(negative_zero.f)) != negative_zero.u) {
    return 0;
  }
  if (as_u64(call_cos(negative_zero.f)) != UINT64_C(0x3ff0000000000000)) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan64(as_u64(call_sin(qnan.f))) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan64(as_u64(call_cos(qnan.f))) || errno != E2BIG) {
    return 0;
  }
  errno = 0;
  if (!is_nan64(as_u64(call_sin(infinity.f))) || errno != EDOM) {
    return 0;
  }
  errno = 0;
  if (!is_nan64(as_u64(call_cos(-infinity.f))) || errno != EDOM) {
    return 0;
  }
  return 1;
}

static int check_trig32(void) {
  union {
    uint32_t u;
    float f;
  } qnan = {.u = UINT32_C(0x7fc12345)};
  union {
    uint32_t u;
    float f;
  } infinity = {.u = UINT32_C(0x7f800000)};
  union {
    uint32_t u;
    float f;
  } negative_zero = {.u = UINT32_C(0x80000000)};

  errno = E2BIG;
  if (ulp_distance32(as_u32(call_sinf(-2.5f)), UINT32_C(0xbf193578)) > 4 || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (ulp_distance32(as_u32(call_cosf(0.5f)), UINT32_C(0x3f60a940)) > 4 || errno != E2BIG) {
    return 0;
  }
  if (as_u32(call_sinf(negative_zero.f)) != negative_zero.u) {
    return 0;
  }
  if (as_u32(call_cosf(negative_zero.f)) != UINT32_C(0x3f800000)) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan32(as_u32(call_sinf(qnan.f))) || errno != E2BIG) {
    return 0;
  }
  errno = 0;
  if (!is_nan32(as_u32(call_cosf(-infinity.f))) || errno != EDOM) {
    return 0;
  }
  return 1;
}

int main(void) {
  if (!check_trig64() || !check_trig32()) {
    fail();
  }

  static const char message[] = "LIBM_TRIG_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
