// SPDX-License-Identifier: MIT
/*
 * Guest x86-64 floating-point rounding entry points.
 *
 * The accepted modes and x87/MXCSR update sequence follow the pinned musl
 * implementation at HighCWu/musl d485dfd92bc6c6f94b7d1a8a10103f67e25209e8:
 * src/fenv/fesetround.c and src/fenv/x86_64/fenv.s. These instructions must
 * execute in the guest CPU state; they must not use the Wasm host fenv.
 */

#include <fenv.h>
#include <stdint.h>

extern "C" {

__attribute__((visibility("default"))) int fegetround(void) noexcept {
  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  return static_cast<int>((mxcsr >> 3) & 0x0c00);
}

__attribute__((visibility("default"))) int fesetround(int round) noexcept {
  if (round != FE_TONEAREST && round != FE_DOWNWARD && round != FE_UPWARD &&
      round != FE_TOWARDZERO) {
    return -1;
  }

  uint16_t x87_control;
  __asm__ volatile("fnstcw %0" : "=m"(x87_control));
  x87_control = static_cast<uint16_t>((x87_control & ~0x0c00u) | round);
  __asm__ volatile("fldcw %0" : : "m"(x87_control) : "memory");

  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  mxcsr = (mxcsr & ~0x6000u) | (static_cast<uint32_t>(round) << 3);
  __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr) : "memory");
  return 0;
}

}
