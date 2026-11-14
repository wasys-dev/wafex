// SPDX-License-Identifier: MIT
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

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

static uint64_t ordered64(double value) {
  const uint64_t bits = bits64(value);
  return (bits >> 63) ? ~bits : (bits | (UINT64_C(1) << 63));
}

static uint32_t ordered32(float value) {
  const uint32_t bits = bits32(value);
  return (bits >> 31) ? ~bits : (bits | (UINT32_C(1) << 31));
}

static int near64(double value, uint64_t expected, uint64_t max_ulp) {
  const uint64_t actual = ordered64(value);
  const uint64_t target = (expected >> 63) ? ~expected : (expected | (UINT64_C(1) << 63));
  return actual > target ? actual - target <= max_ulp : target - actual <= max_ulp;
}

static int near32(float value, uint32_t expected, uint32_t max_ulp) {
  const uint32_t actual = ordered32(value);
  const uint32_t target = (expected >> 31) ? ~expected : (expected | (UINT32_C(1) << 31));
  return actual > target ? actual - target <= max_ulp : target - actual <= max_ulp;
}

int main(void) {
  double (* volatile call_erf)(double) = erf;
  double (* volatile call_erfc)(double) = erfc;
  float (* volatile call_erff)(float) = erff;
  float (* volatile call_erfcf)(float) = erfcf;

  // Ordinary reference values are from glibc 2.39. Pinned musl agrees exactly
  // except erfc(-1), which differs by one ULP on this x86-64 build.
  if (!near64(call_erf(0.5), UINT64_C(0x3fe0a7ef5c18edd2), 1) ||
      !near64(call_erfc(0.5), UINT64_C(0x3fdeb02147ce245c), 1) ||
      !near64(call_erf(-1.0), UINT64_C(0xbfeaf767a741088b), 1) ||
      !near64(call_erfc(-1.0), UINT64_C(0x3ffd7bb3d3a08446), 1)) {
    return 1;
  }
  if (!near32(call_erff(0.5f), UINT32_C(0x3f053f7b), 1) ||
      !near32(call_erfcf(0.5f), UINT32_C(0x3ef5810a), 1) ||
      !near32(call_erff(-1.0f), UINT32_C(0xbf57bb3d), 1) ||
      !near32(call_erfcf(-1.0f), UINT32_C(0x3febdd9e), 1)) {
    return 2;
  }

  const double negative_zero = call_erf(-0.0);
  const float negative_zero_f = call_erff(-0.0f);
  if (bits64(negative_zero) != UINT64_C(0x8000000000000000) ||
      bits32(negative_zero_f) != UINT32_C(0x80000000) ||
      call_erfc(-0.0) != 1.0 || call_erfcf(-0.0f) != 1.0f) {
    return 3;
  }

  if (call_erf(INFINITY) != 1.0 || call_erf(-INFINITY) != -1.0 ||
      call_erff(INFINITY) != 1.0f || call_erff(-INFINITY) != -1.0f ||
      call_erfc(INFINITY) != 0.0 || call_erfc(-INFINITY) != 2.0 ||
      call_erfcf(INFINITY) != 0.0f || call_erfcf(-INFINITY) != 2.0f ||
      !isnan(call_erf(NAN)) || !isnan(call_erfc(NAN)) ||
      !isnan(call_erff(NAN)) || !isnan(call_erfcf(NAN))) {
    return 4;
  }

  errno = E2BIG;
  (void)call_erf(0.5);
  if (errno != E2BIG) return 5;
  errno = E2BIG;
  (void)call_erff(0.5f);
  if (errno != E2BIG) return 6;
  errno = E2BIG;
  const double double_subnormal = call_erfc(27.2);
  if (!(double_subnormal > 0.0 && fpclassify(double_subnormal) == FP_SUBNORMAL) || errno != E2BIG) {
    return 7;
  }
  errno = E2BIG;
  const double double_underflow = call_erfc(27.4);
  if (double_underflow != 0.0 || errno != ERANGE) return 8;
  errno = E2BIG;
  const float float_subnormal = call_erfcf(10.05f);
  if (!(float_subnormal > 0.0f && fpclassify(float_subnormal) == FP_SUBNORMAL) || errno != E2BIG) {
    return 9;
  }
  errno = E2BIG;
  const float float_underflow = call_erfcf(10.1f);
  if (float_underflow != 0.0f || errno != ERANGE) return 10;
  errno = E2BIG;
  (void)call_erfc(INFINITY);
  if (errno != E2BIG) return 11;

  puts("LIBM_ERF_THUNK_OK");
  return 7;
}
