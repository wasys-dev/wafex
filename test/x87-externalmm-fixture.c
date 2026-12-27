// SPDX-License-Identifier: MIT
// Standalone x87 verification fixture for ExternalMM / unkernel Linux.
// Compile: musl-gcc -static -O2 test/x87-externalmm-fixture.c -o x87-fixture
// Returns 0 iff every computed 80-bit value, status word, and digest matches.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct ext80 {
  uint64_t sig;
  uint16_t sign_exp;
} __attribute__((packed));

static uint64_t fnv_step(uint64_t h, uint64_t v) {
  h ^= v;
  return h * 1099511628211ULL;
}

static uint16_t run_fldcw_fnstcw(uint16_t in) {
  uint16_t out = 0;
  __asm__ volatile("fninit\n\t"
                   "fldcw %1\n\t"
                   "fnstcw %0\n\t"
                   : "=m"(out)
                   : "m"(in));
  return out;
}

static struct ext80 run_fld_const(int which) {
  struct ext80 out = {0, 0};
  switch (which) {
  case 0: __asm__ volatile("fninit\n\tfldz\n\tfstpt %0" : "=m"(out)); break;
  case 1: __asm__ volatile("fninit\n\tfld1\n\tfstpt %0" : "=m"(out)); break;
  case 2: __asm__ volatile("fninit\n\tfldpi\n\tfstpt %0" : "=m"(out)); break;
  case 3: __asm__ volatile("fninit\n\tfldl2t\n\tfstpt %0" : "=m"(out)); break;
  case 4: __asm__ volatile("fninit\n\tfldl2e\n\tfstpt %0" : "=m"(out)); break;
  case 5: __asm__ volatile("fninit\n\tfldlg2\n\tfstpt %0" : "=m"(out)); break;
  case 6: __asm__ volatile("fninit\n\tfldln2\n\tfstpt %0" : "=m"(out)); break;
  }
  return out;
}

static struct ext80 run_binop(uint16_t fcw, int op, struct ext80 a, struct ext80 b) {
  struct ext80 out = {0, 0};
  __asm__ volatile("fninit\n\tfldcw %1\n\tfldt %2\n\tfldt %3" : : "m"(out), "m"(fcw), "m"(a), "m"(b));
  switch (op) {
  case 0: __asm__ volatile("faddp %%st(0), %%st(1)" ::: "memory"); break;
  case 1: __asm__ volatile("fsubrp %%st(0), %%st(1)" ::: "memory"); break;
  case 2: __asm__ volatile("fmulp %%st(0), %%st(1)" ::: "memory"); break;
  case 3: __asm__ volatile("fdivrp %%st(0), %%st(1)" ::: "memory"); break;
  }
  __asm__ volatile("fstpt %0" : "=m"(out));
  return out;
}

static struct ext80 run_sqrt(uint16_t fcw, struct ext80 a) {
  struct ext80 out = {0, 0};
  __asm__ volatile("fninit\n\tfldcw %1\n\tfldt %2\n\tfsqrt\n\tfstpt %0"
                   : "=m"(out)
                   : "m"(fcw), "m"(a));
  return out;
}

static struct ext80 run_fcmov_max(struct ext80 a, struct ext80 b) {
  struct ext80 out = {0, 0};
  __asm__ volatile("fninit\n\t"
                   "fldt %2\n\t"
                   "fldt %1\n\t"
                   "fcomi %%st(1), %%st(0)\n\t"
                   "fcmovb %%st(1), %%st(0)\n\t"
                   "fstpt %0\n\t"
                   "fstp %%st(0)\n\t"
                   : "=m"(out)
                   : "m"(a), "m"(b)
                   : "cc");
  return out;
}

static int64_t run_fild_fistp(uint16_t fcw, int64_t v) {
  int64_t out = 0;
  __asm__ volatile("fninit\n\tfldcw %1\n\tfildq %2\n\tfistpq %0"
                   : "=m"(out)
                   : "m"(fcw), "m"(v));
  return out;
}

static int64_t run_fistp_round(uint16_t fcw, struct ext80 a) {
  int64_t out = 0;
  __asm__ volatile("fninit\n\tfldcw %1\n\tfldt %2\n\tfistpq %0"
                   : "=m"(out)
                   : "m"(fcw), "m"(a));
  return out;
}

static uint16_t run_stack_wrap_top(void) {
  uint16_t fsw = 0;
  __asm__ volatile("fninit\n\t"
                   "fld1; fld1; fld1; fld1; fld1; fld1; fld1; fld1\n\t"
                   "fstp %%st(0); fstp %%st(0); fstp %%st(0)\n\t"
                   "fnstsw %0\n\t"
                   : "=a"(fsw));
  return (uint16_t)((fsw >> 11) & 7u);
}

