// SPDX-License-Identifier: MIT
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static double (*volatile call_log1p)(double) = log1p;
static float (*volatile call_log1pf)(float) = log1pf;
static double (*volatile call_expm1)(double) = expm1;
static float (*volatile call_expm1f)(float) = expm1f;
static double (*volatile call_cbrt)(double) = cbrt;
static float (*volatile call_cbrtf)(float) = cbrtf;
static double (*volatile call_hypot)(double, double) = hypot;
static float (*volatile call_hypotf)(float, float) = hypotf;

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

static int is_nan64(uint64_t bits) {
  return (bits & UINT64_C(0x7ff0000000000000)) == UINT64_C(0x7ff0000000000000) &&
         (bits & UINT64_C(0x000fffffffffffff)) != 0;
}

static int is_inf64(uint64_t bits) {
  return (bits & UINT64_C(0x7fffffffffffffff)) == UINT64_C(0x7ff0000000000000);
}

static int is_nan32(uint32_t bits) {
  return (bits & UINT32_C(0x7f800000)) == UINT32_C(0x7f800000) &&
         (bits & UINT32_C(0x007fffff)) != 0;
}

static int is_inf32(uint32_t bits) {
  return (bits & UINT32_C(0x7fffffff)) == UINT32_C(0x7f800000);
}

static int near64(double value, double expected, double tolerance) {
  return value > expected - tolerance && value < expected + tolerance;
}

static int near32(float value, float expected, float tolerance) {
  return value > expected - tolerance && value < expected + tolerance;
}

static int check_log1p(void) {
  union {
    uint64_t bits;
    double value;
  } negative_zero = {.bits = UINT64_C(0x8000000000000000)},
    min_subnormal = {.bits = UINT64_C(1)},
    qnan = {.bits = UINT64_C(0x7ff8123456789abc)};
  union {
    uint32_t bits;
    float value;
  } negative_zero_f = {.bits = UINT32_C(0x80000000)},
    min_subnormal_f = {.bits = UINT32_C(1)},
    qnan_f = {.bits = UINT32_C(0x7fc12345)};

  errno = E2BIG;
  if (bits64(call_log1p(0.0)) != 0 || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_log1p(negative_zero.value)) != negative_zero.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!near64(call_log1p(0.5), 0.4054651081081644, 1e-15) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan64(bits64(call_log1p(-2.0))) || errno != EDOM) {
    return 0;
  }
  errno = E2BIG;
  if (!is_inf64(bits64(call_log1p(-1.0))) || errno != ERANGE) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_log1p(min_subnormal.value)) != min_subnormal.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan64(bits64(call_log1p(qnan.value))) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_inf64(bits64(call_log1p(INFINITY))) || errno != E2BIG) {
    return 0;
  }

  errno = E2BIG;
  if (bits32(call_log1pf(negative_zero_f.value)) != negative_zero_f.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!near32(call_log1pf(0.5f), 0.4054651f, 2e-7f) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan32(bits32(call_log1pf(-2.0f))) || errno != EDOM) {
    return 0;
  }
  errno = E2BIG;
  if (!is_inf32(bits32(call_log1pf(-1.0f))) || errno != ERANGE) {
    return 0;
  }
  errno = E2BIG;
  if (bits32(call_log1pf(min_subnormal_f.value)) != min_subnormal_f.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan32(bits32(call_log1pf(qnan_f.value))) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_inf32(bits32(call_log1pf(INFINITY))) || errno != E2BIG) {
    return 0;
  }
  return 1;
}

