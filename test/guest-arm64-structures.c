// SPDX-License-Identifier: MIT
// Build with aarch64-linux-gnu-gcc -O2 -static, run under ARM64 wafex.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int main(void) {
  uint32_t src[12] = {1, 2, 3, 4, 5, 6, 0x80000000, 8, 9, UINT32_MAX, 11, 12};
  uint32_t *in = src, dst[12] = {}, *out = dst;
  uint64_t wide[4] = {};
  __asm__ volatile(
    "movi v28.2d, #0\n"
    "ld3 {v29.4s-v31.4s}, [%0], #48\n"
    "uaddw2 v0.2d, v28.2d, v29.4s\n"
    "uaddw v1.2d, v28.2d, v29.2s\n"
    "stp q1, q0, [%2]\n"
    "st3 {v29.4s-v31.4s}, [%1], #48"
    : "+&r"(in), "+&r"(out) : "r"(wide)
    : "v0", "v1", "v28", "v29", "v30", "v31", "memory");
  assert(in == src + 12 && out == dst + 12);
  assert(!memcmp(src, dst, sizeof src));
  for (unsigned i = 0; i < 4; i++) assert(wide[i] == src[3 * i]);

  uint8_t bytes[32], fields[64];
  for (unsigned i = 0; i < 32; ++i) bytes[i] = i + 1;
  uint8_t *p = bytes;
  __asm__ volatile(
    "ld4 {v30.8b, v31.8b, v0.8b, v1.8b}, [%0], %2\n"
    "stp q30, q31, [%1]\n stp q0, q1, [%1, #32]"
    : "+&r"(p) : "r"(fields), "r"((uintptr_t)17) : "memory", "v0", "v1", "v30", "v31");
  assert(p == bytes + 17);
  for (unsigned i = 0; i < 64; ++i) {
    unsigned lane = i % 16, reg = i / 16;
    assert(fields[i] == (lane < 8 ? bytes[lane * 4 + reg] : 0));
  }
  __asm__ volatile(
    "ld2 {v2.8h, v3.8h}, [%1]\n"
    "stp q2, q3, [%0]\n"
    "st2 {v2.8h, v3.8h}, [%0]"
    : : "r"(fields), "r"(bytes) : "memory", "v2", "v3");
  assert(!memcmp(bytes, fields, sizeof bytes));

  int16_t sums[8];
  __asm__ volatile(
    "movi v0.16b, #255\n movi v1.16b, #2\n"
    "saddl2 v2.8h, v0.16b, v1.16b\n"
    "ssubw v3.8h, v2.8h, v0.8b\n str q3, [%0]"
    : : "r"(sums) : "memory", "v0", "v1", "v2", "v3");
  for (unsigned i = 0; i < 8; ++i) assert(sums[i] == 2);

  uint64_t value[2] = {};
#define CHECK_SCALAR(setup, instruction, expected) \
  __asm__ volatile(setup "\n" instruction "\n str q0,[%0]" : : "r"(value) : "v0", "memory"); \
  assert(value[0] == (expected) && value[1] == 0)
  CHECK_SCALAR("movi v0.16b, #255", "addv b0, v0.8b", 248);
  CHECK_SCALAR("movi v0.16b, #255", "addv b0, v0.16b", 240);
  CHECK_SCALAR("movi v0.8h, #7", "addv h0, v0.4h", 28);
  CHECK_SCALAR("movi v0.4s, #7", "addv s0, v0.4s", 28);
  CHECK_SCALAR("movi v0.16b, #255", "ushr d0, d0, #56", 255);
  CHECK_SCALAR("movi v0.16b, #255", "ushr d0, d0, #64", 0);
  CHECK_SCALAR("movi v0.16b, #255", "sshr d0, d0, #64", UINT64_MAX);
  CHECK_SCALAR("movi v0.16b, #255", "shl d0, d0, #63", 1ULL << 63);
  CHECK_SCALAR("movi v0.16b, #77", "uminv b0, v0.8b", 77);
  CHECK_SCALAR("movi v0.16b, #255", "umaxv b0, v0.16b", 255);
  CHECK_SCALAR("movi v0.4s, #201", "umaxv s0, v0.4s", 201);
  puts("arm64 structured loads, arithmetic and reduction checks passed");
}
