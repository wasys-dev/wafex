// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fenv.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int (*volatile test_exceptions)(int) = fetestexcept;
static int (*volatile clear_exceptions)(int) = feclearexcept;
enum { HW_EXCEPTIONS = 0x3f, DENORMAL = 0x02, X87_POSITION_AND_CONDITIONS = 0x7f00 };

struct x87_environment {
  uint32_t control;
  uint16_t status;
  uint16_t reserved;
  uint32_t remaining[5];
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

static void seed_x87(unsigned flags, unsigned conditions) {
  struct x87_environment environment;
  __asm__ volatile("fnstenv %0" : "=m"(environment) : : "memory");
  environment.status = (environment.status & ~HW_EXCEPTIONS) | flags | conditions;
  __asm__ volatile("fldenv %0" : : "m"(environment) : "memory");
}

static uint32_t read_mxcsr(void) {
  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  return mxcsr;
}

static void write_mxcsr(uint32_t mxcsr) {
  __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr) : "memory");
}

static int check_public_flags(void) {
  const int saved_rounding = fegetround();
  if (fesetround(FE_UPWARD) != 0) {
    return 0;
  }
  const uint32_t controls = read_mxcsr() & ~HW_EXCEPTIONS;
  const uint16_t control = x87_control();
  const uint32_t sse_flags = FE_DIVBYZERO | FE_OVERFLOW | DENORMAL;
  seed_x87(FE_INVALID, 0);
  write_mxcsr(controls | sse_flags);
  errno = E2BIG;
  if (test_exceptions(FE_ALL_EXCEPT) != (FE_INVALID | FE_DIVBYZERO | FE_OVERFLOW) ||
      test_exceptions(FE_INVALID | FE_DIVBYZERO) != (FE_INVALID | FE_DIVBYZERO) ||
      test_exceptions(DENORMAL | 0x40000000) != 0 || test_exceptions(0) != 0) {
    return 0;
  }
  if (clear_exceptions(DENORMAL | 0x40000000) != 0 || clear_exceptions(0) != 0 ||
      test_exceptions(FE_ALL_EXCEPT) != (FE_INVALID | FE_DIVBYZERO | FE_OVERFLOW) ||
      read_mxcsr() != (controls | sse_flags)) {
    return 0;
  }
  if (clear_exceptions(FE_DIVBYZERO) != 0 || (x87_status() & HW_EXCEPTIONS) != FE_INVALID ||
      read_mxcsr() != (controls | FE_OVERFLOW | DENORMAL) ||
      test_exceptions(FE_ALL_EXCEPT) != (FE_INVALID | FE_OVERFLOW)) {
    return 0;
  }
  if (clear_exceptions(FE_INVALID) != 0 || (x87_status() & HW_EXCEPTIONS) != 0 ||
      read_mxcsr() != (controls | FE_OVERFLOW | DENORMAL) || test_exceptions(FE_ALL_EXCEPT) != FE_OVERFLOW) {
    return 0;
  }
  if (clear_exceptions(FE_ALL_EXCEPT) != 0 || test_exceptions(-1) != 0 ||
      read_mxcsr() != (controls | DENORMAL) || x87_control() != control || fegetround() != FE_UPWARD ||
      errno != E2BIG) {
    return 0;
  }
  write_mxcsr(controls);
  return fesetround(saved_rounding) == 0;
}

static int check_x87_preservation(void) {
  const double bottom = 1.25;
  const double top = -2.5;
  __asm__ volatile("fldl %0\n\tfldl %1" : : "m"(bottom), "m"(top) : "st", "st(1)");
  seed_x87(FE_INVALID, 0x4500);
  const uint16_t before = x87_status();
  const uint16_t control = x87_control();
  const uint32_t mxcsr = read_mxcsr();
  const int result = clear_exceptions(FE_INVALID);
  const uint16_t after = x87_status();
  double after_top, after_bottom;
  __asm__ volatile("fstpl %0\n\tfstpl %1" : "=m"(after_top), "=m"(after_bottom) : : "st", "st(1)");
  return (before & X87_POSITION_AND_CONDITIONS) != 0 && (before & HW_EXCEPTIONS) == FE_INVALID &&
         result == 0 && after == (before & ~FE_INVALID) && x87_control() == control &&
         read_mxcsr() == mxcsr && after_top == top && after_bottom == bottom;
}

static int check_native_extra_x87_flags(void) {
  // These x87 flags are present on native x86 and independent of MXCSR.
  // The current Wasm translator has storage for only x87 FE_INVALID.
  seed_x87(FE_DIVBYZERO | FE_UNDERFLOW, 0);
  if (test_exceptions(FE_ALL_EXCEPT) != (FE_DIVBYZERO | FE_UNDERFLOW) ||
      clear_exceptions(FE_DIVBYZERO) != 0 || test_exceptions(FE_ALL_EXCEPT) != FE_UNDERFLOW ||
      clear_exceptions(FE_ALL_EXCEPT) != 0 || test_exceptions(FE_ALL_EXCEPT) != 0) {
    return 0;
  }
  return 1;
}

int main(int argc, char** argv) {
  if (argc == 2 && strcmp(argv[1], "--x87-extra-native") == 0) {
    if (!check_native_extra_x87_flags()) {
      return 3;
    }
    puts("LIBM_FENV_X87_EXTRA_NATIVE_OK");
    return 7;
  }
  if (!check_public_flags()) {
    fputs("libm public fenv flag semantics failed\n", stderr);
    return 1;
  }
  if (argc == 1 && !check_x87_preservation()) {
    fputs("libm clear changed x87 stack, conditions or control\n", stderr);
    return 2;
  }
  puts("LIBM_FENV_FLAGS_THUNK_OK");
  return 7;
}
