// SPDX-License-Identifier: MIT
#include <fenv.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static uint16_t read_x87_control(void) {
  uint16_t control;
  __asm__ volatile("fnstcw %0" : "=m"(control));
  return control;
}

static uint32_t read_mxcsr(void) {
  uint32_t control;
  __asm__ volatile("stmxcsr %0" : "=m"(control));
  return control;
}

int main(void) {
  static const int modes[] = {
    FE_TONEAREST,
    FE_DOWNWARD,
    FE_UPWARD,
    FE_TOWARDZERO,
  };
  const int initial_mode = fegetround();

  for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
    const uint16_t old_x87 = read_x87_control();
    const uint32_t old_mxcsr = read_mxcsr();
    const int mode = modes[i];
    if (fesetround(mode) != 0 || fegetround() != mode) {
      return 1;
    }

    const uint16_t new_x87 = read_x87_control();
    const uint32_t new_mxcsr = read_mxcsr();
    if ((new_x87 & 0x0c00u) != (uint16_t)mode ||
        (new_x87 & ~0x0c00u) != (old_x87 & ~0x0c00u) ||
        (new_mxcsr & 0x6000u) != ((uint32_t)mode << 3) ||
        (new_mxcsr & ~0x6000u) != (old_mxcsr & ~0x6000u)) {
      return 2;
    }
  }

  const uint16_t before_bad_x87 = read_x87_control();
  const uint32_t before_bad_mxcsr = read_mxcsr();
  const int before_bad_mode = fegetround();
  errno = EDOM;
  if (fesetround(0x1000) == 0 ||
      read_x87_control() != before_bad_x87 ||
      read_mxcsr() != before_bad_mxcsr || fegetround() != before_bad_mode ||
      errno != EDOM) {
    return 3;
  }

  if (fesetround(initial_mode) != 0) {
    return 4;
  }
  puts("LIBM_GUEST_ROUNDING_OK");
  return 7;
}
