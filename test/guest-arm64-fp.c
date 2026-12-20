// SPDX-License-Identifier: MIT
// Build with aarch64-linux-gnu-gcc -O2 -static and run in the ARM64 guest.
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

static void check_double(double x, uint64_t u64, uint32_t u32, int64_t s64) {
  uint64_t floor64, trunc64, lanes[2];
  uint32_t floor32, trunc32;
  __asm__ volatile("fcvtmu %0, %d4\n fcvtzu %1, %d4\n fcvtmu %w2, %d4\n fcvtzu %w3, %d4"
                   : "=r"(floor64), "=r"(trunc64), "=r"(floor32), "=r"(trunc32) : "w"(x));
  assert(floor64 == u64 && trunc64 == u64 && floor32 == u32 && trunc32 == u32);
  __asm__ volatile("fcvtzu d0, %d1\n str q0, [%0]"
                   : : "r"(lanes), "w"(x) : "memory", "v0");
  assert(lanes[0] == u64 && lanes[1] == 0);
  __asm__ volatile("fcvtzs d0, %d1\n str q0, [%0]"
                   : : "r"(lanes), "w"(x) : "memory", "v0");
  assert(lanes[0] == (uint64_t)s64 && lanes[1] == 0);
}

static void check_float(float x, uint64_t u64, uint32_t u32, int32_t s32) {
  uint64_t floor64, trunc64, lanes[2];
  uint32_t floor32, trunc32;
  __asm__ volatile("fcvtmu %0, %s4\n fcvtzu %1, %s4\n fcvtmu %w2, %s4\n fcvtzu %w3, %s4"
                   : "=r"(floor64), "=r"(trunc64), "=r"(floor32), "=r"(trunc32) : "w"(x));
  assert(floor64 == u64 && trunc64 == u64 && floor32 == u32 && trunc32 == u32);
  __asm__ volatile("fcvtzu s0, %s1\n str q0, [%0]"
                   : : "r"(lanes), "w"(x) : "memory", "v0");
  assert(lanes[0] == u32 && lanes[1] == 0);
  __asm__ volatile("fcvtzs s0, %s1\n str q0, [%0]"
                   : : "r"(lanes), "w"(x) : "memory", "v0");
  assert(lanes[0] == (uint32_t)s32 && lanes[1] == 0);
}

static void check_round(double x, int64_t near, int64_t up, int64_t down, int64_t trunc) {
  int64_t n, p, m, z;
  uint32_t nu, pu;
  __asm__ volatile("fcvtns %0, %d4\n fcvtps %1, %d4\n fcvtms %2, %d4\n fcvtzs %3, %d4"
                   : "=r"(n), "=r"(p), "=r"(m), "=r"(z) : "w"(x));
  assert(n == near && p == up && m == down && z == trunc);
  __asm__ volatile("fcvtnu %w0, %d2\n fcvtpu %w1, %d2" : "=r"(nu), "=r"(pu) : "w"(x));
  assert(nu == (near > 0 ? near : 0) && pu == (up > 0 ? up : 0));
}

static void check_away(double x, int64_t s, uint64_t u) {
  int64_t si, truncated;
  uint64_t ui;
  __asm__ volatile("fcvtas %0, %d3\n fcvtau %1, %d3\n frinta d0, %d3\n fcvtzs %2, d0"
                   : "=r"(si), "=r"(ui), "=r"(truncated) : "w"(x) : "v0");
  assert(si == s && truncated == s && ui == u);
}

