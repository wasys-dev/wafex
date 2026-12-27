// SPDX-License-Identifier: MIT
// FP/SIMD edge-case parity fixture targeting SSE4.1/4.2, BMI1/BMI2, libm,
// IEEE-754 special values, and MXCSR rounding modes under ExternalMM.
// Compile: gcc -static -O2 -frounding-math -msse4.2 -mpopcnt -mbmi -mbmi2 test/fp-blender-edge-fixture.c -lm -o fp-blender-edge-fixture

#define _GNU_SOURCE
#include <fenv.h>
#include <float.h>
#include <immintrin.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint64_t f64_bits(double v) {
  uint64_t u = 0;
  memcpy(&u, &v, sizeof(u));
  return u;
}

static uint32_t f32_bits(float v) {
  uint32_t u = 0;
  memcpy(&u, &v, sizeof(u));
  return u;
}

static double bits_f64(uint64_t u) {
  double v = 0.0;
  memcpy(&v, &u, sizeof(v));
  return v;
}

static float bits_f32(uint32_t u) {
  float v = 0.0f;
  memcpy(&v, &u, sizeof(v));
  return v;
}

static uint64_t fnv64(uint64_t h, uint64_t v) {
  h ^= v;
  return h * 1099511628211ULL;
}

static __m128 hide_m128(__m128 v) {
  __asm__ volatile("" : "+x"(v));
  return v;
}

static __m128d hide_m128d(__m128d v) {
  __asm__ volatile("" : "+x"(v));
  return v;
}

static __m128i hide_m128i(__m128i v) {
  __asm__ volatile("" : "+x"(v));
  return v;
}

