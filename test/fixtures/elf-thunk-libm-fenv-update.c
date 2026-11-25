// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

enum { DENORMAL = 2, UNKNOWN = 0x40000000 };
static int (*volatile test_saved)(const fexcept_t*, int) = fetestexceptflag;
static int (*volatile set_flags)(int) = fesetexcept;

static uint16_t control(void) {
  uint16_t value;
  __asm__ volatile("fnstcw %0" : "=m"(value));
  return value;
}
static uint16_t status(void) {
  uint16_t value;
  __asm__ volatile("fnstsw %0" : "=m"(value));
  return value;
}
static uint32_t mxcsr(void) {
  uint32_t value;
  __asm__ volatile("stmxcsr %0" : "=m"(value));
  return value;
}

static void unexpected_trap(int signal_number) {
  (void)signal_number;
  _exit(2);
}

static int check_flags(int enabled) {
  if (fedisableexcept(FE_ALL_EXCEPT) < 0 || feclearexcept(FE_ALL_EXCEPT) != 0 ||
      fesetround(FE_DOWNWARD) != 0) return 0;
  const double bottom = 1.25, top = -2.5;
  __asm__ volatile("fldl %0\n\tfldl %1" : : "m"(bottom), "m"(top) : "st", "st(1)");
  fenv_t environment;
  __asm__ volatile("fnstenv %0" : "=m"(environment) : : "memory");
  environment.__status_word |= FE_INVALID | 0x4500;
  __asm__ volatile("fldenv %0" : : "m"(environment) : "memory");
  uint32_t initial_sse = mxcsr() | FE_INEXACT | DENORMAL;
  __asm__ volatile("ldmxcsr %0" : : "m"(initial_sse) : "memory");
  if (enabled && feenableexcept(FE_DIVBYZERO | FE_OVERFLOW) != 0) return 0;
  const uint16_t before_control = control(), before_status = status();
  const uint32_t before_sse = mxcsr();
  const fexcept_t saved = FE_UNDERFLOW | FE_INVALID | DENORMAL | 0x8000;
  errno = E2BIG;
  if (test_saved(&saved, -1) != (FE_UNDERFLOW | FE_INVALID) ||
      test_saved(&saved, FE_UNDERFLOW | FE_DIVBYZERO) != FE_UNDERFLOW ||
      test_saved(&saved, DENORMAL | UNKNOWN) != 0 || test_saved(&saved, 0) != 0 ||
      control() != before_control || status() != before_status || mxcsr() != before_sse) return 0;
  if (set_flags(DENORMAL | UNKNOWN) != 0 || mxcsr() != before_sse ||
      set_flags(FE_DIVBYZERO | FE_OVERFLOW) != 0 ||
      mxcsr() != (before_sse | FE_DIVBYZERO | FE_OVERFLOW) ||
      control() != before_control || status() != before_status ||
      set_flags(-1) != 0 || mxcsr() != (before_sse | FE_ALL_EXCEPT) ||
      control() != before_control || status() != before_status || errno != E2BIG) return 0;
  if (fedisableexcept(FE_ALL_EXCEPT) < 0) return 0;
  double observed_top, observed_bottom;
  __asm__ volatile("fstpl %0\n\tfstpl %1" : "=m"(observed_top), "=m"(observed_bottom) : : "st", "st(1)");
  return observed_top == top && observed_bottom == bottom;
}

int main(void) {
  fenv_t original;
  struct sigaction action = { .sa_handler = unexpected_trap };
  if (fegetenv(&original) != 0 || sigemptyset(&action.sa_mask) != 0 ||
      sigaction(SIGFPE, &action, NULL) != 0) return 1;
  if (!check_flags(0) || !check_flags(1) || fesetenv(&original) != 0) return 3;
  puts("LIBM_FENV_SET_TEST_THUNK_OK");
  return 7;
}
