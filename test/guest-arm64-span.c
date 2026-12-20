// SPDX-License-Identifier: MIT
// Compile with aarch64-linux-gnu-gcc -static -O2 and run under wafex.
// Two stores followed by consecutive stack loads can be lowered as a span.
// The shift/subtract pair in between must update x0 on both generated paths.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

static __attribute__((noinline)) uint64_t index_of(uint64_t bytes, uint64_t *slots) {
  register uint64_t result __asm__("x0") = bytes;
  __asm__ volatile(
      "sub sp, sp, #64\n"
      "stp xzr, xzr, [sp]\n"
      "stp xzr, xzr, [sp, #16]\n"
      "stp xzr, xzr, [sp, #32]\n"
      "mov x9, %1\n"
      "mov x10, %0\n"
      "mov %0, #99\n"
      "b 1f\n"
      "1: stp x9, x10, [x9]\n"
      "asr %0, x10, #3\n"
      "sub %0, %0, #1\n"
      "ldp x11, x12, [sp]\n"
      "ldp x13, x14, [sp, #16]\n"
      "ldp x15, x16, [sp, #32]\n"
      "add sp, sp, #64\n"
      : "+r"(result) : "r"(slots) : "memory", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16");
  return result;
}

int main(void) {
  uint64_t slots[2];
  for (unsigned i = 1; i <= 128; ++i) {
    uint64_t result = index_of(i * 8, slots);
    assert(slots[0] == (uintptr_t)slots && slots[1] == i * 8);
    assert(result == i - 1);
  }
  puts("arm64 span checks passed");
}
