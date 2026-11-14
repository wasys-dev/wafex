// SPDX-License-Identifier: MIT
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(long) == 8, "this fixture exercises the x86-64 long ABI");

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

int main(void) {
  double (* volatile call_scalbln)(double, long) = scalbln;
  float (* volatile call_scalblnf)(float, long) = scalblnf;

  if (call_scalbln(-1.5, 2L) != -6.0 || call_scalbln(1.0, -1L) != 0.5 ||
      call_scalblnf(-1.5f, 2L) != -6.0f || call_scalblnf(1.0f, -1L) != 0.5f) {
    return 1;
  }

  // These exponents differ from int values in the high bits. A truncated
  // (double,int) wrapper reverses overflow and underflow for these cases.
  errno = E2BIG;
  if (!isinf(call_scalbln(1.0, (long)INT_MAX + 1L)) || errno != ERANGE) return 2;
  errno = E2BIG;
  if (call_scalbln(1.0, (long)INT_MIN - 1L) != 0.0 || errno != ERANGE) return 3;
  errno = E2BIG;
  if (!isinf(call_scalblnf(1.0f, (long)INT_MAX + 1L)) || errno != ERANGE) return 4;
  errno = E2BIG;
  if (call_scalblnf(1.0f, (long)INT_MIN - 1L) != 0.0f || errno != ERANGE) return 5;

  errno = E2BIG;
  if (!isinf(call_scalbln(1.0, LONG_MAX)) || errno != ERANGE) return 6;
  errno = E2BIG;
  if (call_scalbln(1.0, LONG_MIN) != 0.0 || errno != ERANGE) return 7;
  errno = E2BIG;
  if (!isinf(call_scalblnf(1.0f, LONG_MAX)) || errno != ERANGE) return 8;
  errno = E2BIG;
  if (call_scalblnf(1.0f, LONG_MIN) != 0.0f || errno != ERANGE) return 9;

  errno = E2BIG;
  if (bits64(call_scalbln(1.0, -1074L)) != UINT64_C(1) || errno != E2BIG) return 10;
  errno = E2BIG;
  if (bits64(call_scalbln(1.5, -1074L)) != UINT64_C(2) || errno != E2BIG) return 11;
  errno = E2BIG;
  if (call_scalbln(1.0, -1075L) != 0.0 || errno != ERANGE) return 12;
  errno = E2BIG;
  if (bits32(call_scalblnf(1.0f, -149L)) != UINT32_C(1) || errno != E2BIG) return 13;
  errno = E2BIG;
  if (bits32(call_scalblnf(1.5f, -149L)) != UINT32_C(2) || errno != E2BIG) return 14;
  errno = E2BIG;
  if (call_scalblnf(1.0f, -150L) != 0.0f || errno != ERANGE) return 15;

  errno = E2BIG;
  if (call_scalbln(0.0, LONG_MAX) != 0.0 || errno != E2BIG) return 16;
  errno = E2BIG;
  if (call_scalblnf(INFINITY, LONG_MIN) != INFINITY || errno != E2BIG) return 17;
  errno = E2BIG;
  if (!isnan(call_scalbln(NAN, LONG_MAX)) || errno != E2BIG) return 18;

  puts("LIBM_SCALBLN_THUNK_OK");
  return 7;
}