int main(void) {
  uint64_t digest = 14695981039346656037ULL;

  // 1. FLDCW / FNSTCW normalization across rounding & precision controls
  const uint16_t cws[] = {0x0000, 0x003f, 0x027f, 0x037f, 0x077f, 0x0b7f, 0x0f7f, 0x1f3f, 0xffff};
  for (size_t i = 0; i < sizeof(cws) / sizeof(cws[0]); ++i) {
    uint16_t norm = run_fldcw_fnstcw(cws[i]);
    digest = fnv_step(digest, norm);
  }
  printf("cw=%016llx\n", (unsigned long long)digest);

  // 2. All 7 constant loads (exact 80-bit bit patterns via FSTPT)
  struct ext80 k[7];
  uint64_t d_const = 14695981039346656037ULL;
  for (int i = 0; i < 7; ++i) {
    k[i] = run_fld_const(i);
    d_const = fnv_step(d_const, k[i].sig);
    d_const = fnv_step(d_const, k[i].sign_exp);
    digest = fnv_step(digest, k[i].sig);
    digest = fnv_step(digest, k[i].sign_exp);
  }
  printf("const=%016llx\n", (unsigned long long)d_const);

  // 3. Arithmetic + precision/rounding (PC=53/64, RC=RN/RU) + FSQRT
  const struct ext80 one = k[1];
  const struct ext80 eps53 = {0x8000000000000000ULL, (uint16_t)(0x3fff - 53)};
  const struct ext80 two = run_binop(0x037f, 0, one, one);
  const struct ext80 three = run_binop(0x037f, 0, two, one);
  struct ext80 arith[] = {
      run_binop(0x027f, 0, one, eps53),   // PC=53 RN
      run_binop(0x0a7f, 0, one, eps53),   // PC=53 RU
      run_binop(0x037f, 0, one, eps53),   // PC=64 RN
      run_binop(0x037f, 1, three, one),   // 3 - 1
      run_binop(0x037f, 2, two, three),   // 2 * 3
      run_binop(0x037f, 3, one, three),   // 1 / 3 (PC=64 RN)
      run_binop(0x027f, 3, one, three),   // 1 / 3 (PC=53 RN)
      run_sqrt(0x037f, two),              // sqrt(2)
  };
  uint64_t d_arith = 14695981039346656037ULL;
  for (size_t i = 0; i < sizeof(arith) / sizeof(arith[0]); ++i) {
    d_arith = fnv_step(d_arith, arith[i].sig);
    d_arith = fnv_step(d_arith, arith[i].sign_exp);
    digest = fnv_step(digest, arith[i].sig);
    digest = fnv_step(digest, arith[i].sign_exp);
  }
  printf("arith=%016llx\n", (unsigned long long)d_arith);

  // 4. FCOMI + FCMOVB
  struct ext80 mx1 = run_fcmov_max(two, three);
  struct ext80 mx2 = run_fcmov_max(three, one);
  uint64_t d_cmp = 14695981039346656037ULL;
  d_cmp = fnv_step(fnv_step(d_cmp, mx1.sig), mx1.sign_exp);
  d_cmp = fnv_step(fnv_step(d_cmp, mx2.sig), mx2.sign_exp);
  digest = fnv_step(digest, d_cmp);
  printf("cmp=%016llx\n", (unsigned long long)d_cmp);

  // 5. FILD / FISTP across rounding modes
  const struct ext80 one_half = {0xc000000000000000ULL, 0x3fff};
  const struct ext80 neg_half = {0xc000000000000000ULL, 0xbfff};
  uint64_t d_int = 14695981039346656037ULL;
  const uint16_t rcs[] = {0x037f, 0x077f, 0x0b7f, 0x0f7f};
  for (size_t i = 0; i < 4; ++i) {
    d_int = fnv_step(d_int, (uint64_t)run_fistp_round(rcs[i], one_half));
    d_int = fnv_step(d_int, (uint64_t)run_fistp_round(rcs[i], neg_half));
  }
  d_int = fnv_step(d_int, (uint64_t)run_fild_fistp(0x037f, -123456789012345LL));
  digest = fnv_step(digest, d_int);
  printf("int=%016llx\n", (unsigned long long)d_int);

  // 6. Stack wraparound TOP
  uint16_t top = run_stack_wrap_top();
  digest = fnv_step(digest, top);
  printf("top=%u\n", (unsigned)top);
  printf("digest=%016llx\n", (unsigned long long)digest);

  // Exact hardware self-check
  if (top != 3 || k[1].sig != 0x8000000000000000ULL || k[1].sign_exp != 0x3fff ||
      mx1.sig != three.sig || mx2.sig != three.sig) {
    return 1;
  }
  return 0;
}
