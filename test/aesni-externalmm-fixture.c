// SPDX-License-Identifier: MIT
// Standalone AES-NI execution parity fixture for ExternalMM.
// Compile: gcc -static -O2 -maes -msse4.1 test/aesni-externalmm-fixture.c -o aesni-externalmm-fixture
#include <stdint.h>
#include <stdio.h>
#include <wmmintrin.h>

static __m128i hide_m128i(__m128i v) {
  __asm__ volatile("" : "+x"(v));
  return v;
}

static uint64_t fnv64(uint64_t h, uint64_t v) {
  h ^= v;
  return h * 1099511628211ULL;
}

static uint64_t hash_m128i(uint64_t h, __m128i v) {
  uint64_t out[2] = {0, 0};
  _mm_storeu_si128((__m128i*)out, v);
  h = fnv64(h, out[0]);
  h = fnv64(h, out[1]);
  return h;
}

int main(void) {
  __m128i state = hide_m128i(_mm_setr_epi32(0x3243f6a8, (int)0x885a308du, 0x313198a2, (int)0xe0370734u));
  __m128i rkey = hide_m128i(_mm_setr_epi32(0x2b7e1516, 0x28aed2a6, (int)0xabf71588u, 0x09cf4f3c));

  uint64_t h = 14695981039346656037ULL;
  // aeskeygenassist
  __m128i kg0 = _mm_aeskeygenassist_si128(rkey, 0x01);
  __m128i kg1 = _mm_aeskeygenassist_si128(kg0, 0x02);
  __m128i kg2 = _mm_aeskeygenassist_si128(kg1, 0x1b);
  h = hash_m128i(h, kg0);
  h = hash_m128i(h, kg1);
  h = hash_m128i(h, kg2);

  // aesenc / aesenclast
  __m128i enc1 = _mm_aesenc_si128(state, rkey);
  __m128i enc2 = _mm_aesenc_si128(enc1, kg0);
  __m128i encl = _mm_aesenclast_si128(enc2, kg1);
  h = hash_m128i(h, enc1);
  h = hash_m128i(h, enc2);
  h = hash_m128i(h, encl);

  // aesimc
  __m128i imc0 = _mm_aesimc_si128(kg0);
  __m128i imc1 = _mm_aesimc_si128(kg1);
  h = hash_m128i(h, imc0);
  h = hash_m128i(h, imc1);

  // aesdec / aesdeclast
  __m128i dec1 = _mm_aesdec_si128(encl, imc0);
  __m128i dec2 = _mm_aesdec_si128(dec1, imc1);
  __m128i decl = _mm_aesdeclast_si128(dec2, rkey);
  h = hash_m128i(h, dec1);
  h = hash_m128i(h, dec2);
  h = hash_m128i(h, decl);

  printf("AESNI=0x%016llx\n", (unsigned long long)h);
  printf("AESNI_PASS\n");
  return 0;
}