static uint64_t test_sse41(void) {
  uint64_t h = 14695981039346656037ULL;

  // roundss / roundsd across all 4 rounding modes
  const float rvals_f[] = {0.0f, -0.0f, 0.5f, -0.5f, 1.5f, -1.5f, 2.5f, -2.5f, 3.25f, -3.75f,
                           bits_f32(0x7f800000u), bits_f32(0xff800000u), bits_f32(0x00000001u)};
  for (size_t i = 0; i < sizeof(rvals_f) / sizeof(rvals_f[0]); ++i) {
    __m128 x = _mm_set_ss(rvals_f[i]);
    __m128 r0 = _mm_round_ss(x, x, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    __m128 r1 = _mm_round_ss(x, x, _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC);
    __m128 r2 = _mm_round_ss(x, x, _MM_FROUND_TO_POS_INF | _MM_FROUND_NO_EXC);
    __m128 r3 = _mm_round_ss(x, x, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
    h = fnv64(h, f32_bits(_mm_cvtss_f32(r0)));
    h = fnv64(h, f32_bits(_mm_cvtss_f32(r1)));
    h = fnv64(h, f32_bits(_mm_cvtss_f32(r2)));
    h = fnv64(h, f32_bits(_mm_cvtss_f32(r3)));
  }

  const double rvals_d[] = {0.0, -0.0, 0.5, -0.5, 1.5, -1.5, 2.5, -2.5, 1234567890.75, -1234567890.25,
                            bits_f64(0x7ff0000000000000ULL), bits_f64(0xfff0000000000000ULL),
                            bits_f64(0x0000000000000001ULL)};
  for (size_t i = 0; i < sizeof(rvals_d) / sizeof(rvals_d[0]); ++i) {
    __m128d x = _mm_set_sd(rvals_d[i]);
    __m128d r0 = _mm_round_sd(x, x, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    __m128d r1 = _mm_round_sd(x, x, _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC);
    __m128d r2 = _mm_round_sd(x, x, _MM_FROUND_TO_POS_INF | _MM_FROUND_NO_EXC);
    __m128d r3 = _mm_round_sd(x, x, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
    h = fnv64(h, f64_bits(_mm_cvtsd_f64(r0)));
    h = fnv64(h, f64_bits(_mm_cvtsd_f64(r1)));
    h = fnv64(h, f64_bits(_mm_cvtsd_f64(r2)));
    h = fnv64(h, f64_bits(_mm_cvtsd_f64(r3)));
  }

  // dpps / dppd
  __m128 a = hide_m128(_mm_setr_ps(1.5f, -2.25f, 3.75f, 0.5f));
  __m128 b = hide_m128(_mm_setr_ps(-4.0f, 2.0f, 1.25f, -8.5f));
  __m128 dp0 = _mm_dp_ps(a, b, 0xff);
  __m128 dp1 = _mm_dp_ps(a, b, 0x71);
  __m128 dp2 = _mm_dp_ps(a, b, 0x95);
  uint32_t dpbuf[4];
  _mm_storeu_ps((float*)dpbuf, dp0);
  for (int i = 0; i < 4; ++i) h = fnv64(h, dpbuf[i]);
  _mm_storeu_ps((float*)dpbuf, dp1);
  for (int i = 0; i < 4; ++i) h = fnv64(h, dpbuf[i]);
  _mm_storeu_ps((float*)dpbuf, dp2);
  for (int i = 0; i < 4; ++i) h = fnv64(h, dpbuf[i]);

  __m128d ad = hide_m128d(_mm_setr_pd(1.25, -3.5));
  __m128d bd = hide_m128d(_mm_setr_pd(2.0, 4.75));
  __m128d dpd0 = _mm_dp_pd(ad, bd, 0x33);
  __m128d dpd1 = _mm_dp_pd(ad, bd, 0x12);
  __m128d dpd2 = _mm_dp_pd(ad, bd, 0x21);
  uint64_t dpdbuf[2];
  _mm_storeu_pd((double*)dpdbuf, dpd0);
  h = fnv64(h, dpdbuf[0]); h = fnv64(h, dpdbuf[1]);
  _mm_storeu_pd((double*)dpdbuf, dpd1);
  h = fnv64(h, dpdbuf[0]); h = fnv64(h, dpdbuf[1]);
  _mm_storeu_pd((double*)dpdbuf, dpd2);
  h = fnv64(h, dpdbuf[0]); h = fnv64(h, dpdbuf[1]);

  // blendvps / blendvpd / pblendvb (including -0.0 sign-bit selection)
  __m128 mf = hide_m128(_mm_setr_ps(0.0f, -0.0f, -1.0f, 1.0f));
  __m128 bvps = _mm_blendv_ps(a, b, mf);
  _mm_storeu_ps((float*)dpbuf, bvps);
  for (int i = 0; i < 4; ++i) h = fnv64(h, dpbuf[i]);

  __m128d md = hide_m128d(_mm_setr_pd(-0.0, 0.0));
  __m128d bvpd = _mm_blendv_pd(ad, bd, md);
  _mm_storeu_pd((double*)dpdbuf, bvpd);
  h = fnv64(h, dpdbuf[0]); h = fnv64(h, dpdbuf[1]);

  __m128i bi0 = hide_m128i(_mm_setr_epi32(0x11223344, 0x55667788, (int)0x99aabbccu, (int)0xddeeff00u));
  __m128i bi1 = hide_m128i(_mm_setr_epi32((int)0xf0e1d2c3u, (int)0xb4a59687u, 0x78695a4b, 0x3c2d1e0f));
  __m128i bm = hide_m128i(_mm_setr_epi8((char)0x80, 0x7f, (char)0xff, 0x00, (char)0x81, 0x01, 0x40, (char)0xc0,
                             0x00, (char)0x80, 0x55, (char)0xaa, 0x0f, (char)0xf0, (char)0xfe, 0x02));
  __m128i pbv = _mm_blendv_epi8(bi0, bi1, bm);
  uint64_t ibuf[2];
  _mm_storeu_si128((__m128i*)ibuf, pbv);
  h = fnv64(h, ibuf[0]); h = fnv64(h, ibuf[1]);

  // pmulld / phaddd (signed overflow wraparound & INT32_MIN)
  __m128i ma = hide_m128i(_mm_setr_epi32(0x7fffffff, (int)0x80000000u, -123456, 65537));
  __m128i mb = hide_m128i(_mm_setr_epi32(3, -1, 78910, 65539));
  __m128i pm = _mm_mullo_epi32(ma, mb);
  _mm_storeu_si128((__m128i*)ibuf, pm);
  h = fnv64(h, ibuf[0]); h = fnv64(h, ibuf[1]);

  __m128i ph = _mm_hadd_epi32(ma, mb);
  _mm_storeu_si128((__m128i*)ibuf, ph);
  h = fnv64(h, ibuf[0]); h = fnv64(h, ibuf[1]);

  return h;
}

static uint64_t test_sse42(void) {
  uint64_t h = 14695981039346656037ULL;

  // crc32 (8, 32, 64 bit)
  uint32_t c8 = 0xffffffffu;
  const char msg[] = "Blender Cycles SSE4.2 CRC32 parity check!";
  for (size_t i = 0; i < sizeof(msg) - 1; ++i) {
    c8 = _mm_crc32_u8(c8, (uint8_t)msg[i]);
  }
  uint32_t c32 = 0x12345678u;
  c32 = _mm_crc32_u32(c32, 0xdeadbeefu);
  c32 = _mm_crc32_u32(c32, 0x00000000u);
  c32 = _mm_crc32_u32(c32, 0xffffffffu);
  uint64_t c64 = 0xfedcba9876543210ULL;
  c64 = _mm_crc32_u64(c64, 0x0123456789abcdefULL);
  c64 = _mm_crc32_u64(c64, 0xffffffffffffffffULL);
  c64 = _mm_crc32_u64(c64, 0ULL);
  h = fnv64(h, c8);
  h = fnv64(h, c32);
  h = fnv64(h, c64);

  // pcmpistri across modes
  __m128i needle = _mm_loadu_si128((const __m128i*)"aeiou\0\0\0\0\0\0\0\0\0\0\0");
  __m128i hay = _mm_loadu_si128((const __m128i*)"bcdfg_hjk_ou!\0\0\0");
  __m128i ranges = _mm_loadu_si128((const __m128i*)"azAZ09\0\0\0\0\0\0\0\0\0\0");
  __m128i eq_src = _mm_loadu_si128((const __m128i*)"abcXYZ123!\0\0\0\0\0\0");
  __m128i eq_pat = _mm_loadu_si128((const __m128i*)"abcX0Z123!\0\0\0\0\0\0");
  __m128i sub = _mm_loadu_si128((const __m128i*)"XYZ\0\0\0\0\0\0\0\0\0\0\0\0\0");

  int i_any = _mm_cmpistri(needle, hay, _SIDD_UBYTE_OPS | _SIDD_CMP_EQUAL_ANY | _SIDD_LEAST_SIGNIFICANT);
  int i_rng = _mm_cmpistri(ranges, hay, _SIDD_UBYTE_OPS | _SIDD_CMP_RANGES | _SIDD_NEGATIVE_POLARITY);
  int i_each = _mm_cmpistri(eq_src, eq_pat, _SIDD_UBYTE_OPS | _SIDD_CMP_EQUAL_EACH | _SIDD_NEGATIVE_POLARITY);
  int i_ord = _mm_cmpistri(sub, eq_src, _SIDD_UBYTE_OPS | _SIDD_CMP_EQUAL_ORDERED);
  int i_any_msb = _mm_cmpistri(needle, hay, _SIDD_UBYTE_OPS | _SIDD_CMP_EQUAL_ANY | _SIDD_MOST_SIGNIFICANT);
  int f_c = _mm_cmpistrc(needle, hay, _SIDD_UBYTE_OPS | _SIDD_CMP_EQUAL_ANY);
  int f_z = _mm_cmpistrz(needle, hay, _SIDD_UBYTE_OPS | _SIDD_CMP_EQUAL_ANY);
  int f_s = _mm_cmpistrs(needle, hay, _SIDD_UBYTE_OPS | _SIDD_CMP_EQUAL_ANY);
  int f_o = _mm_cmpistro(eq_src, eq_pat, _SIDD_UBYTE_OPS | _SIDD_CMP_EQUAL_EACH);

  h = fnv64(h, (uint32_t)i_any);
  h = fnv64(h, (uint32_t)i_rng);
  h = fnv64(h, (uint32_t)i_each);
  h = fnv64(h, (uint32_t)i_ord);
  h = fnv64(h, (uint32_t)i_any_msb);
  h = fnv64(h, (uint32_t)((f_c << 3) | (f_z << 2) | (f_s << 1) | f_o));

  // pcmpgtq
  __m128i q0 = hide_m128i(_mm_set_epi64x(42, INT64_MIN));
  __m128i q1 = hide_m128i(_mm_set_epi64x(-42, INT64_MAX));
  __m128i qcmp = _mm_cmpgt_epi64(q0, q1);
  uint64_t qbuf[2];
  _mm_storeu_si128((__m128i*)qbuf, qcmp);
  h = fnv64(h, qbuf[0]);
  h = fnv64(h, qbuf[1]);

  return h;
}

static uint64_t test_bmi(void) {
  uint64_t h = 14695981039346656037ULL;
  const uint64_t vals[] = {0ULL, 1ULL, 0x8000000000000000ULL, 0x0000000000010000ULL,
                           0xaaaaaaaaaaaaaaaaULL, 0x5555555555555555ULL, 0xffffffffffffffffULL,
                           0x0123456789abcdefULL};
  const uint32_t idxs[] = {0u, 1u, 7u, 31u, 32u, 63u, 64u, 127u};

  for (size_t i = 0; i < sizeof(vals) / sizeof(vals[0]); ++i) {
    uint64_t x = vals[i];
    uint64_t tz = 0, lz = 0, pc = 0;
    __asm__ volatile("tzcnt %1, %0" : "=r"(tz) : "r"(x));
    __asm__ volatile("lzcnt %1, %0" : "=r"(lz) : "r"(x));
    __asm__ volatile("popcnt %1, %0" : "=r"(pc) : "r"(x));
    h = fnv64(h, tz);
    h = fnv64(h, lz);
    h = fnv64(h, pc);

    for (size_t j = 0; j < sizeof(idxs) / sizeof(idxs[0]); ++j) {
      uint64_t idx = idxs[j];
      uint64_t bz = 0;
      __asm__ volatile("bzhi %2, %1, %0" : "=r"(bz) : "r"(x), "r"(idx));
      h = fnv64(h, bz);
    }

    uint64_t mask = vals[(i + 3) % (sizeof(vals) / sizeof(vals[0]))];
    uint64_t pe = 0, pd = 0;
    __asm__ volatile("pext %2, %1, %0" : "=r"(pe) : "r"(x), "r"(mask));
    __asm__ volatile("pdep %2, %1, %0" : "=r"(pd) : "r"(x), "r"(mask));
    h = fnv64(h, pe);
    h = fnv64(h, pd);

    uint64_t lo = 0, hi = 0;
    __asm__ volatile("mulx %3, %0, %1" : "=r"(lo), "=r"(hi) : "d"(x), "r"(mask));
    h = fnv64(h, lo);
    h = fnv64(h, hi);

    uint64_t r0 = 0, r1 = 0, r17 = 0, r63 = 0;
    __asm__ volatile("rorx $0, %1, %0" : "=r"(r0) : "r"(x));
    __asm__ volatile("rorx $1, %1, %0" : "=r"(r1) : "r"(x));
    __asm__ volatile("rorx $17, %1, %0" : "=r"(r17) : "r"(x));
    __asm__ volatile("rorx $63, %1, %0" : "=r"(r63) : "r"(x));
    h = fnv64(h, r0);
    h = fnv64(h, r1);
    h = fnv64(h, r17);
    h = fnv64(h, r63);
  }
  return h;
}

static uint64_t test_libm(void) {
  uint64_t h = 14695981039346656037ULL;
  volatile double angles[] = {0.0, -0.0, 0.5, -0.75, 1.0, 1.5707963267948966, 3.141592653589793,
                              -2.5, 10.0, 1e-10, 1e-308, bits_f64(0x0000000000000001ULL)};
  for (size_t i = 0; i < sizeof(angles) / sizeof(angles[0]); ++i) {
    double s = 0.0, c = 0.0;
    sincos(angles[i], &s, &c);
    h = fnv64(h, f64_bits(s));
    h = fnv64(h, f64_bits(c));
    h = fnv64(h, f64_bits(exp2(angles[i])));
    h = fnv64(h, f64_bits(cbrt(angles[i])));
  }

  volatile double pbase[] = {0.0, -0.0, 2.0, 3.5, 0.5, -2.0, INFINITY, -INFINITY};
  volatile double pexp[] = {0.0, 3.0, -2.0, 0.5, 10.0, 3.0, -1.0, 2.0};
  for (size_t i = 0; i < sizeof(pbase) / sizeof(pbase[0]); ++i) {
    double v = pow(pbase[i], pexp[i]);
    if (isnan(v)) {
      h = fnv64(h, 0x7ff8000000000000ULL);
    } else {
      h = fnv64(h, f64_bits(v));
    }
    double l = log2(fabs(pbase[i]));
    h = fnv64(h, isnan(l) ? 0x7ff8000000000000ULL : f64_bits(l));
    double at = atan2(pbase[i], pexp[i]);
    h = fnv64(h, isnan(at) ? 0x7ff8000000000000ULL : f64_bits(at));
    double rm = remainder(pbase[i], pexp[i]);
    h = fnv64(h, isnan(rm) ? 0x7ff8000000000000ULL : f64_bits(rm));
  }

  // Explicit NaN / Inf / subnormal / signed-zero checks
  volatile double nanv = NAN;
  volatile double pinf = INFINITY;
  volatile double ninf = -INFINITY;
  volatile double pzero = 0.0;
  volatile double nzero = -0.0;
  volatile double subn = DBL_TRUE_MIN;
  h = fnv64(h, (uint64_t)(isnan(nanv) ? 1 : 0));
  h = fnv64(h, (uint64_t)(isinf(pinf) && pinf > 0 ? 1 : 0));
  h = fnv64(h, (uint64_t)(isinf(ninf) && ninf < 0 ? 1 : 0));
  h = fnv64(h, (uint64_t)(signbit(pzero) == 0 && signbit(nzero) != 0 ? 1 : 0));
  h = fnv64(h, f64_bits(subn * 2.0));
  h = fnv64(h, f64_bits(subn / 2.0));

  return h;
}

static uint64_t test_mxcsr_rounding(void) {
  uint64_t h = 14695981039346656037ULL;
  const int modes[4] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
  volatile double one = 1.0;
  volatile double tiny = 1e-16;
  volatile double three = 3.0;
  volatile double two = 2.0;
  volatile double half_even = 2.5;
  volatile double neg_half_even = -2.5;

  for (int i = 0; i < 4; ++i) {
    int rc = fesetround(modes[i]);
    int got = fegetround();
    uint32_t csr_rc = (_mm_getcsr() >> 13) & 3u;
    h = fnv64(h, (uint64_t)((rc == 0) ? 1 : 0));
    h = fnv64(h, (uint64_t)(got == modes[i] ? 1 : 0));
    h = fnv64(h, (uint64_t)csr_rc);
    h = fnv64(h, f64_bits(one + tiny));
    h = fnv64(h, f64_bits(one - tiny));
    h = fnv64(h, f64_bits(one / three));
    h = fnv64(h, f64_bits(-one / three));
    h = fnv64(h, f64_bits(sqrt(two)));
    h = fnv64(h, f64_bits(rint(half_even)));
    h = fnv64(h, f64_bits(rint(neg_half_even)));
  }
  fesetround(FE_TONEAREST);
  return h;
}

int main(void) {
  uint64_t h_sse41 = test_sse41();
  uint64_t h_sse42 = test_sse42();
  uint64_t h_bmi = test_bmi();
  uint64_t h_libm = test_libm();
  uint64_t h_mxcsr = test_mxcsr_rounding();
  printf("SSE41=0x%016llx\n", (unsigned long long)h_sse41);
  printf("SSE42=0x%016llx\n", (unsigned long long)h_sse42);
  printf("BMI=0x%016llx\n", (unsigned long long)h_bmi);
  printf("LIBM=0x%016llx\n", (unsigned long long)h_libm);
  printf("MXCSR=0x%016llx\n", (unsigned long long)h_mxcsr);
  printf("FP_BLENDER_EDGE_PASS\n");
  return 0;
}
