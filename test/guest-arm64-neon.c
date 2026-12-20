// SPDX-License-Identifier: MIT
// Compile with aarch64-linux-gnu-gcc -O2 -static, then run inside the guest.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>

int main(void) {
  const uint8_t a[16] = {0, 1, 2, 4, 127, 128, 200, 255, 8, 9, 10, 11, 12, 13, 14, 15};
  const uint8_t b[16] = {1, 2, 3, 4, 16, 127, 200, 32};
  uint8_t out[16] = {0};
  __asm__ volatile("ldr q0, [%1]\n ldr q1, [%2]\n cmtst v0.8b, v0.8b, v1.8b\n str q0, [%0]"
                   : : "r"(out), "r"(a), "r"(b) : "v0", "v1", "memory");
  for (int i = 0; i < 16; ++i) assert(out[i] == (i < 8 && (a[i] & b[i]) ? 255 : 0));
  __asm__ volatile("ldr q0, [%1]\n cmlt v0.16b, v0.16b, #0\n str q0, [%0]"
                   : : "r"(out), "r"(a) : "v0", "memory");
  for (int i = 0; i < 16; ++i) assert(out[i] == (a[i] >= 128 ? 255 : 0));
  __asm__ volatile("ldr q0, [%1]\n dup v0.2d, v0.d[1]\n str q0, [%0]"
                   : : "r"(out), "r"(a) : "v0", "memory");
  for (int i = 0; i < 16; ++i) assert(out[i] == a[8 + i % 8]);
  const uint8_t *src = b;
  uint8_t *dst = out;
  __asm__ volatile("ldr q0, [%2]\n ld1 {v0.b}[15], [%0], #1\n ld1 {v0.h}[2], [%0], #2\n"
                   "ld1 {v0.s}[2], [%0]\n st1 {v0.d}[1], [%1], #8\n st1 {v0.h}[2], [%1]\n"
                   : "+&r"(src), "+&r"(dst) : "r"(a) : "v0", "memory");
  const uint8_t wanted[10] = {4, 16, 127, 200, 12, 13, 14, 1, 2, 3};
  assert(src == b + 3 && dst == out + 8);
  assert(memcmp(out, wanted, sizeof wanted) == 0);
  uint64_t sums[2] = {UINT64_MAX, 2};
  __asm__ volatile("ldr q0, [%0]\n addp d0, v0.2d\n str q0, [%0]"
                   : : "r"(sums) : "v0", "memory");
  assert(sums[0] == 1 && sums[1] == 0);
  assert(getrandom(out, sizeof out, 0) == (ssize_t)sizeof out);
  puts("arm64 vector and getrandom checks passed");
  return 0;
}
