// SPDX-License-Identifier: MIT
// Build with aarch64-linux-gnu-gcc -O2 -static and run in the ARM64 guest.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

static void check_compare(double x, double y, int take, unsigned expected) {
  unsigned n, z, c, v;
  __asm__ volatile(
      "cmp %w4, #0\n fccmp %d5, %d6, #9, ne\n"
      "cset %w0, mi\n cset %w1, eq\n cset %w2, cs\n cset %w3, vs"
      : "=r"(n), "=r"(z), "=r"(c), "=r"(v) : "r"(take), "w"(x), "w"(y) : "cc");
  assert(((n << 3) | (z << 2) | (c << 1) | v) == expected);
}

int main(void) {
  uint64_t buf[2], signed_byte, signed_word;
  const uint64_t words[2] = {0x1122334455667780ULL, 0x800000017fffffffULL};
  __asm__ volatile(
      "ldr q1, [%2]\n smov %w0, v1.b[0]\n smov %1, v1.s[3]\n"
      "mov d1, v1.d[1]\n str q1, [%3]"
      : "=&r"(signed_byte), "=&r"(signed_word) : "r"(words), "r"(buf) : "v1", "memory");
  assert(signed_byte == 0xffffff80 && signed_word == 0xffffffff80000001ULL);
  assert(buf[0] == words[1] && buf[1] == 0);

#define CHECK_OP(setup, insn, lo, hi) \
  __asm__ volatile(setup "\n" insn "\n str q0, [%0]" : : "r"(buf), "r"(words) : "v0", "v1", "memory"); \
  assert(buf[0] == (uint64_t)(lo) && buf[1] == (uint64_t)(hi))
  CHECK_OP("ldr q1, [%1]", "sminv b0, v1.8b", 128, 0);
  CHECK_OP("ldr q1, [%1]", "smaxv s0, v1.4s", 0x7fffffff, 0);
  CHECK_OP("movi v1.16b, #255", "uaddlv h0, v1.8b", 2040, 0);
  CHECK_OP("movi v1.16b, #255", "saddlv h0, v1.16b", 0xfff0, 0);
  CHECK_OP("movi v1.16b, #255", "uaddlv d0, v1.4s", 0x3fffffffcULL, 0);
  CHECK_OP("movi v1.16b, #255\n movi v0.16b, #9", "uqsub v0.16b, v0.16b, v1.16b", 0, 0);
  CHECK_OP("movi v1.16b, #255\n movi v0.16b, #9", "uqadd v0.8b, v0.8b, v1.8b", UINT64_MAX, 0);
  CHECK_OP("movi v0.16b, #127", "sqadd v0.8b, v0.8b, v0.8b", 0x7f7f7f7f7f7f7f7fULL, 0);
  CHECK_OP("movi v0.16b, #128\n movi v1.16b, #1", "sqsub v0.8b, v0.8b, v1.8b", 0x8080808080808080ULL, 0);
  CHECK_OP("movi v0.16b, #255\n movi v1.16b, #0", "sri v0.2s, v1.2s, #20", 0xfffff000fffff000ULL, 0);
  CHECK_OP("movi v0.16b, #255\n movi v1.16b, #0", "sli v0.8b, v1.8b, #4", 0x0f0f0f0f0f0f0f0fULL, 0);
  CHECK_OP("movi v0.8h, #1\n movi v1.8h, #8", "usra v0.8h, v1.8h, #2", 0x0003000300030003ULL, 0x0003000300030003ULL);
  CHECK_OP("movi v0.16b, #1\n movi v1.16b, #255", "ssra v0.8b, v1.8b, #8", 0, 0);
  CHECK_OP("movi v0.16b, #255", "usra v0.2d, v0.2d, #64", UINT64_MAX, UINT64_MAX);
  CHECK_OP("ldr q0, [%1]", "sri v0.2d, v0.2d, #64", words[0], words[1]);
  CHECK_OP("movi v1.16b, #0", "fneg v0.2d, v1.2d", 1ULL << 63, 1ULL << 63);
  CHECK_OP("movi v1.16b, #255", "fabs v0.2s, v1.2s", 0x7fffffff7fffffffULL, 0);
  CHECK_OP("movi v1.16b, #255", "fcmeq v0.2d, v1.2d, v1.2d", 0, 0);
  CHECK_OP("movi v1.16b, #0", "fcmge v0.2d, v1.2d, v1.2d", UINT64_MAX, UINT64_MAX);
  CHECK_OP("movi v1.16b, #0", "fcmgt v0.4s, v1.4s, v1.4s", 0, 0);
  CHECK_OP("fmov d1, #2.5", "frinti d0, d1", 0x4000000000000000ULL, 0);
  CHECK_OP("ldr q1, [%1]", "rev16 v0.16b, v1.16b", 0x2211443366558077ULL, 0x00800100ff7fffffULL);
  CHECK_OP("ldr q0, [%1]", "rev16 v0.8b, v0.8b", 0x2211443366558077ULL, 0);
#undef CHECK_OP
  check_compare(1, 2, 0, 9);
  check_compare(1, 2, 1, 8);
  check_compare(2, 1, 1, 2);
  check_compare(2, 2, 1, 6);
  check_compare(__builtin_nan(""), 2, 1, 3);
  puts("arm64 lane and condition checks passed");
}
