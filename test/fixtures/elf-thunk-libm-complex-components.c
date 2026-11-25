// SPDX-License-Identifier: MIT
#include <complex.h>
#include <errno.h>
#include <fenv.h>
#include <stdint.h>
#include <stdio.h>

static double (*volatile real64)(double complex) = creal;
static double (*volatile imag64)(double complex) = cimag;
static double complex (*volatile conjugate64)(double complex) = conj;
static float (*volatile real32)(float complex) = crealf;
static float (*volatile imag32)(float complex) = cimagf;
static float complex (*volatile conjugate32)(float complex) = conjf;

union binary64 { uint64_t bits; double value; };
union binary32 { uint32_t bits; float value; };

static uint16_t x87_status(void) {
  uint16_t status;
  __asm__ volatile("fnstsw %0" : "=m"(status));
  return status;
}

static uint32_t read_mxcsr(void) {
  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  return mxcsr;
}

static void write_mxcsr(uint32_t mxcsr) {
  __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr) : "memory");
}

static int environment_is(uint32_t mxcsr, uint16_t status) {
  return read_mxcsr() == mxcsr && x87_status() == status && errno == E2BIG;
}

static int check64(uint64_t real, uint64_t imaginary, uint32_t mxcsr, uint16_t status) {
  const union binary64 real_input = { .bits = real }, imaginary_input = { .bits = imaginary };
  double complex input;
  __real__ input = real_input.value;
  __imag__ input = imaginary_input.value;

  const union binary64 a = { .value = real64(input) };
  if (a.bits != real || !environment_is(mxcsr, status)) {
    return 0;
  }
  const union binary64 b = { .value = imag64(input) };
  if (b.bits != imaginary || !environment_is(mxcsr, status)) {
    return 0;
  }
  const double complex conjugate = conjugate64(input);
  const union binary64 c = { .value = __real__ conjugate }, d = { .value = __imag__ conjugate };
  return c.bits == real && d.bits == (imaginary ^ UINT64_C(0x8000000000000000)) &&
         environment_is(mxcsr, status);
}

static int check32(uint32_t real, uint32_t imaginary, uint32_t mxcsr, uint16_t status) {
  const union binary32 real_input = { .bits = real }, imaginary_input = { .bits = imaginary };
  float complex input;
  __real__ input = real_input.value;
  __imag__ input = imaginary_input.value;

  const union binary32 a = { .value = real32(input) };
  if (a.bits != real || !environment_is(mxcsr, status)) {
    return 0;
  }
  const union binary32 b = { .value = imag32(input) };
  if (b.bits != imaginary || !environment_is(mxcsr, status)) {
    return 0;
  }
  const float complex conjugate = conjugate32(input);
  const union binary32 c = { .value = __real__ conjugate }, d = { .value = __imag__ conjugate };
  return c.bits == real && d.bits == (imaginary ^ UINT32_C(0x80000000)) &&
         environment_is(mxcsr, status);
}

int main(void) {
  static const struct {
    uint64_t real64, imaginary64;
    uint32_t real32, imaginary32;
  } cases[] = {
    {0x4010000000000000ULL, 0xc008000000000000ULL, 0x40800000U, 0xc0400000U},
    {0, 0x8000000000000000ULL, 0, 0x80000000U},
    {0x8000000000000000ULL, 0, 0x80000000U, 0},
    {0x7ff0000000000000ULL, 0xfff0000000000000ULL, 0x7f800000U, 0xff800000U},
    {0xfff8123456789abcULL, 0x7ff0123456789abcULL, 0xffc12345U, 0x7f812345U},
    {0x7ff0123456789abcULL, 0xfff0123456789abcULL, 0x7f812345U, 0xff812345U},
    {0x8000000000000001ULL, 1, 0x80000001U, 1},
  };
  const uint32_t saved = read_mxcsr();
  const uint32_t mxcsr = (saved & ~0x7fu) | 0x1f80u | FE_DIVBYZERO | FE_INEXACT;
  const uint16_t status = x87_status();
  for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    errno = E2BIG;
    write_mxcsr(mxcsr);
    if (!check64(cases[i].real64, cases[i].imaginary64, mxcsr, status) ||
        !check32(cases[i].real32, cases[i].imaginary32, mxcsr, status)) {
      fprintf(stderr, "complex component or environment mismatch for case %u\n", i);
      return 1;
    }
  }
  write_mxcsr(saved);
  puts("LIBM_COMPLEX_COMPONENTS_THUNK_OK");
  return 7;
}
