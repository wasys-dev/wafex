// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

static double (*volatile operations64[])(double, double) = {
  fmaximum_mag, fminimum_mag, fmaximum_mag_num, fminimum_mag_num,
};
static float (*volatile operations32[])(float, float) = {
  fmaximum_magf, fminimum_magf, fmaximum_mag_numf, fminimum_mag_numf,
};

enum encoding {
  POS_ZERO, NEG_ZERO, POS_TINY, NEG_TINY, POS_TINY_NEXT, NEG_TINY_NEXT,
  POS_ONE, NEG_ONE, POS_TWO, NEG_TWO, POS_INF, NEG_INF, POS_QUIET,
  NEG_QUIET, NEG_SIGNALING, POS_SIGNALING, POS_QUIET_FROM_SIGNALING,
};
enum { DENORMAL = 2, DAZ = 0x40 };
static const uint64_t bits64[] = {
  0, 0x8000000000000000ULL, 1, 0x8000000000000001ULL, 2, 0x8000000000000002ULL,
  0x3ff0000000000000ULL, 0xbff0000000000000ULL, 0x4000000000000000ULL, 0xc000000000000000ULL,
  0x7ff0000000000000ULL, 0xfff0000000000000ULL, 0x7ff856789abcdef0ULL,
  0xfff8123456789abcULL, 0xfff0123456789abcULL, 0x7ff0123456789abdULL, 0x7ff8123456789abdULL,
};
static const uint32_t bits32[] = {
  0, 0x80000000U, 1, 0x80000001U, 2, 0x80000002U,
  0x3f800000U, 0xbf800000U, 0x40000000U, 0xc0000000U,
  0x7f800000U, 0xff800000U, 0x7fc56789U, 0xffc12345U, 0xff812345U, 0x7f812346U, 0x7fc12346U,
};
union number64 { uint64_t bits; double value; };
union number32 { uint32_t bits; float value; };

static uint32_t read_mxcsr(void) {
  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  return mxcsr;
}

static void write_mxcsr(uint32_t mxcsr) {
  __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr) : "memory");
}

static int check(unsigned op, enum encoding left, enum encoding right, enum encoding expected,
                 uint32_t mxcsr, uint32_t flags) {
  const union number64 left64 = { .bits = bits64[left] }, right64 = { .bits = bits64[right] };
  const union number32 left32 = { .bits = bits32[left] }, right32 = { .bits = bits32[right] };
  write_mxcsr(mxcsr);
  errno = E2BIG;
  const union number64 result64 = { .value = operations64[op](left64.value, right64.value) };
  if (result64.bits != bits64[expected] || read_mxcsr() != (mxcsr | flags) || errno != E2BIG) {
    return 0;
  }
  write_mxcsr(mxcsr);
  errno = E2BIG;
  const union number32 result32 = { .value = operations32[op](left32.value, right32.value) };
  return result32.bits == bits32[expected] && read_mxcsr() == (mxcsr | flags) && errno == E2BIG;
}

