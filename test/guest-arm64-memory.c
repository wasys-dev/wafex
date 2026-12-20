// SPDX-License-Identifier: MIT
// aarch64-linux-gnu-gcc -O2 -static -march=armv8.1-a+lse
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void check_widths(void) {
  uint32_t value = 0x11223344, result;
  __asm__ volatile("swpalb wzr, %w0, [%1]" : "=r"(result) : "r"(&value) : "memory");
  assert(result == 0x44 && value == 0x11223300);
  __asm__ volatile("swpalh wzr, %w0, [%1]" : "=r"(result) : "r"(&value) : "memory");
  assert(result == 0x3300 && value == 0x11220000);
  __asm__ volatile("strb wzr, [%0, #3]\n strh wzr, [%0]" : : "r"(&value) : "memory");
  assert(value == 0x00220000);
}

static void check_replicate(void) {
  uint32_t input[] = {0x10203040, 0x50607080, 0x90123456, 0xabcdef01};
  uint32_t out[16];
  uint32_t *p = input;
  __asm__ volatile("ld4r {v30.4s, v31.4s, v0.4s, v1.4s}, [%0], #16\n"
                   "stp q30, q31, [%1]\n stp q0, q1, [%1, #32]"
                   : "+&r"(p) : "r"(out) : "memory", "v30", "v31", "v0", "v1");
  assert(p == input + 4);
  for (unsigned i = 0; i < 16; ++i) assert(out[i] == input[i / 4]);
  p = input;
  __asm__ volatile("ld3r {v0.2s-v2.2s}, [%0], %2\n"
                   "stp q0, q1, [%1]\n str q2, [%1, #32]"
                   : "+&r"(p) : "r"(out), "r"((uintptr_t)8) : "memory", "v0", "v1", "v2");
  assert(p == input + 2);
  for (unsigned i = 0; i < 12; ++i) assert(out[i] == (i % 4 < 2 ? input[i / 4] : 0));
}

static void check_extract(void) {
  uint8_t in[32], out[32];
  for (unsigned i = 0; i < 32; ++i) in[i] = i + 1;
  __asm__ volatile("ldp q0, q1, [%1]\n ext v2.16b, v0.16b, v1.16b, #13\n"
                   "ext v0.8b, v0.8b, v1.8b, #5\n stp q2, q0, [%0]"
                   : : "r"(out), "r"(in) : "v0", "v1", "v2", "memory");
  assert(memcmp(out, in + 13, 16) == 0);
  assert(memcmp(out + 16, in + 5, 3) == 0 && memcmp(out + 19, in + 16, 5) == 0);
  for (unsigned i = 24; i < 32; ++i) assert(out[i] == 0);
}

int main(void) {
  check_widths();
  check_replicate();
  check_extract();
  puts("arm64 memory and extract checks passed");
}
