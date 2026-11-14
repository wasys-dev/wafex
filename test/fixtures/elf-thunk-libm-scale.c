// SPDX-License-Identifier: MIT
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <unistd.h>

typedef double (*ScaleDouble)(double, int);
typedef float (*ScaleFloat)(float, int);

static ScaleDouble volatile call_ldexp = ldexp;
static ScaleDouble volatile call_scalbn = scalbn;
static ScaleFloat volatile call_ldexpf = ldexpf;
static ScaleFloat volatile call_scalbnf = scalbnf;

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
  static const char message[] = "libm scale thunk value or errno semantics failed\n";
  const ssize_t written = write(STDERR_FILENO, message, sizeof(message) - 1);
  if (written < 0) {
    _exit(2);
  }
  _exit(1);
}

static int check_scale_double(ScaleDouble function) {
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
  const double minimum_subnormal = 0x1p-1074;

  errno = E2BIG;
  if (as_u64(function(1.5, 1)) != UINT64_C(0x4008000000000000) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (as_u64(function(0x1p-1022, -1)) != UINT64_C(0x0008000000000000) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (as_u64(function(0x3p-1074, -1)) != UINT64_C(0x0000000000000002) || errno != E2BIG) {
    return 0;
  }
  errno = 0;
  if (as_u64(function(1.0, 1024)) != infinity.u || errno != ERANGE) {
    return 0;
  }
  errno = 0;
  if (as_u64(function(-1.0, 1024)) != negative_infinity.u || errno != ERANGE) {
    return 0;
  }
  errno = 0;
  if (as_u64(function(minimum_subnormal, -1)) != positive_zero.u || errno != ERANGE) {
    return 0;
  }
  errno = 0;
  if (as_u64(function(-minimum_subnormal, -1)) != negative_zero.u || errno != ERANGE) {
    return 0;
  }
  errno = E2BIG;
  if (as_u64(function(positive_zero.f, INT32_MAX)) != positive_zero.u || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (as_u64(function(negative_zero.f, INT32_MIN)) != negative_zero.u || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (as_u64(function(infinity.f, INT32_MIN)) != infinity.u || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan64(as_u64(function(nan.f, INT32_MAX))) || errno != E2BIG) {
    return 0;
  }
  return 1;
}

static int check_scale_float(ScaleFloat function) {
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
  } infinity = {.u = UINT32_C(0x7f800000)};
  union {
    uint32_t u;
    float f;
  } negative_infinity = {.u = UINT32_C(0xff800000)};
  union {
    uint32_t u;
    float f;
  } nan = {.u = UINT32_C(0x7fc12345)};
  const float minimum_subnormal = 0x1p-149f;

  errno = E2BIG;
  if (as_u32(function(1.5f, 1)) != UINT32_C(0x40400000) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (as_u32(function(0x1p-126f, -1)) != UINT32_C(0x00400000) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (as_u32(function(0x3p-149f, -1)) != UINT32_C(0x00000002) || errno != E2BIG) {
    return 0;
  }
  errno = 0;
  if (as_u32(function(1.0f, 128)) != infinity.u || errno != ERANGE) {
    return 0;
  }
  errno = 0;
  if (as_u32(function(-1.0f, 128)) != negative_infinity.u || errno != ERANGE) {
    return 0;
  }
  errno = 0;
  if (as_u32(function(minimum_subnormal, -1)) != positive_zero.u || errno != ERANGE) {
    return 0;
  }
  errno = 0;
  if (as_u32(function(-minimum_subnormal, -1)) != negative_zero.u || errno != ERANGE) {
    return 0;
  }
  errno = E2BIG;
  if (as_u32(function(positive_zero.f, INT32_MAX)) != positive_zero.u || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (as_u32(function(negative_zero.f, INT32_MIN)) != negative_zero.u || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (as_u32(function(infinity.f, INT32_MIN)) != infinity.u || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (!is_nan32(as_u32(function(nan.f, INT32_MAX))) || errno != E2BIG) {
    return 0;
  }
  return 1;
}

// The errno oracle follows glibc with the process's default rounding mode.
int main(void) {
  if (!check_scale_double(call_ldexp) || !check_scale_double(call_scalbn) ||
      !check_scale_float(call_ldexpf) || !check_scale_float(call_scalbnf)) {
    fail();
  }

  static const char message[] = "LIBM_SCALE_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
