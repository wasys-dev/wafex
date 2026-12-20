// SPDX-License-Identifier: MIT
// Build with aarch64-linux-gnu-gcc -O2 -static.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

int main(void) {
  const double a = 2, b = 3, c = 5;
  const float x = 2, y = 3, z = 5;
  double d[2];
  float s[4];
#define CHECK_FMA(op, result) \
  __asm__ volatile(op " d0, %d1, %d2, %d3\n str q0, [%0]" \
                   : : "r"(d), "w"(a), "w"(b), "w"(c) : "memory", "v0"); \
  __asm__ volatile(op " s0, %s1, %s2, %s3\n str q0, [%0]" \
                   : : "r"(s), "w"(x), "w"(y), "w"(z) : "memory", "v0"); \
  assert(d[0] == (result) && d[1] == 0); \
  assert(s[0] == (result) && s[1] == 0 && s[2] == 0 && s[3] == 0)
  CHECK_FMA("fmadd", 11);
  CHECK_FMA("fmsub", -1);
  CHECK_FMA("fnmadd", -11);
  CHECK_FMA("fnmsub", 1);
#undef CHECK_FMA
  // A separate multiply would round the product to one and lose the residual.
  double residual;
  float narrow;
  __asm__ volatile("fmadd %d0, %d1, %d2, %d3"
                   : "=w"(residual) : "w"(1.0 + 0x1p-27), "w"(1.0 - 0x1p-27), "w"(-1.0));
  __asm__ volatile("fmadd %s0, %s1, %s2, %s3"
                   : "=w"(narrow) : "w"(1.0f + 0x1p-13f), "w"(1.0f - 0x1p-13f), "w"(-1.0f));
  assert(residual == -0x1p-54 && narrow == -0x1p-26f);
  puts("arm64 fused multiply-add checks passed");
}