int main(void) {
  static const struct {
    enum encoding left, right, maximum, minimum, daz_maximum, daz_minimum;
    uint32_t flags;
  } ordered[] = {
    {NEG_TWO, NEG_ONE, NEG_TWO, NEG_ONE, NEG_TWO, NEG_ONE, 0},
    {POS_ONE, NEG_TWO, NEG_TWO, POS_ONE, NEG_TWO, POS_ONE, 0},
    {NEG_ONE, POS_TWO, POS_TWO, NEG_ONE, POS_TWO, NEG_ONE, 0},
    {POS_ONE, NEG_ONE, POS_ONE, NEG_ONE, POS_ONE, NEG_ONE, 0},
    {NEG_ONE, POS_ONE, POS_ONE, NEG_ONE, POS_ONE, NEG_ONE, 0},
    {NEG_INF, POS_INF, POS_INF, NEG_INF, POS_INF, NEG_INF, 0},
    {POS_ZERO, NEG_ZERO, POS_ZERO, NEG_ZERO, POS_ZERO, NEG_ZERO, 0},
    {NEG_ZERO, POS_ZERO, POS_ZERO, NEG_ZERO, POS_ZERO, NEG_ZERO, 0},
    {NEG_TINY, NEG_TINY_NEXT, NEG_TINY_NEXT, NEG_TINY, NEG_TINY, NEG_TINY, DENORMAL},
    {NEG_TINY_NEXT, NEG_TINY, NEG_TINY_NEXT, NEG_TINY, NEG_TINY_NEXT, NEG_TINY_NEXT, DENORMAL},
    {NEG_TINY_NEXT, POS_TINY, NEG_TINY_NEXT, POS_TINY, POS_TINY, NEG_TINY_NEXT, DENORMAL},
    {POS_TINY_NEXT, NEG_TINY, POS_TINY_NEXT, NEG_TINY, POS_TINY_NEXT, NEG_TINY, DENORMAL},
    {NEG_ZERO, POS_TINY, POS_TINY, NEG_ZERO, POS_TINY, NEG_ZERO, DENORMAL},
    {NEG_TINY, NEG_ZERO, NEG_TINY, NEG_ZERO, NEG_TINY, NEG_TINY, DENORMAL},
  };
  static const struct {
    enum encoding left, right, propagated, preferred;
    uint32_t flags, preferred_flags;
  } unordered[] = {
    {NEG_QUIET, POS_QUIET, NEG_QUIET, NEG_QUIET, 0, 0},
    {POS_QUIET, NEG_SIGNALING, POS_QUIET, POS_QUIET, FE_INVALID, FE_INVALID},
    {NEG_SIGNALING, POS_QUIET, NEG_QUIET, NEG_QUIET, FE_INVALID, FE_INVALID},
    {POS_SIGNALING, NEG_SIGNALING, POS_QUIET_FROM_SIGNALING, POS_QUIET_FROM_SIGNALING, FE_INVALID, FE_INVALID},
    {NEG_QUIET, NEG_ONE, NEG_QUIET, NEG_ONE, 0, 0},
    {NEG_ONE, NEG_SIGNALING, NEG_QUIET, NEG_ONE, FE_INVALID, FE_INVALID},
    {NEG_QUIET, NEG_TINY, NEG_QUIET, NEG_TINY, 0, DENORMAL},
    {NEG_TINY, NEG_SIGNALING, NEG_QUIET, NEG_TINY, FE_INVALID, FE_INVALID | DENORMAL},
  };

  const uint32_t saved = read_mxcsr();
  const uint32_t base = (saved & ~0x7fu) | 0x1f80u | FE_DIVBYZERO | FE_INEXACT;
  for (unsigned daz = 0; daz < 2; ++daz) {
    const uint32_t mxcsr = base | (daz ? DAZ : 0);
    const uint32_t flags_mask = daz ? ~(uint32_t)DENORMAL : UINT32_MAX;
    for (unsigned op = 0; op < 4; ++op) {
      for (unsigned i = 0; i < sizeof(ordered) / sizeof(ordered[0]); ++i) {
        const enum encoding maximum = daz ? ordered[i].daz_maximum : ordered[i].maximum;
        const enum encoding minimum = daz ? ordered[i].daz_minimum : ordered[i].minimum;
        if (!check(op, ordered[i].left, ordered[i].right, op & 1 ? minimum : maximum,
                   mxcsr, ordered[i].flags & flags_mask)) {
          fprintf(stderr, "magnitude extrema ordered case %u op %u DAZ %u\n", i, op, daz);
          return 1;
        }
      }
      for (unsigned i = 0; i < sizeof(unordered) / sizeof(unordered[0]); ++i) {
        const enum encoding expected = op >= 2 ? unordered[i].preferred : unordered[i].propagated;
        const uint32_t flags = op >= 2 ? unordered[i].preferred_flags : unordered[i].flags;
        if (!check(op, unordered[i].left, unordered[i].right, expected, mxcsr, flags & flags_mask)) {
          fprintf(stderr, "magnitude extrema NaN case %u op %u DAZ %u\n", i, op, daz);
          return 2;
        }
      }
    }
  }
  write_mxcsr(saved);
  puts("LIBM_MAGNITUDE_EXTREMA_THUNK_OK");
  return 7;
}
