// SPDX-License-Identifier: MIT
#include <complex.h>
#include <errno.h>
#include <fenv.h>
#include <stdint.h>
#include <stdio.h>

static double complex (*volatile project)(double complex) = cproj;
static float complex (*volatile projectf)(float complex) = cprojf;

union binary64 { uint64_t bits; double value; };
union binary32 { uint32_t bits; float value; };
enum value { POS_INF, NEG_INF, POS_ZERO, NEG_ZERO, POS_NORMAL, NEG_NORMAL, NEG_QNAN, NEG_SNAN, SUBNORMAL };
enum { DENORMAL = 2, DAZ = 0x40 };

static const uint64_t binary64[] = {
  UINT64_C(0x7ff0000000000000), UINT64_C(0xfff0000000000000), 0, UINT64_C(0x8000000000000000),
  UINT64_C(0x4010000000000000), UINT64_C(0xc008000000000000), UINT64_C(0xfff8123456789abc),
  UINT64_C(0xfff0123456789abc), UINT64_C(0x0000000000000001),
};
static const uint32_t binary32[] = {
  0x7f800000U, 0xff800000U, 0, 0x80000000U,
  0x40800000U, 0xc0400000U, 0xffc12345U, 0xff812345U, 0x00000001U,
};

static uint32_t read_mxcsr(void) {
  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  return mxcsr;
}

static void write_mxcsr(uint32_t mxcsr) {
  __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr) : "memory");
}

static int check(enum value real, enum value imaginary, int projected, uint32_t mxcsr, uint32_t flags) {
  const union binary64 real64 = { .bits = binary64[real] }, imaginary64 = { .bits = binary64[imaginary] };
  const union binary32 real32 = { .bits = binary32[real] }, imaginary32 = { .bits = binary32[imaginary] };
  double complex input64;
  __real__ input64 = real64.value;
  __imag__ input64 = imaginary64.value;
  float complex input32;
  __real__ input32 = real32.value;
  __imag__ input32 = imaginary32.value;

  errno = E2BIG;
  write_mxcsr(mxcsr);
  const double complex result64 = project(input64);
  const union binary64 actual_real64 = { .value = __real__ result64 }, actual_imaginary64 = { .value = __imag__ result64 };
  if (read_mxcsr() != (mxcsr | flags) || errno != E2BIG ||
      actual_real64.bits != (projected ? binary64[POS_INF] : real64.bits) ||
      actual_imaginary64.bits != (projected ? imaginary64.bits & binary64[NEG_ZERO] : imaginary64.bits)) {
    return 0;
  }

  write_mxcsr(mxcsr);
  const float complex result32 = projectf(input32);
  const union binary32 actual_real32 = { .value = __real__ result32 }, actual_imaginary32 = { .value = __imag__ result32 };
  return read_mxcsr() == (mxcsr | flags) && errno == E2BIG &&
         actual_real32.bits == (projected ? binary32[POS_INF] : real32.bits) &&
         actual_imaginary32.bits == (projected ? imaginary32.bits & binary32[NEG_ZERO] : imaginary32.bits);
}

int main(void) {
  static const struct {
    enum value real, imaginary;
    int projected;
    uint32_t flags;
  } cases[] = {
    {POS_NORMAL, NEG_NORMAL, 0, 0}, {NEG_ZERO, POS_ZERO, 0, 0},
    {POS_ZERO, NEG_ZERO, 0, 0}, {NEG_QNAN, POS_NORMAL, 0, 0},
    {NEG_NORMAL, NEG_QNAN, 0, 0}, {NEG_SNAN, NEG_QNAN, 0, FE_INVALID},
    {NEG_QNAN, NEG_SNAN, 0, FE_INVALID}, {POS_INF, NEG_SNAN, 1, 0},
    {NEG_SNAN, POS_INF, 1, FE_INVALID}, {NEG_INF, NEG_QNAN, 1, 0},
    {NEG_QNAN, NEG_INF, 1, 0}, {POS_INF, NEG_INF, 1, 0},
    {POS_NORMAL, POS_INF, 1, 0}, {SUBNORMAL, NEG_NORMAL, 0, DENORMAL},
    {NEG_NORMAL, SUBNORMAL, 0, DENORMAL}, {POS_INF, SUBNORMAL, 1, 0},
    {SUBNORMAL, POS_INF, 1, DENORMAL},
  };
  const uint32_t saved = read_mxcsr();
  const uint32_t mxcsr = (saved & ~0x7fu) | 0x1f80u | FE_OVERFLOW;
  for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    if (!check(cases[i].real, cases[i].imaginary, cases[i].projected, mxcsr, cases[i].flags) ||
        !check(cases[i].real, cases[i].imaginary, cases[i].projected, mxcsr | DAZ, cases[i].flags & ~DENORMAL)) {
      fprintf(stderr, "cproj component bits or MXCSR mismatch for case %u\n", i);
      return 1;
    }
  }
  write_mxcsr(saved);
  puts("LIBM_CPROJ_THUNK_OK");
  return 7;
}
