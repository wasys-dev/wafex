// SPDX-License-Identifier: MIT
// AVX2 guest reference for the immediate shift boundary cases supported by
// native x86 instructions. The independent IR probe also covers 8-bit and
// 64-bit arithmetic-right lane behavior.
#include <immintrin.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint16_t ArithmeticRight16(uint16_t Value, unsigned Shift) {
  if (Shift >= 16) Shift = 15;
  if (Shift == 0) return Value;
  uint16_t Result = (uint16_t)(Value >> Shift);
  if ((Value & UINT16_C(0x8000)) != 0) Result |= (uint16_t)(UINT16_MAX << (16 - Shift));
  return Result;
}

static uint32_t ArithmeticRight32(uint32_t Value, unsigned Shift) {
  if (Shift >= 32) Shift = 31;
  if (Shift == 0) return Value;
  uint32_t Result = Value >> Shift;
  if ((Value & UINT32_C(0x80000000)) != 0) Result |= UINT32_MAX << (32 - Shift);
  return Result;
}

int main(void) {
  _Alignas(32) uint8_t Input[32];
  for (uint32_t Index = 0; Index < 32; ++Index) Input[Index] = (uint8_t)(0x91 + Index * 67);
  const __m256i Vector = _mm256_load_si256((const __m256i*)Input);

  _Alignas(32) uint16_t Actual16[16];
  _Alignas(32) uint32_t Actual32[8];
  _Alignas(32) uint64_t Actual64[4];
  _Alignas(32) uint16_t Expected16[16];
  _Alignas(32) uint32_t Expected32[8];
  _Alignas(32) uint64_t Expected64[4];

  _mm256_store_si256((__m256i*)Actual16, _mm256_slli_epi16(Vector, 16));
  memset(Expected16, 0, sizeof(Expected16));
  if (memcmp(Actual16, Expected16, sizeof(Actual16)) != 0) return 11;

  _mm256_store_si256((__m256i*)Actual32, _mm256_slli_epi32(Vector, 1));
  for (uint32_t Lane = 0; Lane < 8; ++Lane) {
    uint32_t Value;
    memcpy(&Value, Input + Lane * sizeof(Value), sizeof(Value));
    Expected32[Lane] = Value << 1;
  }
  if (memcmp(Actual32, Expected32, sizeof(Actual32)) != 0) return 12;

  _mm256_store_si256((__m256i*)Actual32, _mm256_srli_epi32(Vector, 32));
  memset(Expected32, 0, sizeof(Expected32));
  if (memcmp(Actual32, Expected32, sizeof(Actual32)) != 0) return 13;

  _mm256_store_si256((__m256i*)Actual64, _mm256_srli_epi64(Vector, 255));
  memset(Expected64, 0, sizeof(Expected64));
  if (memcmp(Actual64, Expected64, sizeof(Actual64)) != 0) return 14;

  _mm256_store_si256((__m256i*)Actual16, _mm256_srai_epi16(Vector, 16));
  for (uint32_t Lane = 0; Lane < 16; ++Lane) {
    uint16_t Value;
    memcpy(&Value, Input + Lane * sizeof(Value), sizeof(Value));
    Expected16[Lane] = (Value & UINT16_C(0x8000)) != 0 ? UINT16_MAX : 0;
  }
  if (memcmp(Actual16, Expected16, sizeof(Actual16)) != 0) return 15;

  _mm256_store_si256((__m256i*)Actual16, _mm256_srai_epi16(Vector, 1));
  for (uint32_t Lane = 0; Lane < 16; ++Lane) {
    uint16_t Value;
    memcpy(&Value, Input + Lane * sizeof(Value), sizeof(Value));
    Expected16[Lane] = ArithmeticRight16(Value, 1);
  }
  if (memcmp(Actual16, Expected16, sizeof(Actual16)) != 0) return 16;

  _mm256_store_si256((__m256i*)Actual32, _mm256_srai_epi32(Vector, 32));
  for (uint32_t Lane = 0; Lane < 8; ++Lane) {
    uint32_t Value;
    memcpy(&Value, Input + Lane * sizeof(Value), sizeof(Value));
    Expected32[Lane] = ArithmeticRight32(Value, 32);
  }
  if (memcmp(Actual32, Expected32, sizeof(Actual32)) != 0) return 17;

  puts("VECTOR_SHIFT_IMMEDIATE_I256_OK");
  return 7;
}
