// SPDX-License-Identifier: MIT
#include <stdint.h>
#include <stdio.h>

int main(void) {
  const uint8_t Source8[1] = {0xd3};
  const uint16_t Source16[1] = {0xa17e};
  const uint32_t Source32[1] = {0x89abcdef};
  const uint64_t Source64[1] = {0x0123456789abcdefULL};
  const uint8_t Source128[16] = {
    0x31, 0x42, 0x53, 0x64, 0x75, 0x86, 0x97, 0xa8,
    0xb9, 0xca, 0xdb, 0xec, 0xfd, 0x0e, 0x1f, 0x20,
  };
  _Alignas(32) uint8_t Result8[32] = {0};
  _Alignas(32) uint8_t Result16[32] = {0};
  _Alignas(32) uint8_t Result32[32] = {0};
  _Alignas(32) uint8_t Result64[32] = {0};
  _Alignas(32) uint8_t Result128[32] = {0};

  __asm__ volatile(
    "vpbroadcastb (%[src8]), %%ymm0\n\t"
    "vmovdqu %%ymm0, (%[dst8])\n\t"
    "vpbroadcastw (%[src16]), %%ymm1\n\t"
    "vmovdqu %%ymm1, (%[dst16])\n\t"
    "vpbroadcastd (%[src32]), %%ymm2\n\t"
    "vmovdqu %%ymm2, (%[dst32])\n\t"
    "vpbroadcastq (%[src64]), %%ymm3\n\t"
    "vmovdqu %%ymm3, (%[dst64])\n\t"
    "vbroadcasti128 (%[src128]), %%ymm4\n\t"
    "vmovdqu %%ymm4, (%[dst128])\n\t"
    :
    : [src8] "r"(Source8), [dst8] "r"(Result8),
      [src16] "r"(Source16), [dst16] "r"(Result16),
      [src32] "r"(Source32), [dst32] "r"(Result32),
      [src64] "r"(Source64), [dst64] "r"(Result64),
      [src128] "r"(Source128), [dst128] "r"(Result128)
    : "ymm0", "ymm1", "ymm2", "ymm3", "ymm4", "memory");

  for (unsigned Index = 0; Index < 32; ++Index) {
    if (Result8[Index] != ((const uint8_t*)Source8)[Index % 1] ||
        Result16[Index] != ((const uint8_t*)Source16)[Index % 2] ||
        Result32[Index] != ((const uint8_t*)Source32)[Index % 4] ||
        Result64[Index] != ((const uint8_t*)Source64)[Index % 8] ||
        Result128[Index] != Source128[Index % 16]) {
      fprintf(stderr, "VBROADCAST_FAIL index=%u\n", Index);
      return 1;
    }
  }

  puts("VBROADCAST_OK");
  return 7;
}
