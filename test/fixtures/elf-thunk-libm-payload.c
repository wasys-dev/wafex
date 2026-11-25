// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

static double (*volatile get64)(const double*) = getpayload;
static float (*volatile get32)(const float*) = getpayloadf;
static int (*volatile set64[])(double*, double) = {setpayload, setpayloadsig};
static int (*volatile set32[])(float*, float) = {setpayloadf, setpayloadsigf};

union number64 { uint64_t bits; double value; };
union number32 { uint32_t bits; float value; };

static const uint64_t infinity64 = UINT64_C(0x7ff0000000000000);
static const uint64_t quiet64 = UINT64_C(0x8000000000000);
static const uint32_t infinity32 = UINT32_C(0x7f800000);
static const uint32_t quiet32 = UINT32_C(0x400000);

static uint32_t mxcsr(void) {
  uint32_t value;
  __asm__ volatile("stmxcsr %0" : "=m"(value));
  return value;
}

static void set_mxcsr(uint32_t value) {
  __asm__ volatile("ldmxcsr %0" : : "m"(value) : "memory");
}

static uint16_t x87_status(void) {
  uint16_t value;
  __asm__ volatile("fnstsw %0" : "=m"(value));
  return value;
}

static int check_get(uint32_t csr, uint16_t x87) {
  static const struct {
    union number64 input64;
    union number32 input32;
    double expected64;
    float expected32;
  } cases[] = {
    {{.value = 1}, {.value = 1}, -1, -1},
    {{.value = -0.0}, {.value = -0.0f}, -1, -1},
    {{.bits = 1}, {.bits = 1}, -1, -1},
    {{.bits = 0xfff0000000000000}, {.bits = 0xff800000}, -1, -1},
    {{.bits = 0x7ff0000000000000}, {.bits = 0x7f800000}, -1, -1},
    {{.bits = 0x7ff8000000000000}, {.bits = 0x7fc00000}, 0, 0},
    {{.bits = 0xfff800000000002a}, {.bits = 0xffc0002a}, 42, 42},
    {{.bits = 0xfff0000000000037}, {.bits = 0xff800037}, 55, 55},
    {{.bits = 0x7ff7ffffffffffff}, {.bits = 0x7fbfffff}, 2251799813685247.0, 4194303.0f},
    {{.bits = 0x7fffffffffffffff}, {.bits = 0x7fffffff}, 2251799813685247.0, 4194303.0f},
  };
  for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    errno = E2BIG;
    if (get64(&cases[i].input64.value) != cases[i].expected64 || mxcsr() != csr ||
        x87_status() != x87 || errno != E2BIG ||
        get32(&cases[i].input32.value) != cases[i].expected32 || mxcsr() != csr ||
        x87_status() != x87 || errno != E2BIG) {
      fprintf(stderr, "getpayload case %u\n", i);
      return 0;
    }
  }
  return 1;
}

static int check_set(uint32_t csr, uint16_t x87) {
  static const struct {
    union number64 input64;
    union number32 input32;
    uint64_t expected64;
    uint32_t expected32;
    int valid;
  } cases[] = {
    {{.value = 0}, {.value = 0}, 0, 0, 1},
    {{.value = 1}, {.value = 1}, 1, 1, 1},
    {{.value = 1234567}, {.value = 1234567}, 1234567, 1234567, 1},
    {{.value = 2251799813685247.0}, {.value = 4194303.0f}, 0x7ffffffffffff, 0x3fffff, 1},
    {{.value = -0.0}, {.value = -0.0f}, 0, 0, 0},
    {{.value = -1}, {.value = -1}, 0, 0, 0},
    {{.value = 0.5}, {.value = 0.5f}, 0, 0, 0},
    {{.value = 1.5}, {.value = 1.5f}, 0, 0, 0},
    {{.value = 2251799813685246.5}, {.value = 4194302.5f}, 0, 0, 0},
    {{.value = 2251799813685248.0}, {.value = 4194304.0f}, 0, 0, 0},
    {{.bits = 1}, {.bits = 1}, 0, 0, 0},
    {{.bits = 0x7ff0000000000000}, {.bits = 0x7f800000}, 0, 0, 0},
    {{.bits = 0x7ff800000000002a}, {.bits = 0x7fc0002a}, 0, 0, 0},
    {{.bits = 0x7ff000000000002a}, {.bits = 0x7f80002a}, 0, 0, 0},
  };
  for (unsigned sig = 0; sig < 2; ++sig) {
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
      const int valid = cases[i].valid && (!sig || cases[i].expected64 != 0);
      const uint64_t expected64 = valid ? infinity64 | (sig ? 0 : quiet64) | cases[i].expected64 : 0;
      const uint32_t expected32 = valid ? infinity32 | (sig ? 0 : quiet32) | cases[i].expected32 : 0;
      union number64 result64 = {.value = -1};
      union number32 result32 = {.value = -1};
      errno = E2BIG;
      if (set64[sig](&result64.value, cases[i].input64.value) != !valid || result64.bits != expected64 ||
          mxcsr() != csr || x87_status() != x87 || errno != E2BIG ||
          set32[sig](&result32.value, cases[i].input32.value) != !valid || result32.bits != expected32 ||
          mxcsr() != csr || x87_status() != x87 || errno != E2BIG) {
        fprintf(stderr, "setpayload case %u signaling %u\n", i, sig);
        return 0;
      }
    }
  }
  return 1;
}

int main(void) {
  const uint32_t saved = mxcsr();
  const uint16_t x87 = x87_status();
  // First preserve sticky flags with DAZ enabled, then run with invalid,
  // denormal and precision unmasked so even a spurious trap fails the test.
  const uint32_t masked = 0x3fc0 | FE_DIVBYZERO | FE_INEXACT;
  const uint32_t unmasked = 0x1f80 & ~((FE_INVALID | 2u | FE_INEXACT) << 7);
  set_mxcsr(masked);
  if (!check_get(masked, x87) || !check_set(masked, x87)) {
    return 1;
  }
  set_mxcsr(unmasked);
  if (!check_get(unmasked, x87) || !check_set(unmasked, x87)) {
    return 2;
  }
  set_mxcsr(saved);
  puts("LIBM_PAYLOAD_THUNK_OK");
  return 7;
}
