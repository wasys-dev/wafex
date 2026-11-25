// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

enum {
  X87_CONTROLS = 0x0f3f, X87_STATUS_FLAGS = 0x3f, X87_POSITION_AND_CONDITIONS = 0x7f00,
  X87_DOUBLE_PRECISION = 0x0200, X87_EXTENDED = 0x0300,
  SSE_CONTROLS_AND_FLAGS = 0xffff, DENORMAL = 2,
};
_Static_assert(sizeof(fenv_t) == 32 && offsetof(fenv_t, __mxcsr) == 28, "glibc x86-64 fenv_t");

static uint16_t control_word(void) {
  uint16_t control;
  __asm__ volatile("fnstcw %0" : "=m"(control));
  return control;
}

static uint16_t status_word(void) {
  uint16_t status;
  __asm__ volatile("fnstsw %0" : "=m"(status));
  return status;
}

static uint32_t mxcsr_word(void) {
  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  return mxcsr;
}

static void set_x87_invalid(void) {
  fenv_t scratch;
  __asm__ volatile("fnstenv %0" : "=m"(scratch) : : "memory");
  scratch.__status_word |= FE_INVALID;
  __asm__ volatile("fldenv %0" : : "m"(scratch) : "memory");
}

int main(void) {
  fenv_t original;
  if (fegetenv(&original) != 0 || fesetenv(FE_DFL_ENV) != 0 ||
      feenableexcept(FE_DIVBYZERO) != 0 || fesetround(FE_DOWNWARD) != 0) {
    return 1;
  }

  const double bottom = 1.25;
  const double top = -2.5;
  __asm__ volatile("fldl %0\n\tfldl %1" : : "m"(bottom), "m"(top) : "st", "st(1)");
  const uint16_t requested_control = (control_word() & ~X87_EXTENDED) | X87_DOUBLE_PRECISION;
  __asm__ volatile("fldcw %0" : : "m"(requested_control) : "memory");
  set_x87_invalid();
  const uint32_t requested_sse = (mxcsr_word() & ~0x6000u) |
    (FE_UPWARD << 3) | FE_OVERFLOW | DENORMAL | 0x8040u;
  __asm__ volatile("ldmxcsr %0" : : "m"(requested_sse) : "memory");

  const uint16_t live_control = control_word();
  const uint16_t live_status = status_word();
  struct {
    uint32_t before;
    fenv_t env;
    uint32_t after;
  } image = { .before = 0xaabbccdd, .after = 0xeeff1122 };

  errno = E2BIG;
  if (fegetenv(&image.env) != 0 || image.before != 0xaabbccdd || image.after != 0xeeff1122 ||
      image.env.__control_word != live_control || image.env.__status_word != live_status ||
      image.env.__mxcsr != requested_sse || !(live_status & FE_INVALID) ||
      control_word() != live_control || status_word() != live_status || mxcsr_word() != requested_sse) {
    fputs("fegetenv snapshot changed live controls or returned wrong layout\n", stderr);
    return 2;
  }

  fenv_t held;
  if (feholdexcept(&held) != 0 || held.__control_word != live_control || held.__status_word != live_status ||
      held.__mxcsr != requested_sse || control_word() != (live_control | X87_STATUS_FLAGS) ||
      (status_word() & (X87_POSITION_AND_CONDITIONS | X87_STATUS_FLAGS)) != (live_status & X87_POSITION_AND_CONDITIONS) ||
      mxcsr_word() != ((requested_sse & ~X87_STATUS_FLAGS) | 0x1f80u) || fegetexcept() != 0) {
    fputs("feholdexcept did not save and mask both units\n", stderr);
    return 3;
  }

  // A glibc restore takes the incoming controls and sticky bits, and keeps
  // the live x87 TOP, tags, and reserved control bits.
  held.__control_word ^= 0x1000;
  held.__status_word ^= X87_POSITION_AND_CONDITIONS;
  held.__tags = 0xffff;
  if (fesetenv(&held) != 0 || control_word() != live_control ||
      (status_word() & (X87_POSITION_AND_CONDITIONS | X87_STATUS_FLAGS)) !=
        (live_status & (X87_POSITION_AND_CONDITIONS | X87_STATUS_FLAGS)) ||
      mxcsr_word() != requested_sse || fegetexcept() != FE_DIVBYZERO) {
    fputs("fesetenv restore changed x87 stack metadata or missed requested controls\n", stderr);
    return 4;
  }

  if (fesetenv(FE_NOMASK_ENV) != 0 || (control_word() & X87_CONTROLS) != (X87_EXTENDED | DENORMAL) ||
      (status_word() & X87_STATUS_FLAGS) != 0 || (mxcsr_word() & SSE_CONTROLS_AND_FLAGS) != (DENORMAL << 7) ||
      fegetexcept() != FE_ALL_EXCEPT || fegetround() != FE_TONEAREST) {
    return 5;
  }
  if (fesetenv(FE_DFL_ENV) != 0 || (control_word() & X87_CONTROLS) != (X87_EXTENDED | X87_STATUS_FLAGS) ||
      (status_word() & X87_STATUS_FLAGS) != 0 || (mxcsr_word() & SSE_CONTROLS_AND_FLAGS) != 0x1f80u ||
      fegetexcept() != 0 || fegetround() != FE_TONEAREST || errno != E2BIG) {
    return 6;
  }

  double restored_top, restored_bottom;
  __asm__ volatile("fstpl %0\n\tfstpl %1" : "=m"(restored_top), "=m"(restored_bottom) : : "st", "st(1)");
  if (restored_top != top || restored_bottom != bottom || fesetenv(&original) != 0) {
    return 8;
  }
  puts("LIBM_FENV_ENVIRONMENT_THUNK_OK");
  return 7;
}
