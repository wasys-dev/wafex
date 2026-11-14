// SPDX-License-Identifier: MIT
/* Build with:
 * cc -std=c11 -O2 -fno-builtin -Wall -Wextra -Werror -static-pie -Wl,--build-id=none \
 *   test/fixtures/elf-thunk-libm-fdim.c -lm -o /tmp/elf-thunk-libm-fdim
 */
// Exercise the fdim/fdimf libm thunk, including positive-zero and overflow errno.
#define _GNU_SOURCE
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static double (*volatile call_fdim)(double, double) = fdim;
static float (*volatile call_fdimf)(float, float) = fdimf;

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

static int is_nan64(uint64_t bits) {
  return (bits & UINT64_C(0x7ff0000000000000)) == UINT64_C(0x7ff0000000000000) &&
         (bits & UINT64_C(0x000fffffffffffff)) != 0;
}

static int is_nan32(uint32_t bits) {
  return (bits & UINT32_C(0x7f800000)) == UINT32_C(0x7f800000) &&
         (bits & UINT32_C(0x007fffff)) != 0;
}

static int fail(unsigned test) {
  fprintf(stderr, "LIBM_FDIM_FAIL:%u errno=%d\n", test, errno);
  return 1;
}

int main(void) {
  errno = E2BIG;
  if (as_u64(call_fdim(7.0, 2.0)) != UINT64_C(0x4014000000000000) || errno != E2BIG) return fail(1);
  errno = E2BIG;
  if (as_u32(call_fdimf(7.0f, 2.0f)) != UINT32_C(0x40a00000) || errno != E2BIG) return fail(2);

  // Equal values and either signed-zero ordering produce a positive zero.
  errno = E2BIG;
  if (as_u64(call_fdim(3.0, 3.0)) != 0 || errno != E2BIG) return fail(3);
  errno = E2BIG;
  if (as_u64(call_fdim(-0.0, +0.0)) != 0 || errno != E2BIG) return fail(4);
  errno = E2BIG;
  if (as_u32(call_fdimf(-0.0f, +0.0f)) != 0 || errno != E2BIG) return fail(5);

  union {
    uint64_t bits;
    double value;
  } qnan64 = {.bits = UINT64_C(0x7ff8000000000042)};
  union {
    uint32_t bits;
    float value;
  } qnan32 = {.bits = UINT32_C(0x7fc00042)};
  errno = E2BIG;
  if (!is_nan64(as_u64(call_fdim(qnan64.value, 1.0))) || errno != E2BIG) return fail(6);
  errno = E2BIG;
  if (!is_nan32(as_u32(call_fdimf(1.0f, qnan32.value))) || errno != E2BIG) return fail(7);

  errno = E2BIG;
  if (as_u64(call_fdim(DBL_MAX, -DBL_MAX)) != UINT64_C(0x7ff0000000000000) || errno != ERANGE) return fail(8);
  errno = E2BIG;
  if (as_u32(call_fdimf(FLT_MAX, -FLT_MAX)) != UINT32_C(0x7f800000) || errno != ERANGE) return fail(9);

  puts("LIBM_FDIM_OK");
  return 0;
}
