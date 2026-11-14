// SPDX-License-Identifier: MIT
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <unistd.h>

static double (*volatile call_log)(double) = log;
static float (*volatile call_logf)(float) = logf;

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

static void fail(void) {
  static const char message[] = "libm log thunk value or errno semantics failed\n";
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
  } positive_zero = {.u = UINT64_C(0x0000000000000000)};
  union {
    uint64_t u;
    double f;
  } negative_zero = {.u = UINT64_C(0x8000000000000000)};
  union {
    uint64_t u;
    double f;
  } infinity = {.u = UINT64_C(0x7ff0000000000000)};
  union {
    uint64_t u;
    double f;
  } negative_infinity = {.u = UINT64_C(0xfff0000000000000)};
  union {
    uint64_t u;
    double f;
  } nan = {.u = UINT64_C(0x7ff8123456789abc)};

  errno = E2BIG;
  if (as_u64(call_log(1.0)) != UINT64_C(0x0000000000000000) || errno != E2BIG) {
    fail();
  }
  errno = E2BIG;
  if (!(call_log(2.0) > 0.0) || errno != E2BIG) {
    fail();
  }
  errno = E2BIG;
  if (as_u64(call_log(infinity.f)) != infinity.u || errno != E2BIG) {
    fail();
  }
  errno = E2BIG;
  if (!is_nan64(as_u64(call_log(nan.f))) || errno != E2BIG) {
    fail();
  }
  errno = 0;
  if (as_u64(call_log(positive_zero.f)) != UINT64_C(0xfff0000000000000) || errno != ERANGE) {
    fail();
  }
  errno = 0;
  if (as_u64(call_log(negative_zero.f)) != UINT64_C(0xfff0000000000000) || errno != ERANGE) {
    fail();
  }
  errno = 0;
  if (!is_nan64(as_u64(call_log(-1.0))) || errno != EDOM) {
    fail();
  }
  errno = 0;
  if (!is_nan64(as_u64(call_log(negative_infinity.f))) || errno != EDOM) {
    fail();
  }

  union {
    uint32_t u;
    float f;
  } positive_zero_f = {.u = UINT32_C(0x00000000)};
  union {
    uint32_t u;
    float f;
  } negative_zero_f = {.u = UINT32_C(0x80000000)};
  union {
    uint32_t u;
    float f;
  } infinity_f = {.u = UINT32_C(0x7f800000)};
  union {
    uint32_t u;
    float f;
  } negative_infinity_f = {.u = UINT32_C(0xff800000)};
  union {
    uint32_t u;
    float f;
  } nan_f = {.u = UINT32_C(0x7fc12345)};

  errno = E2BIG;
  if (as_u32(call_logf(1.0f)) != UINT32_C(0x00000000) || errno != E2BIG) {
    fail();
  }
  errno = E2BIG;
  if (!(call_logf(2.0f) > 0.0f) || errno != E2BIG) {
    fail();
  }
  errno = E2BIG;
  if (as_u32(call_logf(infinity_f.f)) != infinity_f.u || errno != E2BIG) {
    fail();
  }
  errno = E2BIG;
  if (!is_nan32(as_u32(call_logf(nan_f.f))) || errno != E2BIG) {
    fail();
  }
  errno = 0;
  if (as_u32(call_logf(positive_zero_f.f)) != UINT32_C(0xff800000) || errno != ERANGE) {
    fail();
  }
  errno = 0;
  if (as_u32(call_logf(negative_zero_f.f)) != UINT32_C(0xff800000) || errno != ERANGE) {
    fail();
  }
  errno = 0;
  if (!is_nan32(as_u32(call_logf(-1.0f))) || errno != EDOM) {
    fail();
  }
  errno = 0;
  if (!is_nan32(as_u32(call_logf(negative_infinity_f.f))) || errno != EDOM) {
    fail();
  }

  static const char message[] = "LIBM_LOG_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
