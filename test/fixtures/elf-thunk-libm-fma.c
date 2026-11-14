// SPDX-License-Identifier: MIT
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static double (*volatile call_fma)(double, double, double) = fma;
static float (*volatile call_fmaf)(float, float, float) = fmaf;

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

static int fail(unsigned code) {
  return (int)(40 + code);
}

int main(void) {
  const double qnan64 = from_bits64(UINT64_C(0x7ff8123456789abc));
  const float qnan32 = from_bits32(UINT32_C(0x7fc12345));

  // This exact result distinguishes a fused operation from a rounded
  // multiply followed by an add.
  errno = E2BIG;
  if (bits64(call_fma(1.0 + 0x1p-27, 1.0 - 0x1p-27, -1.0)) !=
          UINT64_C(0xbc90000000000000) || errno != E2BIG) return fail(1);
  errno = E2BIG;
  if (bits32(call_fmaf(1.0f + 0x1p-12f, 1.0f - 0x1p-12f, -1.0f)) !=
          UINT32_C(0xb3800000) || errno != E2BIG) return fail(2);

  errno = E2BIG;
  if (bits64(call_fma(1.5, 2.0, -2.0)) != UINT64_C(0x3ff0000000000000) || errno != E2BIG)
    return fail(3);
  errno = E2BIG;
  if (bits32(call_fmaf(1.5f, 2.0f, -2.0f)) != UINT32_C(0x3f800000) || errno != E2BIG)
    return fail(4);

  errno = E2BIG;
  if (bits64(call_fma(-0.0, 2.0, -0.0)) != UINT64_C(0x8000000000000000) || errno != E2BIG)
    return fail(5);
  errno = E2BIG;
  if (bits32(call_fmaf(-0.0f, 2.0f, -0.0f)) != UINT32_C(0x80000000) || errno != E2BIG)
    return fail(6);

  errno = E2BIG;
  if (!isnan(call_fma(qnan64, 2.0, 1.0)) || errno != E2BIG) return fail(7);
  errno = E2BIG;
  if (!isnan(call_fmaf(qnan32, 2.0f, 1.0f)) || errno != E2BIG) return fail(8);
  errno = E2BIG;
  if (!isnan(call_fma(0.0, INFINITY, 1.0)) || errno != E2BIG) return fail(9);
  errno = E2BIG;
  if (!isnan(call_fmaf(0.0f, INFINITY, 1.0f)) || errno != E2BIG) return fail(10);

  errno = E2BIG;
  if (bits64(call_fma(INFINITY, 2.0, INFINITY)) != UINT64_C(0x7ff0000000000000) || errno != E2BIG)
    return fail(11);
  errno = E2BIG;
  if (bits32(call_fmaf(-INFINITY, 2.0f, -INFINITY)) != UINT32_C(0xff800000) || errno != E2BIG)
    return fail(12);

  // The product would overflow if rounded before the add; the fused result is
  // finite and exactly representable.
  errno = E2BIG;
  if (bits64(call_fma(DBL_MAX, 2.0, -DBL_MAX)) != bits64(DBL_MAX) || errno != E2BIG)
    return fail(13);
  errno = E2BIG;
  if (bits32(call_fmaf(FLT_MAX, 2.0f, -FLT_MAX)) != bits32(FLT_MAX) || errno != E2BIG)
    return fail(14);

  static const char message[] = "LIBM_FMA_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    return 2;
  }
  return 7;
}
