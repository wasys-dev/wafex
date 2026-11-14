// SPDX-License-Identifier: MIT
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static double (*volatile call_fmod)(double, double) = fmod;
static float (*volatile call_fmodf)(float, float) = fmodf;
static double (*volatile call_remainder)(double, double) = remainder;
static float (*volatile call_remainderf)(float, float) = remainderf;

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

static double from_u64(uint64_t bits) {
  double value;
  memcpy(&value, &bits, sizeof(value));
  return value;
}

static float from_u32(uint32_t bits) {
  float value;
  memcpy(&value, &bits, sizeof(value));
  return value;
}

static int fail(unsigned code) {
  return (int)(50 + code);
}

int main(void) {
  const double qnan64 = from_u64(UINT64_C(0x7ff8000000000042));
  const double infinity64 = from_u64(UINT64_C(0x7ff0000000000000));
  const double negative_zero64 = from_u64(UINT64_C(0x8000000000000000));
  const float qnan32 = from_u32(UINT32_C(0x7fc00042));
  const float infinity32 = from_u32(UINT32_C(0x7f800000));
  const float negative_zero32 = from_u32(UINT32_C(0x80000000));

  errno = E2BIG;
  if (as_u64(call_fmod(7.0, 2.0)) != UINT64_C(0x3ff0000000000000) || errno != E2BIG) return fail(1);
  errno = E2BIG;
  if (as_u64(call_fmod(-7.0, 2.0)) != UINT64_C(0xbff0000000000000) || errno != E2BIG) return fail(2);
  errno = E2BIG;
  if (as_u64(call_remainder(7.0, 2.0)) != UINT64_C(0xbff0000000000000) || errno != E2BIG) return fail(3);
  errno = E2BIG;
  if (as_u64(call_remainder(5.0, 2.0)) != UINT64_C(0x3ff0000000000000) || errno != E2BIG) return fail(4);
  errno = E2BIG;
  if (as_u64(call_fmod(negative_zero64, 2.0)) != UINT64_C(0x8000000000000000) || errno != E2BIG) return fail(5);
  errno = E2BIG;
  if (as_u64(call_remainder(negative_zero64, 2.0)) != UINT64_C(0x8000000000000000) || errno != E2BIG) return fail(6);
  errno = E2BIG;
  if (as_u64(call_fmod(-4.0, 2.0)) != UINT64_C(0x8000000000000000) || errno != E2BIG) return fail(26);
  errno = E2BIG;
  if (as_u64(call_remainder(-4.0, 2.0)) != UINT64_C(0x8000000000000000) || errno != E2BIG) return fail(27);

  errno = E2BIG;
  if (!isnan(call_fmod(5.0, 0.0)) || errno != EDOM) return fail(7);
  errno = E2BIG;
  if (!isnan(call_remainder(5.0, -0.0)) || errno != EDOM) return fail(8);
  errno = E2BIG;
  if (!isnan(call_fmod(infinity64, 2.0)) || errno != EDOM) return fail(9);
  errno = E2BIG;
  if (!isnan(call_remainder(infinity64, infinity64)) || errno != EDOM) return fail(10);

  errno = E2BIG;
  if (as_u64(call_fmod(-3.25, infinity64)) != UINT64_C(0xc00a000000000000) || errno != E2BIG) return fail(11);
  errno = E2BIG;
  if (as_u64(call_remainder(3.25, infinity64)) != UINT64_C(0x400a000000000000) || errno != E2BIG) return fail(12);
  errno = E2BIG;
  if (!isnan(call_fmod(qnan64, 0.0)) || errno != E2BIG) return fail(13);
  errno = E2BIG;
  if (!isnan(call_remainder(5.0, qnan64)) || errno != E2BIG) return fail(14);
  errno = E2BIG;
  if (!isnan(call_fmod(infinity64, qnan64)) || errno != E2BIG) return fail(15);

  errno = E2BIG;
  if (as_u32(call_fmodf(7.0f, 2.0f)) != UINT32_C(0x3f800000) || errno != E2BIG) return fail(16);
  errno = E2BIG;
  if (as_u32(call_remainderf(7.0f, 2.0f)) != UINT32_C(0xbf800000) || errno != E2BIG) return fail(17);
  errno = E2BIG;
  if (as_u32(call_remainderf(5.0f, 2.0f)) != UINT32_C(0x3f800000) || errno != E2BIG) return fail(18);
  errno = E2BIG;
  if (as_u32(call_fmodf(negative_zero32, 2.0f)) != UINT32_C(0x80000000) || errno != E2BIG) return fail(19);
  errno = E2BIG;
  if (as_u32(call_fmodf(-4.0f, 2.0f)) != UINT32_C(0x80000000) || errno != E2BIG) return fail(28);
  errno = E2BIG;
  if (as_u32(call_remainderf(-4.0f, 2.0f)) != UINT32_C(0x80000000) || errno != E2BIG) return fail(29);
  errno = E2BIG;
  if (!isnan(call_fmodf(5.0f, 0.0f)) || errno != EDOM) return fail(20);
  errno = E2BIG;
  if (!isnan(call_remainderf(infinity32, 2.0f)) || errno != EDOM) return fail(21);
  errno = E2BIG;
  if (as_u32(call_fmodf(-3.25f, infinity32)) != UINT32_C(0xc0500000) || errno != E2BIG) return fail(22);
  errno = E2BIG;
  if (!isnan(call_remainderf(qnan32, 0.0f)) || errno != E2BIG) return fail(23);
  errno = E2BIG;
  if (as_u32(call_remainderf(3.25f, infinity32)) != UINT32_C(0x40500000) || errno != E2BIG) return fail(24);
  errno = E2BIG;
  if (!isnan(call_fmodf(5.0f, qnan32)) || errno != E2BIG) return fail(25);

  puts("LIBM_REMAINDER_THUNK_OK");
  return 7;
}
