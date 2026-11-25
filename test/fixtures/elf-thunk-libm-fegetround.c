// SPDX-License-Identifier: MIT
#include <fenv.h>
#include <stdint.h>
#include <stdio.h>

int main(void) {
  if (fesetround(FE_DOWNWARD) != 0) {
    return 2;
  }
  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  mxcsr = (mxcsr & ~0x6000u) | (FE_UPWARD << 3);
  __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr) : "memory");
  const int mode = fegetround();
  printf("fegetround=%#x\n", (unsigned)mode);
  return mode == FE_DOWNWARD ? 7 : 1;
}
