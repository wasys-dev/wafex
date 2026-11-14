// SPDX-License-Identifier: MIT
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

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

int main(void) {
  double (* volatile call_logb)(double) = logb;
  float (* volatile call_logbf)(float) = logbf;
  int (* volatile call_ilogb)(double) = ilogb;
  int (* volatile call_ilogbf)(float) = ilogbf;
  const double min_subnormal = from_bits64(UINT64_C(1));
  const double max_subnormal = from_bits64(UINT64_C(0x000fffffffffffff));
  const float min_subnormal_f = from_bits32(UINT32_C(1));
  const float max_subnormal_f = from_bits32(UINT32_C(0x007fffff));

  if (call_logb(0.5) != -1.0 || call_logb(-8.0) != 3.0 ||
      call_logb(min_subnormal) != -1074.0 || call_logb(max_subnormal) != -1023.0 ||
      call_logbf(0.5f) != -1.0f || call_logbf(-8.0f) != 3.0f ||
      call_logbf(min_subnormal_f) != -149.0f || call_logbf(max_subnormal_f) != -127.0f) {
    return 1;
  }

  errno = E2BIG;
  if (!isinf(call_logb(0.0)) || !signbit(call_logb(0.0)) || errno != E2BIG) return 2;
  errno = E2BIG;
  if (!isinf(call_logbf(-0.0f)) || !signbit(call_logbf(-0.0f)) || errno != E2BIG) return 3;
  errno = E2BIG;
  if (call_logb(INFINITY) != INFINITY || errno != E2BIG) return 4;
  errno = E2BIG;
  if (!isnan(call_logbf(NAN)) || errno != E2BIG) return 5;

  if (call_ilogb(0.5) != -1 || call_ilogb(-8.0) != 3 ||
      call_ilogb(min_subnormal) != -1074 || call_ilogb(max_subnormal) != -1023 ||
      call_ilogbf(0.5f) != -1 || call_ilogbf(-8.0f) != 3 ||
      call_ilogbf(min_subnormal_f) != -149 || call_ilogbf(max_subnormal_f) != -127) {
    return 6;
  }

  errno = E2BIG;
  if (call_ilogb(0.0) != FP_ILOGB0 || errno != EDOM) return 7;
  errno = E2BIG;
  if (call_ilogbf(-0.0f) != FP_ILOGB0 || errno != EDOM) return 8;
  errno = E2BIG;
  if (call_ilogb(NAN) != FP_ILOGBNAN || errno != EDOM) return 9;
  errno = E2BIG;
  if (call_ilogbf(NAN) != FP_ILOGBNAN || errno != EDOM) return 10;
  errno = E2BIG;
  if (call_ilogb(-INFINITY) != INT_MAX || errno != EDOM) return 11;
  errno = E2BIG;
  if (call_ilogbf(INFINITY) != INT_MAX || errno != EDOM) return 12;
  errno = E2BIG;
  if (call_ilogb(1.0) != 0 || errno != E2BIG) return 13;
  errno = E2BIG;
  if (call_ilogbf(min_subnormal_f) != -149 || errno != E2BIG) return 14;

  puts("LIBM_LOGB_THUNK_OK");
  return 7;
}
