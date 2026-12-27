// SPDX-License-Identifier: MIT
// Standalone SIMD + CPUID/RDTSCP/POPCNT verification fixture for ExternalMM.
// Compile: musl-gcc -static -O2 -mssse3 -msse4.1 -mpopcnt test/simd-externalmm-fixture.c -o simd-fixture
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint64_t fnv_step(uint64_t h, uint64_t v) {
  h ^= v;
  return h * 1099511628211ULL;
}

static void run_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t out[4]) {
  __asm__ volatile("cpuid"
                   : "=a"(out[0]), "=b"(out[1]), "=c"(out[2]), "=d"(out[3])
                   : "a"(leaf), "c"(subleaf));
}

static uint64_t run_rdtsc(void) {
  uint32_t lo = 0, hi = 0;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | lo;
}

static uint64_t run_popcnt64(uint64_t x) {
  uint64_t r = 0;
  __asm__ volatile("popcnt %1, %0" : "=r"(r) : "r"(x));
  return r;
}

static uint64_t run_lzcnt64(uint64_t x) {
  uint64_t r = 0;
  __asm__ volatile("lzcnt %1, %0" : "=r"(r) : "r"(x));
  return r;
}

static uint64_t run_tzcnt64(uint64_t x) {
  uint64_t r = 0;
  __asm__ volatile("tzcnt %1, %0" : "=r"(r) : "r"(x));
  return r;
}

static uint64_t run_bmi_mix(uint64_t a, uint64_t b) {
  uint64_t r = 0;
  __asm__ volatile("andn %2, %1, %0" : "=r"(r) : "r"(a), "r"(b));
  uint64_t p = 0, q = 0;
  __asm__ volatile("pdep %2, %1, %0" : "=r"(p) : "r"(a), "r"(b));
  __asm__ volatile("pext %2, %1, %0" : "=r"(q) : "r"(a), "r"(b));
  return r ^ p ^ q;
}

static uint64_t run_movbe64(uint64_t x) {
  uint64_t mem = 0, out = 0;
  __asm__ volatile("movbe %1, %0" : "=m"(mem) : "r"(x) : "memory");
  __asm__ volatile("movbe %1, %0" : "=r"(out) : "m"(mem) : "memory");
  return out;
}

typedef uint8_t u8x16 __attribute__((vector_size(16)));
typedef int32_t i32x4 __attribute__((vector_size(16)));
typedef float f32x4 __attribute__((vector_size(16)));

static void run_pshufb(const uint8_t a[16], const uint8_t b[16], uint8_t out[16]) {
  u8x16 va, vb;
  memcpy(&va, a, 16);
  memcpy(&vb, b, 16);
  __asm__ volatile("pshufb %1, %0" : "+x"(va) : "x"(vb));
  memcpy(out, &va, 16);
}

static void run_palignr(const uint8_t a[16], const uint8_t b[16], uint8_t out[16]) {
  u8x16 va, vb;
  memcpy(&va, a, 16);
  memcpy(&vb, b, 16);
  __asm__ volatile("palignr $5, %1, %0" : "+x"(va) : "x"(vb));
  memcpy(out, &va, 16);
}

static void run_pmulld(const int32_t a[4], const int32_t b[4], int32_t out[4]) {
  i32x4 va, vb;
  memcpy(&va, a, 16);
  memcpy(&vb, b, 16);
  __asm__ volatile("pmulld %1, %0" : "+x"(va) : "x"(vb));
  memcpy(out, &va, 16);
}

static void run_roundps_floor(const float a[4], float out[4]) {
  f32x4 va, vr;
  memcpy(&va, a, 16);
  __asm__ volatile("roundps $1, %1, %0" : "=x"(vr) : "x"(va));
  memcpy(out, &vr, 16);
}

static void run_blendvps(const float a[4], const float b[4], const uint32_t mask[4], float out[4]) {
  f32x4 va, vb, vm;
  memcpy(&va, a, 16);
  memcpy(&vb, b, 16);
  memcpy(&vm, mask, 16);
  __asm__ volatile("movaps %2, %%xmm0\n\t"
                   "blendvps %%xmm0, %1, %0\n\t"
                   : "+x"(va)
                   : "x"(vb), "m"(vm)
                   : "xmm0");
  memcpy(out, &va, 16);
}

static int run_ptest_zero(const uint8_t a[16], const uint8_t b[16]) {
  u8x16 va, vb;
  uint8_t zf = 0;
  memcpy(&va, a, 16);
  memcpy(&vb, b, 16);
  __asm__ volatile("ptest %2, %1\n\t"
                   "sete %0\n\t"
                   : "=r"(zf)
                   : "x"(va), "x"(vb)
                   : "cc");
  return (int)zf;
}

