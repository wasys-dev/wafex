// SPDX-License-Identifier: MIT
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <unistd.h>

static double (*volatile call_exp)(double) = exp;
static float (*volatile call_expf)(float) = expf;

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

static int is_subnormal64(uint64_t bits) {
  return (bits & UINT64_C(0x7ff0000000000000)) == 0 && (bits & UINT64_C(0x000fffffffffffff)) != 0;
}

static int is_subnormal32(uint32_t bits) {
  return (bits & UINT32_C(0x7f800000)) == 0 && (bits & UINT32_C(0x007fffff)) != 0;
}

static void fail(void) {
  static const char message[] = "libm exp thunk value or errno semantics failed\n";
  const ssize_t written = write(STDERR_FILENO, message, sizeof(message) - 1);
  if (written < 0) {
    _exit(2);
  }
  _exit(1);
}

static int check_exp64(void) {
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
  if (as_u64(call_exp(0.0)) != UINT64_C(0x3ff0000000000000) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  const double exp_one = call_exp(1.0);
  if (!(exp_one > 2.7 && exp_one < 2.8) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!(call_exp(-700.0) > 0.0) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_subnormal64(as_u64(call_exp(-740.0))) || errno != E2BIG) {
    return 0;
  }
  errno = 0;
  if (as_u64(call_exp(710.0)) != positive_infinity.u || errno != ERANGE) {
    return 0;
  }
  errno = 0;
  if (as_u64(call_exp(-750.0)) != UINT64_C(0x0000000000000000) || errno != ERANGE) {
    return 0;
  }
  errno = E2BIG;
  if (as_u64(call_exp(positive_infinity.f)) != positive_infinity.u || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (as_u64(call_exp(negative_infinity.f)) != UINT64_C(0x0000000000000000) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan64(as_u64(call_exp(nan.f))) || errno != E2BIG) {
    return 0;
  }
  return 1;
}

static int check_exp32(void) {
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
  if (as_u32(call_expf(0.0f)) != UINT32_C(0x3f800000) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  const float exp_one = call_expf(1.0f);
  if (!(exp_one > 2.7f && exp_one < 2.8f) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!(call_expf(-80.0f) > 0.0f) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_subnormal32(as_u32(call_expf(-100.0f))) || errno != E2BIG) {
    return 0;
  }
  errno = 0;
  if (as_u32(call_expf(89.0f)) != positive_infinity.u || errno != ERANGE) {
    return 0;
  }
  errno = 0;
  if (as_u32(call_expf(-110.0f)) != UINT32_C(0x00000000) || errno != ERANGE) {
    return 0;
  }
  errno = E2BIG;
  if (as_u32(call_expf(positive_infinity.f)) != positive_infinity.u || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (as_u32(call_expf(negative_infinity.f)) != UINT32_C(0x00000000) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan32(as_u32(call_expf(nan.f))) || errno != E2BIG) {
    return 0;
  }
  return 1;
}

// The errno oracle follows glibc with the process's default rounding mode.
int main(void) {
  if (!check_exp64() || !check_exp32()) {
    fail();
  }

  static const char message[] = "LIBM_EXP_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
