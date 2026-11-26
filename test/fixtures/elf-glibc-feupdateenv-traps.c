// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <fenv.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

enum { X87_ROUND = 0x0c00, SSE_ROUND = 0x6000, X87_PENDING = 0x8080 };
static const int raised_set = FE_OVERFLOW | FE_UNDERFLOW | FE_INEXACT;
static const char success[] = "GLIBC_FEUPDATEENV_TRAPS_OK\n";
static volatile sig_atomic_t expected_exception, expected_code, expected_control, expected_mxcsr;

static uint16_t x87_control(void) {
  uint16_t value;
  __asm__ volatile("fnstcw %0" : "=m"(value));
  return value;
}

static uint16_t x87_status(void) {
  uint16_t value;
  __asm__ volatile("fnstsw %0" : "=m"(value));
  return value;
}

static uint32_t sse_status(void) {
  uint32_t value;
  __asm__ volatile("stmxcsr %0" : "=m"(value));
  return value;
}

static void set_sse_status(uint32_t value) {
  __asm__ volatile("ldmxcsr %0" : : "m"(value) : "memory");
}

static _Noreturn void succeed(void) {
  if (write(STDOUT_FILENO, success, sizeof(success) - 1) != sizeof(success) - 1) {
    _exit(6);
  }
  _exit(7);
}

static void on_trap(int number, siginfo_t* info, void* opaque) {
  const ucontext_t* context = opaque;
  const struct _libc_fpstate* fp = context->uc_mcontext.fpregs;
  const uintptr_t rip = (uintptr_t)context->uc_mcontext.gregs[REG_RIP];
  if (expected_code == 0 || number != SIGFPE || !info || info->si_code != expected_code ||
      (uintptr_t)info->si_addr != rip || rip == 0 || *(const uint8_t*)rip != 0x9b) {
    _exit(4);
  }
  if (!fp || fp->cwd != expected_control || fp->mxcsr != (uint32_t)expected_mxcsr ||
      (fp->swd & (FE_ALL_EXCEPT | X87_PENDING)) != (expected_exception | X87_PENDING)) {
    _exit(5);
  }
  succeed();
}

int main(int argc, char** argv) {
  if (argc != 2) {
    return 1;
  }
  int seed;
  if (!strcmp(argv[1], "overflow")) {
    expected_exception = seed = FE_OVERFLOW;
    expected_code = FPE_FLTOVF;
  } else if (!strcmp(argv[1], "underflow")) {
    expected_exception = seed = FE_UNDERFLOW;
    expected_code = FPE_FLTUND;
  } else if (!strcmp(argv[1], "inexact")) {
    expected_exception = seed = FE_INEXACT;
    expected_code = FPE_FLTRES;
  } else if (!strcmp(argv[1], "masked")) {
    seed = raised_set;
  } else {
    return 1;
  }

  struct sigaction action = {.sa_sigaction = on_trap, .sa_flags = SA_SIGINFO};
  if (sigemptyset(&action.sa_mask) != 0 || sigaction(SIGFPE, &action, NULL) != 0 ||
      fesetenv(FE_DFL_ENV) != 0 || fesetround(FE_DOWNWARD) != 0 ||
      (expected_exception != 0 && feenableexcept(expected_exception) < 0)) {
    return 2;
  }

  // Keep an unrelated, masked sticky bit in the destination environment.
  set_sse_status(sse_status() | FE_DIVBYZERO);
  fenv_t destination;
  if (fegetenv(&destination) != 0) {
    return 2;
  }
  expected_control = x87_control();
  expected_mxcsr = (sig_atomic_t)sse_status();
  const int expected_masks = FE_ALL_EXCEPT & ~expected_exception;
  if ((expected_control & (X87_ROUND | FE_ALL_EXCEPT)) != (FE_DOWNWARD | expected_masks) ||
      ((uint32_t)expected_mxcsr & (SSE_ROUND | (FE_ALL_EXCEPT << 7))) !=
        (uint32_t)((FE_DOWNWARD << 3) | (expected_masks << 7))) {
    return 2;
  }

  // Use a distinct rounding mode, all traps masked and the flags present
  // only in MXCSR. The real libm must restore the saved environment before
  // raising those flags through its x87 exception path.
  if (fesetenv(FE_DFL_ENV) != 0 || fesetround(FE_UPWARD) != 0) {
    return 3;
  }
  set_sse_status(sse_status() | (uint32_t)seed);
  if ((x87_status() & FE_ALL_EXCEPT) != 0 || (sse_status() & FE_ALL_EXCEPT) != (uint32_t)seed ||
      feupdateenv(&destination) != 0) {
    return 3;
  }
  if (expected_code != 0) {
    return 4; // Returning normally means the enabled exception was lost.
  }
  if (x87_control() != expected_control || sse_status() != (uint32_t)expected_mxcsr ||
      (x87_status() & (FE_ALL_EXCEPT | X87_PENDING)) != seed ||
      fegetround() != FE_DOWNWARD || fegetexcept() != 0 || fetestexcept(FE_ALL_EXCEPT) != (seed | FE_DIVBYZERO)) {
    return 5;
  }
  succeed();
}