static uint64_t hash16(uint64_t h, const void* p) {
  uint64_t lo = 0, hi = 0;
  memcpy(&lo, p, 8);
  memcpy(&hi, (const uint8_t*)p + 8, 8);
  return fnv_step(fnv_step(h, lo), hi);
}

int main(void) {
  uint64_t digest = 14695981039346656037ULL;

  // 1. CPUID sanity (must not advertise AVX-512; must be non-zero vendor)
  uint32_t l0[4], l1[4], l7[4];
  run_cpuid(0, 0, l0);
  run_cpuid(1, 0, l1);
  run_cpuid(7, 0, l7);
  printf("cpuid_ok=%u\n", (l0[0] >= 1 && (l7[1] & (1u << 16)) == 0) ? 1u : 0u);

  // 2. RDTSC monotonicity
  uint64_t t1 = run_rdtsc();
  uint64_t t2 = run_rdtsc();
  printf("rdtsc_mono=%u\n", (t2 >= t1) ? 1u : 0u);

  // 3. SSSE3 pshufb & palignr
  const uint8_t src_a[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  const uint8_t src_b[16] = {15, 0x80, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0};
  uint8_t out_b[16];
  uint64_t d_ssse3 = 14695981039346656037ULL;
  run_pshufb(src_a, src_b, out_b);
  d_ssse3 = hash16(d_ssse3, out_b);
  run_palignr(src_a, src_b, out_b);
  d_ssse3 = hash16(d_ssse3, out_b);
  digest = fnv_step(digest, d_ssse3);
  printf("ssse3=%016llx\n", (unsigned long long)d_ssse3);

  // 4. SSE4.1 pmulld, roundps, blendvps, ptest
  const int32_t ia[4] = {-7, 13, 100001, -30001};
  const int32_t ib[4] = {11, -19, 25003, 17};
  int32_t iout[4];
  const float fa[4] = {-1.25f, 2.75f, 3.0f, -0.1f};
  const float fb[4] = {10.0f, 20.0f, 30.0f, 40.0f};
  const uint32_t fmask[4] = {0x80000000u, 0u, 0x80000000u, 0u};
  float fout[4];
  uint64_t d_sse41 = 14695981039346656037ULL;
  run_pmulld(ia, ib, iout);
  d_sse41 = hash16(d_sse41, iout);
  run_roundps_floor(fa, fout);
  d_sse41 = hash16(d_sse41, fout);
  run_blendvps(fa, fb, fmask, fout);
  d_sse41 = hash16(d_sse41, fout);
  const uint8_t zmask[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  int pt1 = run_ptest_zero(src_a, zmask);
  int pt2 = run_ptest_zero(src_a, src_a);
  d_sse41 = fnv_step(d_sse41, (uint64_t)((pt1 << 1) | pt2));
  digest = fnv_step(digest, d_sse41);
  printf("sse41=%016llx\n", (unsigned long long)d_sse41);

  // 5. POPCNT / LZCNT / BMI1 / BMI2 / MOVBE
  uint64_t d_pop = 14695981039346656037ULL;
  const uint64_t pvals[] = {0ULL, 1ULL, 0xffffffffffffffffULL, 0x0123456789abcdefULL, 0xa5a5a5a55a5a5a5aULL};
  for (size_t i = 0; i < sizeof(pvals) / sizeof(pvals[0]); ++i) {
    d_pop = fnv_step(d_pop, run_popcnt64(pvals[i]));
  }
  digest = fnv_step(digest, d_pop);
  printf("popcnt=%016llx\n", (unsigned long long)d_pop);

  uint64_t d_bmi = 14695981039346656037ULL;
  for (size_t i = 0; i < sizeof(pvals) / sizeof(pvals[0]); ++i) {
    d_bmi = fnv_step(d_bmi, run_lzcnt64(pvals[i]));
    d_bmi = fnv_step(d_bmi, run_tzcnt64(pvals[i]));
    d_bmi = fnv_step(d_bmi, run_bmi_mix(pvals[i], 0x0f0f0f0f0f0f0f0fULL));
  }
  uint64_t mb = run_movbe64(0x0123456789abcdefULL);
  d_bmi = fnv_step(d_bmi, mb);
  digest = fnv_step(digest, d_bmi);
  printf("bmi_movbe=%016llx\n", (unsigned long long)d_bmi);
  printf("digest=%016llx\n", (unsigned long long)digest);
  return 0;
}
