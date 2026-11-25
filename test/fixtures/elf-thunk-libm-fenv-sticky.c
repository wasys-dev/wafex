// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

enum { DENORMAL = 0x02, UNKNOWN = 0x40000000 };
_Static_assert(sizeof(fexcept_t) == 2, "x86-64 exception flag ABI");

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

static void seed_x87(void) {
  fenv_t image;
  __asm__ volatile("fnstenv %0" : "=m"(image) : : "memory");
  image.__status_word |= FE_INVALID;
  __asm__ volatile("fldenv %0" : : "m"(image) : "memory");
}

static void unexpected_trap(int signal_number) {
  (void)signal_number;
  _exit(9);
}

int main(void) {
  struct sigaction action = { .sa_handler = unexpected_trap };
  if (sigemptyset(&action.sa_mask) != 0 || sigaction(SIGFPE, &action, NULL) != 0 ||
      fedisableexcept(FE_ALL_EXCEPT) < 0 || feclearexcept(FE_ALL_EXCEPT) != 0 || fesetround(FE_DOWNWARD) != 0) {
    return 1;
  }
  const uint16_t control = read_control();
  const uint16_t cleared_status = read_status();
  const uint32_t mxcsr_controls = read_mxcsr() & ~0x3fu;
  seed_x87();
  const uint32_t sse_initial = mxcsr_controls | FE_UNDERFLOW | FE_DIVBYZERO | DENORMAL;
  write_mxcsr(sse_initial);
  errno = E2BIG;

  struct {
    uint16_t before;
    fexcept_t flags;
    uint16_t after;
  } saved = { .before = 0xabcd, .flags = 0xffff, .after = 0x1234 };
  if (fegetexceptflag(&saved.flags, FE_INVALID | FE_UNDERFLOW | FE_OVERFLOW | DENORMAL | UNKNOWN) != 0 ||
      saved.flags != (FE_INVALID | FE_UNDERFLOW) || saved.before != 0xabcd || saved.after != 0x1234 ||
      read_mxcsr() != sse_initial || read_status() != (cleared_status | FE_INVALID) || read_control() != control) {
    return 2;
  }
  if (fegetexceptflag(&saved.flags, DENORMAL | UNKNOWN) != 0 || saved.flags != 0) {
    return 3;
  }
  const fexcept_t replacement = FE_INVALID | FE_OVERFLOW | FE_INEXACT | DENORMAL;
  const uint32_t sse_replaced = mxcsr_controls | FE_INVALID | FE_OVERFLOW | FE_UNDERFLOW | DENORMAL;
  if (fesetexceptflag(&replacement, FE_INVALID | FE_OVERFLOW | FE_DIVBYZERO | DENORMAL | UNKNOWN) != 0 ||
      read_mxcsr() != sse_replaced || read_status() != (cleared_status | FE_INVALID) || read_control() != control ||
      fetestexcept(FE_ALL_EXCEPT) != (FE_INVALID | FE_OVERFLOW | FE_UNDERFLOW)) {
    return 4;
  }
  if (fesetexceptflag(&saved.flags, FE_INVALID | FE_OVERFLOW | DENORMAL) != 0 ||
      read_mxcsr() != (mxcsr_controls | FE_UNDERFLOW | DENORMAL) || read_status() != cleared_status ||
      read_control() != control || fegetround() != FE_DOWNWARD || errno != E2BIG) {
    return 5;
  }

  // Installing the sticky divide-by-zero flag must not trigger its enabled
  // trap. x87 remains clear while MXCSR records it.
  const fexcept_t divide = FE_DIVBYZERO;
  if (feenableexcept(FE_DIVBYZERO) != 0 || fesetexceptflag(&divide, FE_DIVBYZERO) != 0 ||
      fegetexcept() != FE_DIVBYZERO || read_control() != (control & ~FE_DIVBYZERO) ||
      read_status() != cleared_status || read_mxcsr() != ((mxcsr_controls & ~(FE_DIVBYZERO << 7)) |
                                                         FE_DIVBYZERO | FE_UNDERFLOW | DENORMAL) ||
      fegetexceptflag(&saved.flags, -1) != 0 || saved.flags != (FE_DIVBYZERO | FE_UNDERFLOW) ||
      fedisableexcept(FE_DIVBYZERO) != FE_DIVBYZERO || errno != E2BIG) {
    return 6;
  }
  puts("LIBM_FENV_STICKY_THUNK_OK");
  return 7;
}
