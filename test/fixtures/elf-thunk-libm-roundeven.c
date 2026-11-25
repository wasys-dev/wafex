// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

static double (*volatile round64)(double) = roundeven;
static float (*volatile round32)(float) = roundevenf;

union number64 { double value; uint64_t bits; };
union number32 { float value; uint32_t bits; };
struct round_case {
  union number64 input64, expected64;
  union number32 input32, expected32;
  uint32_t flags;
};

static uint32_t read_mxcsr(void) {
  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  return mxcsr;
}

static void write_mxcsr(uint32_t mxcsr) {
  __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr) : "memory");
}

static uint16_t x87_status(void) {
  uint16_t status;
  __asm__ volatile("fnstsw %0" : "=m"(status));
  return status;
}

static int check(const struct round_case* test, uint32_t mxcsr, uint16_t x87) {
  write_mxcsr(mxcsr);
  errno = E2BIG;
  const union number64 out64 = {.value = round64(test->input64.value)};
  if (out64.bits != test->expected64.bits || read_mxcsr() != (mxcsr | test->flags) ||
      x87_status() != x87 || errno != E2BIG) {
    return 0;
  }
  write_mxcsr(mxcsr);
  errno = E2BIG;
  const union number32 out32 = {.value = round32(test->input32.value)};
  return out32.bits == test->expected32.bits && read_mxcsr() == (mxcsr | test->flags) &&
         x87_status() == x87 && errno == E2BIG;
}

int main(void) {
  static const struct round_case cases[] = {
    {{.value = 0.5}, {.value = 0}, {.value = 0.5f}, {.value = 0}, 0},
    {{.value = -0.5}, {.value = -0.0}, {.value = -0.5f}, {.value = -0.0f}, 0},
    {{.value = 1.5}, {.value = 2}, {.value = 1.5f}, {.value = 2}, 0},
    {{.value = -1.5}, {.value = -2}, {.value = -1.5f}, {.value = -2}, 0},
    {{.value = 2.5}, {.value = 2}, {.value = 2.5f}, {.value = 2}, 0},
    {{.value = -2.5}, {.value = -2}, {.value = -2.5f}, {.value = -2}, 0},
    {{.value = 2.75}, {.value = 3}, {.value = 2.75f}, {.value = 3}, 0},
    {{.value = -2.25}, {.value = -2}, {.value = -2.25f}, {.value = -2}, 0},
    {{.value = -0.0}, {.value = -0.0}, {.value = -0.0f}, {.value = -0.0f}, 0},
    {{.bits = 0x8000000000000001}, {.value = -0.0}, {.bits = 0x80000001}, {.value = -0.0f}, 0},
    {{.value = 0x1.0000000000001p52}, {.value = 0x1.0000000000001p52},
     {.value = 0x1.000002p23f}, {.value = 0x1.000002p23f}, 0},
    {{.value = INFINITY}, {.value = INFINITY}, {.value = INFINITY}, {.value = INFINITY}, 0},
    {{.value = -INFINITY}, {.value = -INFINITY}, {.value = -INFINITY}, {.value = -INFINITY}, 0},
    {{.bits = 0xfff8000000004321}, {.bits = 0xfff8000000004321}, {.bits = 0xffc00123}, {.bits = 0xffc00123}, 0},
    {{.bits = 0xfff0000000004321}, {.bits = 0xfff8000000004321}, {.bits = 0xff800123}, {.bits = 0xffc00123}, FE_INVALID},
  };
  const uint32_t saved = read_mxcsr();
  const uint16_t x87 = x87_status();
  // Run every case with the precision exception unmasked. Existing sticky
  // flags must survive, and neither the SSE nor the x87 rounding mode changes.
  for (unsigned mode = 0; mode < 4; ++mode) {
    const uint32_t mxcsr = 0x0f80 | (mode << 13) | FE_DIVBYZERO | FE_UNDERFLOW;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
      if (!check(&cases[i], mxcsr, x87)) {
        fprintf(stderr, "roundeven case %u MXCSR rounding mode %u\n", i, mode);
        return 1;
      }
    }
  }
  write_mxcsr(saved);
  puts("LIBM_ROUNDEVEN_THUNK_OK");
  return 7;
}