static int check_expm1(void) {
  union {
    uint64_t bits;
    double value;
  } negative_zero = {.bits = UINT64_C(0x8000000000000000)},
    min_subnormal = {.bits = UINT64_C(1)},
    qnan = {.bits = UINT64_C(0x7ff8123456789abc)};
  union {
    uint32_t bits;
    float value;
  } negative_zero_f = {.bits = UINT32_C(0x80000000)},
    min_subnormal_f = {.bits = UINT32_C(1)},
    qnan_f = {.bits = UINT32_C(0x7fc12345)};

  errno = E2BIG;
  if (bits64(call_expm1(0.0)) != 0 || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_expm1(negative_zero.value)) != negative_zero.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!near64(call_expm1(0.5), 0.6487212707001282, 1e-15) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_inf64(bits64(call_expm1(1000.0))) || errno != ERANGE) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_expm1(min_subnormal.value)) != min_subnormal.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan64(bits64(call_expm1(qnan.value))) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_expm1(-INFINITY)) != bits64(-1.0) || errno != E2BIG) {
    return 0;
  }

  errno = E2BIG;
  if (bits32(call_expm1f(negative_zero_f.value)) != negative_zero_f.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!near32(call_expm1f(0.5f), 0.6487213f, 2e-7f) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_inf32(bits32(call_expm1f(100.0f))) || errno != ERANGE) {
    return 0;
  }
  errno = E2BIG;
  if (bits32(call_expm1f(min_subnormal_f.value)) != min_subnormal_f.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan32(bits32(call_expm1f(qnan_f.value))) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits32(call_expm1f(-INFINITY)) != bits32(-1.0f) || errno != E2BIG) {
    return 0;
  }
  return 1;
}

static int check_cbrt(void) {
  union {
    uint64_t bits;
    double value;
  } negative_zero = {.bits = UINT64_C(0x8000000000000000)},
    min_subnormal = {.bits = UINT64_C(1)};
  union {
    uint32_t bits;
    float value;
  } negative_zero_f = {.bits = UINT32_C(0x80000000)},
    min_subnormal_f = {.bits = UINT32_C(1)};

  errno = E2BIG;
  if (bits64(call_cbrt(-8.0)) != bits64(-2.0) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_cbrt(negative_zero.value)) != negative_zero.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan64(bits64(call_cbrt(NAN))) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!(call_cbrt(min_subnormal.value) > 0.0) || errno != E2BIG) {
    return 0;
  }

  errno = E2BIG;
  if (bits32(call_cbrtf(-8.0f)) != bits32(-2.0f) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits32(call_cbrtf(negative_zero_f.value)) != negative_zero_f.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan32(bits32(call_cbrtf(NAN))) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!(call_cbrtf(min_subnormal_f.value) > 0.0f) || errno != E2BIG) {
    return 0;
  }
  return 1;
}

static int check_hypot(void) {
  union {
    uint64_t bits;
    double value;
  } qnan = {.bits = UINT64_C(0x7ff8123456789abc)},
    max_finite = {.bits = UINT64_C(0x7fefffffffffffff)},
    min_subnormal = {.bits = UINT64_C(1)};
  union {
    uint32_t bits;
    float value;
  } qnan_f = {.bits = UINT32_C(0x7fc12345)},
    max_finite_f = {.bits = UINT32_C(0x7f7fffff)},
    min_subnormal_f = {.bits = UINT32_C(1)};

  errno = E2BIG;
  if (call_hypot(3.0, 4.0) != 5.0 || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_inf64(bits64(call_hypot(INFINITY, qnan.value))) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_inf64(bits64(call_hypot(qnan.value, INFINITY))) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan64(bits64(call_hypot(qnan.value, 1.0))) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_inf64(bits64(call_hypot(max_finite.value, max_finite.value))) || errno != ERANGE) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_hypot(min_subnormal.value, min_subnormal.value)) != min_subnormal.bits || errno != E2BIG) {
    return 0;
  }

  errno = E2BIG;
  if (call_hypotf(3.0f, 4.0f) != 5.0f || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_inf32(bits32(call_hypotf(INFINITY, qnan_f.value))) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_inf32(bits32(call_hypotf(qnan_f.value, INFINITY))) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan32(bits32(call_hypotf(qnan_f.value, 1.0f))) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_inf32(bits32(call_hypotf(max_finite_f.value, max_finite_f.value))) || errno != ERANGE) {
    return 0;
  }
  errno = E2BIG;
  if (bits32(call_hypotf(min_subnormal_f.value, min_subnormal_f.value)) != min_subnormal_f.bits || errno != E2BIG) {
    return 0;
  }
  return 1;
}

static void fail(void) {
  static const char message[] = "libm elementary thunk semantics failed\n";
  const ssize_t written = write(STDERR_FILENO, message, sizeof(message) - 1);
  if (written < 0) {
    _exit(2);
  }
  _exit(1);
}

int main(void) {
  if (!check_log1p() || !check_expm1() || !check_cbrt() || !check_hypot()) {
    fail();
  }

  static const char message[] = "LIBM_ELEMENTARY_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
