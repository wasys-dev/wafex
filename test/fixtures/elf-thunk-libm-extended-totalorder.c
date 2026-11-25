// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

_Static_assert(sizeof(long double) == 16 && LDBL_MANT_DIG == 64, "x87 long double ABI");

extern int old_totalorderl(long double, long double);
extern int old_totalordermagl(long double, long double);
__asm__(".symver old_totalorderl,totalorderl@GLIBC_2.25");
__asm__(".symver old_totalordermagl,totalordermagl@GLIBC_2.25");

static int (*volatile order)(const long double*, const long double*) = totalorderl;
static int (*volatile magnitude_order)(const long double*, const long double*) = totalordermagl;
static int (*volatile old_order)(long double, long double) = old_totalorderl;
static int (*volatile old_magnitude_order)(long double, long double) = old_totalordermagl;

union extended {
  long double value;
  struct {
    uint64_t significand;
    uint16_t sign_exponent;
    uint8_t padding[6];
  } raw;
};

static uint16_t x87_status(void) {
  uint16_t status;
  __asm__ volatile("fnstsw %0" : "=m"(status));
  return status;
}

static uint16_t x87_control(void) {
  uint16_t control;
  __asm__ volatile("fnstcw %0" : "=m"(control));
  return control;
}

static uint32_t read_mxcsr(void) {
  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  return mxcsr;
}

int main(void) {
  static const struct {
    uint16_t exponent;
    uint64_t significand;
  } ascending[] = {
    {0x0000, 0},
    {0x0000, 1},
    {0x0000, 0x7fffffffffffffff},
    {0x0000, 0x8000000000000000}, // Pseudo-denormal sorts before its normal equivalent.
    {0x0000, 0x8000000000000001},
    {0x0001, 0x8000000000000000},
    {0x0001, 0x8000000000000001},
    {0x3fff, 0x4000000000000001}, // Unnormal.
    {0x3fff, 0x8000000000000000},
    {0x3fff, 0x8000000000000001},
    {0x7ffe, 0xffffffffffffffff},
    {0x7fff, 0}, // Pseudo-infinity.
    {0x7fff, 0x4000000000000001}, // Pseudo-NaN sorts before ordinary infinity.
    {0x7fff, 0x8000000000000000},
    {0x7fff, 0x8000000000000001},
    {0x7fff, 0x8000000000000002},
    {0x7fff, 0xc000000000000000},
    {0x7fff, 0xc000000000000001},
  };
  const uint16_t saved_control = x87_control();
  const uint16_t control = saved_control & ~(uint16_t)FE_INVALID;
  const uint16_t status = x87_status();
  const uint32_t saved = read_mxcsr();
  const uint32_t mxcsr = 0x1f00 | FE_DIVBYZERO | FE_INEXACT;
  __asm__ volatile("fldcw %0\n\tldmxcsr %1" : : "m"(control), "m"(mxcsr) : "memory");
  for (unsigned i = 0; i < sizeof(ascending) / sizeof(ascending[0]); ++i) {
    for (unsigned j = 0; j < sizeof(ascending) / sizeof(ascending[0]); ++j) {
      for (unsigned signs = 0; signs < 4; ++signs) {
        const unsigned x_negative = signs & 1u, y_negative = signs >> 1;
        const union extended x = {.raw = {
          .significand = ascending[i].significand,
          .sign_exponent = ascending[i].exponent | (x_negative << 15),
          .padding = {0xff, 0x12, 0x34, 0x56, 0x78, 0x90},
        }};
        const union extended y = {.raw = {
          .significand = ascending[j].significand,
          .sign_exponent = ascending[j].exponent | (y_negative << 15),
          .padding = {0x01, 0x90, 0x78, 0x56, 0x34, 0x12},
        }};
        const int expected = x_negative != y_negative ? (int)x_negative : x_negative ? i >= j : i <= j;
        const int expected_magnitude = i <= j;
        errno = E2BIG;
        if (order(&x.value, &y.value) != expected || old_order(x.value, y.value) != expected ||
            magnitude_order(&x.value, &y.value) != expected_magnitude ||
            old_magnitude_order(x.value, y.value) != expected_magnitude ||
            errno != E2BIG || read_mxcsr() != mxcsr || x87_status() != status || x87_control() != control) {
          fprintf(stderr, "extended totalorder case %u,%u signs %u\n", i, j, signs);
          return 1;
        }
      }
    }
  }
  __asm__ volatile("fldcw %0\n\tldmxcsr %1" : : "m"(saved_control), "m"(saved) : "memory");
  puts("LIBM_EXTENDED_TOTALORDER_THUNK_OK");
  return 7;
}
