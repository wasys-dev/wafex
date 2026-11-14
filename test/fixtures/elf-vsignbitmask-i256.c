// SPDX-License-Identifier: MIT
// AVX2 guest fixture for a normal FEX ELF path when the selected CPU profile
// exposes AVX2. The independent WasmIRProbe covers all lane widths directly.
#include <immintrin.h>
#include <stdint.h>
#include <stdio.h>

int main(void) {
  _Alignas(32) int8_t Bytes[32];
  const uint32_t ExpectedBytes = UINT32_C(0xA5C39E61);
  for (uint32_t Lane = 0; Lane < 32; ++Lane) {
    Bytes[Lane] = ((ExpectedBytes >> Lane) & 1) != 0 ? INT8_MIN : INT8_MAX;
  }

  _Alignas(32) uint32_t Dwords[8];
  const uint32_t ExpectedDwords = UINT32_C(0x6d);
  for (uint32_t Lane = 0; Lane < 8; ++Lane) {
    Dwords[Lane] = ((ExpectedDwords >> Lane) & 1) != 0 ? UINT32_C(0x80000000) : 1;
  }

  _Alignas(32) uint64_t Qwords[4];
  const uint32_t ExpectedQwords = UINT32_C(0x9);
  for (uint32_t Lane = 0; Lane < 4; ++Lane) {
    Qwords[Lane] = ((ExpectedQwords >> Lane) & 1) != 0 ? UINT64_C(0x8000000000000000) : 1;
  }

  const __m256i ByteVector = _mm256_load_si256((const __m256i*)Bytes);
  const __m256i DwordVector = _mm256_load_si256((const __m256i*)Dwords);
  const __m256i QwordVector = _mm256_load_si256((const __m256i*)Qwords);
  const uint32_t ActualBytes = (uint32_t)_mm256_movemask_epi8(ByteVector);
  const uint32_t ActualDwords = (uint32_t)_mm256_movemask_ps(_mm256_castsi256_ps(DwordVector));
  const uint32_t ActualQwords = (uint32_t)_mm256_movemask_pd(_mm256_castsi256_pd(QwordVector));
  if (ActualBytes != ExpectedBytes || ActualDwords != ExpectedDwords || ActualQwords != ExpectedQwords) {
    return 19;
  }

  puts("VSIGNBITMASK_I256_OK");
  return 7;
}