static void check_scalar(void) {
  const uint64_t src = 0x8000000000000001ULL;
  uint64_t low, high;
#define SCALAR(op, expected) \
  __asm__ volatile("fmov d1, %2\n movi v0.16b, #255\n " op "\n fmov %0, d0\n fmov %1, v0.d[1]" \
                   : "=r"(low), "=r"(high) : "r"(src) : "v0", "v1"); \
  assert(low == (expected) && high == 0)
  SCALAR("sshr d0, d1, #64", UINT64_MAX);
  SCALAR("sshr d0, d1, #1", 0xc000000000000000ULL);
  SCALAR("ushr d0, d1, #64", 0);
  SCALAR("ushr d0, d1, #63", 1);
  SCALAR("shl d0, d1, #3", 8);
  SCALAR("add d0, d1, d1", 2);
  SCALAR("sub d0, d1, d0", src + 1);
#undef SCALAR
}

int main(void) {
  check_scalar();
  check_away(0x1.fffffffffffffp-2, 0, 0);
  check_away(0.5, 1, 1);
  check_away(-0.5, -1, 0);
  check_away(2.5, 3, 3);
  check_away(-2.5, -3, 0);
  check_away(0x1.0000000000001p52, 4503599627370497LL, 4503599627370497ULL);
  check_away(INFINITY, INT64_MAX, UINT64_MAX);
  check_away(-INFINITY, INT64_MIN, 0);
  check_away(NAN, 0, 0);
  check_round(2.5, 2, 3, 2, 2);
  check_round(3.5, 4, 4, 3, 3);
  check_round(-2.5, -2, -2, -3, -2);
  check_round(-3.5, -4, -3, -4, -3);
  check_round(NAN, 0, 0, 0, 0);
  check_double(0.875, 0, 0, 0);
  check_double(-13.75, 0, 0, -13);
  check_double(123.875, 123, 123, 123);
  check_double(0x1p32, 1ULL << 32, UINT32_MAX, 1LL << 32);
  check_double(0x1.fffffffffffffp63, UINT64_MAX - 2047, UINT32_MAX, INT64_MAX);
  check_double(0x1p64, UINT64_MAX, UINT32_MAX, INT64_MAX);
  check_double(INFINITY, UINT64_MAX, UINT32_MAX, INT64_MAX);
  check_double(-INFINITY, 0, 0, INT64_MIN);
  check_double(NAN, 0, 0, 0);
  check_float(-0.0f, 0, 0, 0);
  check_float(-27.5f, 0, 0, -27);
  check_float(53.5f, 53, 53, 53);
  check_float(0x1p31f, 1ULL << 31, 1U << 31, INT32_MAX);
  check_float(0x1p63f, 1ULL << 63, UINT32_MAX, INT32_MAX);
  check_float(-INFINITY, 0, 0, INT32_MIN);
  check_float(INFINITY, UINT64_MAX, UINT32_MAX, INT32_MAX);
  check_float(-NAN, 0, 0, 0);

  const uint64_t src = 0xfedcba9876543210ULL;
  uint64_t low, high;
#define LOAD_CHECK(reg, expected) \
  __asm__ volatile("movi v0.16b, #255\n ldr " reg "0, [%2]\n fmov %0, d0\n fmov %1, v0.d[1]" \
                   : "=r"(low), "=r"(high) : "r"(&src) : "memory", "v0"); \
  assert(low == (expected) && high == 0)
  LOAD_CHECK("b", 0x10);
  LOAD_CHECK("h", 0x3210);
  LOAD_CHECK("s", 0x76543210);
  LOAD_CHECK("d", src);
#undef LOAD_CHECK
  __asm__ volatile("mvni v0.2s, #0x12, msl #8\n fmov v0.d[1], %2\n fmov %0, d0\n fmov %1, v0.d[1]"
                   : "=r"(low), "=r"(high) : "r"(src) : "v0");
  assert(low == 0xffffed00ffffed00ULL && high == src);
  __asm__ volatile("movi v0.4s, #0x34, msl #16\n fmov %0, d0\n fmov %1, v0.d[1]"
                   : "=r"(low), "=r"(high) : : "v0");
  assert(low == 0x0034ffff0034ffffULL && high == low);
  puts("arm64 scalar conversion and vector checks passed");
  return 0;
}
