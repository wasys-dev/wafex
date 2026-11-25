// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

enum { DENORMAL = 2, UNKNOWN_MASK = DENORMAL | 0x40000000 };
extern const char fenv_divide_instruction[];

static uint16_t read_control(void) {
  uint16_t control;
  __asm__ volatile("fnstcw %0" : "=m"(control));
  return control;
}

static uint16_t read_status(void) {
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

static int control_is(uint16_t control, uint16_t status, uint32_t mxcsr, int enabled) {
  return read_control() == control && read_status() == status && read_mxcsr() == mxcsr &&
         fegetexcept() == enabled && fegetround() == FE_DOWNWARD && errno == E2BIG;
}

static int verify_trap_masks(void) {
  if (fedisableexcept(FE_ALL_EXCEPT) < 0 || feclearexcept(FE_ALL_EXCEPT) != 0 ||
      fesetround(FE_DOWNWARD) != 0) {
    return 0;
  }
  const uint16_t all_masked = read_control();
  const uint16_t status = read_status();
  const uint32_t all_sse_masked = read_mxcsr();
  // Seed sticky status and deliberately enable SSE overflow alone. The
  // GNU query/return values are derived from x87, while updates touch both.
  const uint32_t sse = (all_sse_masked | FE_INEXACT | DENORMAL) & ~(FE_OVERFLOW << 7);
  write_mxcsr(sse);
  errno = E2BIG;
  if (!control_is(all_masked, status, sse, 0) || feenableexcept(UNKNOWN_MASK) != 0 ||
      fedisableexcept(UNKNOWN_MASK) != 0 || !control_is(all_masked, status, sse, 0)) {
    return 0;
  }
  if (feenableexcept(FE_DIVBYZERO | UNKNOWN_MASK) != 0 ||
      !control_is(all_masked & ~FE_DIVBYZERO, status, sse & ~(FE_DIVBYZERO << 7), FE_DIVBYZERO)) {
    return 0;
  }
  if (fedisableexcept(FE_DIVBYZERO) != FE_DIVBYZERO || !control_is(all_masked, status, sse, 0)) {
    return 0;
  }
  return feenableexcept(-1) == 0 &&
         control_is(all_masked & ~FE_ALL_EXCEPT, status, sse & ~(FE_ALL_EXCEPT << 7), FE_ALL_EXCEPT) &&
         fedisableexcept(-1) == FE_ALL_EXCEPT &&
         control_is(all_masked, status, all_sse_masked | FE_INEXACT | DENORMAL, 0);
}

static void on_divide(int signal_number, siginfo_t* info, void* context) {
  (void)context;
  static const char success[] = "LIBM_FENV_TRAPS_THUNK_OK\n";
  if (signal_number == SIGFPE && info && info->si_code == FPE_FLTDIV &&
      info->si_addr == fenv_divide_instruction &&
      write(STDOUT_FILENO, success, sizeof(success) - 1) == sizeof(success) - 1) {
    _exit(7);
  }
  _exit(4);
}

__attribute__((noinline, noreturn)) static void do_divide(void) {
  double numerator = 1.0;
  const double denominator = 0.0;
  __asm__ volatile(".global fenv_divide_instruction\n"
                   "fenv_divide_instruction:\n\tdivsd %1, %0"
                   : "+x"(numerator) : "x"(denominator));
  _exit(5);
}

int main(void) {
  if (!verify_trap_masks()) {
    fputs("libm x86 trap mask semantics failed\n", stderr);
    return 1;
  }
  struct sigaction action = { .sa_sigaction = on_divide, .sa_flags = SA_SIGINFO };
  if (sigemptyset(&action.sa_mask) != 0 || sigaction(SIGFPE, &action, NULL) != 0 ||
      feclearexcept(FE_ALL_EXCEPT) != 0 || feenableexcept(FE_DIVBYZERO) != 0 ||
      fegetexcept() != FE_DIVBYZERO) {
    return 2;
  }
  do_divide();
}
