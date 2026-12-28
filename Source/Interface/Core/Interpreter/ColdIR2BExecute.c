// SPDX-License-Identifier: MIT
#include "ColdIR2BExecute.h"
#include "../Runtime/SnapshotFrame.h"

static uint16_t read_u16_le(const uint8_t *p) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  uint16_t v;
  __builtin_memcpy(&v, p, 2u);
  return v;
#else
  return (uint16_t)(((uint16_t)p[0]) | ((uint16_t)p[1] << 8));
#endif
}

static uint32_t read_u32_le(const uint8_t *p) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  uint32_t v;
  __builtin_memcpy(&v, p, 4u);
  return v;
#else
  return ((uint32_t)p[0]) |
         ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
#endif
}

static uint64_t read_u64_le(const uint8_t *p) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  uint64_t v;
  __builtin_memcpy(&v, p, 8u);
  return v;
#else
  return ((uint64_t)p[0]) |
         ((uint64_t)p[1] << 8) |
         ((uint64_t)p[2] << 16) |
         ((uint64_t)p[3] << 24) |
         ((uint64_t)p[4] << 32) |
         ((uint64_t)p[5] << 40) |
         ((uint64_t)p[6] << 48) |
         ((uint64_t)p[7] << 56);
#endif
}

static void write_u32_le(uint8_t *p, uint32_t v) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  __builtin_memcpy(p, &v, 4u);
#else
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
#endif
}

static void write_u64_le(uint8_t *p, uint64_t v) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  __builtin_memcpy(p, &v, 8u);
#else
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
  p[4] = (uint8_t)((v >> 32) & 0xffu);
  p[5] = (uint8_t)((v >> 40) & 0xffu);
  p[6] = (uint8_t)((v >> 48) & 0xffu);
  p[7] = (uint8_t)((v >> 56) & 0xffu);
#endif
}

static int fail3(WafexColdIR2BResult *out, uint32_t status) {
  if (out) {
    out->status = status;
    out->completed_insns = 0u;
    out->next_rip = 0u;
    out->taken = 0u;
    out->committed_store = 0u;
  }
  return 0;
}

static int is_canonical_rip(uint64_t rip) {
  return rip < (1ULL << 47);
}

static int is_valid_mem_width(uint8_t w) {
  return w == 1u || w == 2u || w == 4u || w == 8u;
}

static int udivmod128by64(uint64_t hi, uint64_t lo, uint64_t d,
                          uint64_t *out_q, uint64_t *out_r) {
  if (d == 0u || hi >= d) return 0;
  uint64_t rem = hi;
  uint64_t quot = 0u;
  for (int i = 63; i >= 0; --i) {
    const uint64_t msb = rem >> 63u;
    rem = (rem << 1u) | ((lo >> (uint32_t)i) & 1ULL);
    if (msb != 0u || rem >= d) {
      rem -= d;
      quot |= (1ULL << (uint32_t)i);
    }
  }
  *out_q = quot;
  *out_r = rem;
  return 1;
}

/* Signed 128-bit / 64-bit truncating division matching x86-64 IDIVQ (returns 0 on #DE). */
static int sdivmod128by64(uint64_t hi, uint64_t lo, uint64_t d,
                          uint64_t *out_q, uint64_t *out_r) {
  if (d == 0u) return 0;
  const int neg_n = (hi >> 63u) != 0u;
  const int neg_d = (d >> 63u) != 0u;
  uint64_t alo = lo, ahi = hi;
  if (neg_n) {
    alo = ~lo + 1ULL;
    ahi = ~hi + ((alo == 0ULL) ? 1ULL : 0ULL);
  }
  const uint64_t ad = neg_d ? (~d + 1ULL) : d;
  uint64_t q = 0u, r = 0u;
  if (!udivmod128by64(ahi, alo, ad, &q, &r)) return 0;
  if (!(neg_n ^ neg_d)) {
    if (q > UINT64_C(0x7fffffffffffffff)) return 0;
    *out_q = q;
  } else {
    if (q > UINT64_C(0x8000000000000000)) return 0;
    *out_q = ~q + 1ULL;
  }
  *out_r = neg_n ? (~r + 1ULL) : r;
  return 1;
}

#if defined(__GNUC__) || defined(__clang__)
#define WAFEX_CIR_NOINLINE __attribute__((noinline))
#define WAFEX_CIR_INLINE static inline
#else
#define WAFEX_CIR_NOINLINE
#define WAFEX_CIR_INLINE static
#endif

static uint64_t width_mask(uint8_t w) {
  static const uint64_t kMasks[9] = {
      0ULL, 0xffULL, 0xffffULL, 0ULL, 0xffffffffULL, 0ULL, 0ULL, 0ULL,
      0xffffffffffffffffULL};
  return (w <= 8u) ? kMasks[w] : 0xffffffffffffffffULL;
}

static uint64_t sign_extend_val(uint64_t raw, uint8_t w) {
  if (w == 1u) return (uint64_t)(int64_t)(int8_t)(uint8_t)(raw & 0xffULL);
  if (w == 2u) return (uint64_t)(int64_t)(int16_t)(uint16_t)(raw & 0xffffULL);
  if (w == 4u) return (uint64_t)(int64_t)(int32_t)(uint32_t)(raw & 0xffffffffULL);
  return raw;
}

static uint32_t split_vec_mem_chunks(uint64_t ea, uint8_t width,
                                     uint64_t out_ea[16], uint8_t out_w[16],
                                     uint32_t out_off[16]) {
  if (!is_canonical_rip(ea) || width == 0u || width > 16u) return 0u;
  const uint64_t last = ea + (uint64_t)(width - 1u);
  if (last < ea || !is_canonical_rip(last)) return 0u;
  uint32_t n = 0u, off = 0u;
  while (off < (uint32_t)width) {
    const uint64_t cur = ea + off;
    const uint32_t rem = (uint32_t)width - off;
    const uint32_t page_rem = 4096u - (uint32_t)(cur & 4095ULL);
    const uint32_t q_rem = (off < 8u) ? (8u - off) : (16u - off);
    uint8_t cw = 8u;
    while (cw > 1u && ((uint32_t)cw > rem || (uint32_t)cw > page_rem || (uint32_t)cw > q_rem)) {
      cw = (uint8_t)(cw >> 1u);
    }
    if (n >= 16u) return 0u;
    out_ea[n] = cur;
    out_w[n] = cw;
    out_off[n] = off;
    ++n;
    off += cw;
  }
  return n;
}

static int is_canonical_same_page_ea(uint64_t ea, uint8_t width) {
  if (!is_canonical_rip(ea)) {
    return 0;
  }
  return (ea & 4095ULL) + (uint64_t)width <= 4096ULL;
}

static uint32_t popcount8(uint8_t x) {
  uint32_t n = 0u;
  while (x != 0u) {
    n += (uint32_t)(x & 1u);
    x = (uint8_t)(x >> 1);
  }
  return n;
}

static uint64_t swar_popcnt64(uint64_t x) {
  x -= (x >> 1) & UINT64_C(0x5555555555555555);
  x = (x & UINT64_C(0x3333333333333333)) + ((x >> 2) & UINT64_C(0x3333333333333333));
  x = (x + (x >> 4)) & UINT64_C(0x0f0f0f0f0f0f0f0f);
  return (x * UINT64_C(0x0101010101010101)) >> 56;
}

static uint32_t pf_from_raw(uint32_t pf_raw) {
  return popcount8((uint8_t)((pf_raw & 0xffu) ^ 1u)) & 1u;
}

static uint64_t umulh64(uint64_t a, uint64_t b) {
  const uint64_t a_lo = (uint64_t)(uint32_t)a;
  const uint64_t a_hi = a >> 32;
  const uint64_t b_lo = (uint64_t)(uint32_t)b;
  const uint64_t b_hi = b >> 32;
  const uint64_t p0 = a_lo * b_lo;
  const uint64_t p1 = a_lo * b_hi;
  const uint64_t p2 = a_hi * b_lo;
  const uint64_t p3 = a_hi * b_hi;
  const uint64_t mid = (p0 >> 32) + (uint64_t)(uint32_t)p1 + (uint64_t)(uint32_t)p2;
  return p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
}

static uint64_t mulh64(uint64_t a, uint64_t b) {
  uint64_t hi = umulh64(a, b);
  if ((a >> 63) != 0u) hi -= b;
  if ((b >> 63) != 0u) hi -= a;
  return hi;
}

static uint64_t arith_shr(uint64_t v, uint32_t cnt, uint32_t sign_bit, uint64_t mask) {
  if (cnt == 0u) {
    return v;
  }
  uint64_t r = v >> cnt;
  if (((v >> sign_bit) & 1u) != 0u) {
    const uint64_t fill = (mask << (sign_bit + 1u - cnt)) & mask;
    r |= fill;
  }
  return r;
}

static uint32_t sha_rotl32(uint32_t x, uint32_t n) {
  return (x << n) | (x >> (32u - n));
}

static uint32_t sha_rotr32(uint32_t x, uint32_t n) {
  return (x >> n) | (x << (32u - n));
}

static uint32_t sha256_sig0_w(uint32_t x) {
  return sha_rotr32(x, 7u) ^ sha_rotr32(x, 18u) ^ (x >> 3u);
}

static uint32_t sha256_sig1_w(uint32_t x) {
  return sha_rotr32(x, 17u) ^ sha_rotr32(x, 19u) ^ (x >> 10u);
}

static uint32_t sha256_big_sig0(uint32_t x) {
  return sha_rotr32(x, 2u) ^ sha_rotr32(x, 13u) ^ sha_rotr32(x, 22u);
}

static uint32_t sha256_big_sig1(uint32_t x) {
  return sha_rotr32(x, 6u) ^ sha_rotr32(x, 11u) ^ sha_rotr32(x, 25u);
}

static uint32_t sha256_ch(uint32_t x, uint32_t y, uint32_t z) {
  return ((y ^ z) & x) ^ z;
}

static uint32_t sha256_maj(uint32_t x, uint32_t y, uint32_t z) {
  return (x & y) | (x & z) | (y & z);
}

static uint8_t aes_xtime(uint8_t x) {
  return (uint8_t)((uint8_t)(x << 1u) ^ ((x & 0x80u) ? 0x1bu : 0x00u));
}

static uint8_t aes_sbox_lookup(uint8_t x) {
  static const uint8_t sbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
  };
  return sbox[x];
}

static uint8_t aes_inv_sbox_lookup(uint8_t x) {
  static const uint8_t inv[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d,
  };
  return inv[x];
}

static void aes_mix_columns(uint8_t s[16]) {
  for (uint32_t c = 0u; c < 4u; ++c) {
    uint8_t *col = s + c * 4u;
    const uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
    const uint8_t p = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
    col[0] = (uint8_t)(a0 ^ p ^ aes_xtime((uint8_t)(a0 ^ a1)));
    col[1] = (uint8_t)(a1 ^ p ^ aes_xtime((uint8_t)(a1 ^ a2)));
    col[2] = (uint8_t)(a2 ^ p ^ aes_xtime((uint8_t)(a2 ^ a3)));
    col[3] = (uint8_t)(a3 ^ p ^ aes_xtime((uint8_t)(a3 ^ a0)));
  }
}

static void aes_inv_mix_columns(uint8_t s[16]) {
  for (uint32_t c = 0u; c < 4u; ++c) {
    uint8_t *col = s + c * 4u;
    const uint8_t u = aes_xtime(aes_xtime((uint8_t)(col[0] ^ col[2])));
    const uint8_t v = aes_xtime(aes_xtime((uint8_t)(col[1] ^ col[3])));
    col[0] ^= u; col[1] ^= v; col[2] ^= u; col[3] ^= v;
  }
  aes_mix_columns(s);
}

static void aes_sub_shift_round(uint8_t out[16], const uint8_t in[16], int inv, int mix) {
  static const uint8_t sr[16]  = {0, 5, 10, 15, 4, 9, 14, 3, 8, 13, 2, 7, 12, 1, 6, 11};
  static const uint8_t isr[16] = {0, 13, 10, 7, 4, 1, 14, 11, 8, 5, 2, 15, 12, 9, 6, 3};
  for (uint32_t i = 0u; i < 16u; ++i) {
    out[i] = inv ? aes_inv_sbox_lookup(in[isr[i]]) : aes_sbox_lookup(in[sr[i]]);
  }
  if (mix) {
    if (inv) aes_inv_mix_columns(out);
    else aes_mix_columns(out);
  }
}

static uint32_t eval_jcc(uint8_t cond, uint32_t sf, uint32_t zf,
                         uint32_t cf, uint32_t of, uint32_t pf) {
  switch (cond) {
    case 0u:  return of;
    case 1u:  return of ^ 1u;
    case 2u:  return cf;
    case 3u:  return cf ^ 1u;
    case 4u:  return zf;
    case 5u:  return zf ^ 1u;
    case 6u:  return (cf | zf);
    case 7u:  return ((cf | zf) ^ 1u);
    case 8u:  return sf;
    case 9u:  return sf ^ 1u;
    case 10u: return pf;
    case 11u: return pf ^ 1u;
    case 12u: return sf ^ of;
    case 13u: return (sf ^ of) ^ 1u;
    case 14u: return zf | (sf ^ of);
    case 15u: return (zf ^ 1u) & ((sf ^ of) ^ 1u);
    default:  return 0u;
  }
}

enum {
  WAFEX_CIR_DF_NZCV = 0x01u,
  WAFEX_CIR_DF_PF = 0x02u,
  WAFEX_CIR_DF_AF = 0x04u,
  WAFEX_CIR_DF_DF = 0x08u,
};

typedef struct Cir3ShadowState {
  // Hot control & flag state grouped in the first cache line ahead of slots/store/vec.
  uint8_t orig_nzcv;
  uint8_t dirty_flags;
  uint8_t caspair_armed;
  uint8_t caspair_width;
  uint32_t pending_store_count;
  uint32_t sf;
  uint32_t zf;
  uint32_t cf;
  uint32_t of;
  uint32_t pf_raw;
  uint32_t af_raw;
  uint32_t vec_loaded_mask;
  uint32_t vec_dirty_mask;
  const uint8_t *entry_frame;
  uint64_t slots[WAFEX_CIR3_SLOT_COUNT];
  // Lazy scalar/atomic/store/vector state (initialized only on demand).
  uint64_t df_val;
  uint64_t store_ea[WAFEX_CIR3_MAX_STORES];
  uint64_t store_val[WAFEX_CIR3_MAX_STORES];
  uint64_t store_orig[WAFEX_CIR3_MAX_STORES];
  uint8_t store_width[WAFEX_CIR3_MAX_STORES];
  uint8_t store_orig_valid[WAFEX_CIR3_MAX_STORES];
  // Lazy 128-bit vector state: 0..15 = architectural XMM, 16..23 = internal temp scratch
  // (slots 16..23 are NEVER committed to SnapshotXmm; zero init/commit overhead on scalar blocks).
  uint64_t vec_lo[WAFEX_CIR3_VEC_SLOTS];
  uint64_t vec_hi[WAFEX_CIR3_VEC_SLOTS];
  uint64_t caspair_des_lo;
  uint64_t caspair_des_hi;
} Cir3ShadowState;

static uint32_t vec_ensure_loaded(Cir3ShadowState *st, uint8_t idx) {
  const uint32_t bit = 1u << idx;
  if ((st->vec_loaded_mask & bit) != 0u) {
    return (uint32_t)WAFEX_CIR3_OK;
  }
  if (idx >= 16u) {
    // Internal temp scratch slots (16..23) have no backing SnapshotXmm entry.
    return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
  }
  const uint8_t *xp = st->entry_frame + SnapshotXmm + (size_t)idx * 16u;
  st->vec_lo[idx] = read_u64_le(xp);
  st->vec_hi[idx] = read_u64_le(xp + 8u);
  st->vec_loaded_mask |= bit;
  return (uint32_t)WAFEX_CIR3_OK;
}

WAFEX_CIR_INLINE void init_shadow_state(Cir3ShadowState *st, const uint8_t *frame) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  __builtin_memcpy(st->slots, frame + SnapshotGpr, (size_t)WAFEX_CIR3_GPR_COUNT * 8u);
#else
  for (uint32_t i = 0; i < (uint32_t)WAFEX_CIR3_GPR_COUNT; ++i) {
    st->slots[i] = read_u64_le(frame + SnapshotGpr + (size_t)i * 8u);
  }
#endif
  // Note: validate_cir3_record() + CIR4 must-def guarantee every temp slot (>=16)
  // is defined before read, and store_* arrays are strictly bounded by pending_store_count.
  const uint8_t nzcv = frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET];
  st->orig_nzcv = nzcv;
  st->dirty_flags = 0u;
  st->caspair_armed = 0u;
  st->caspair_width = 0u;
  st->pending_store_count = 0u;
  st->sf = (uint32_t)((nzcv >> 7) & 1u);
  st->zf = (uint32_t)((nzcv >> 6) & 1u);
  st->cf = (uint32_t)(((nzcv >> 5) & 1u) ^ 1u);
  st->of = (uint32_t)((nzcv >> 4) & 1u);
  st->pf_raw = read_u32_le(frame + SnapshotParity);
  st->af_raw = read_u32_le(frame + SnapshotAux);
  st->vec_loaded_mask = 0u;
  st->vec_dirty_mask = 0u;
  st->entry_frame = frame;
  // Note: df_val, FS/GS bases, caspair_des_*, store_*, vec_* are lazy.
  // Note: store_* and vec_* arrays are strictly gated by pending_store_count / vec_*_mask.
}

WAFEX_CIR_NOINLINE static uint32_t validate_cir3_record_cold(
    uint8_t op, uint8_t width, uint8_t dst, uint8_t src, uint8_t src2,
    uint8_t fm, uint16_t reserved, uint64_t imm,
    uint64_t *io_local_def, uint64_t *io_upward_use,
    int enforce_inline_undef, uint32_t *io_seen_store,
    uint32_t *io_total_stores, uint32_t *io_needs_read,
    uint32_t *io_needs_write) {
  const int imm_mode = (fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) != 0;
  const int discard_dst = (fm & (uint8_t)WAFEX_CIR3_FM_DISCARD_DST) != 0;
  const int sign_ext = (fm & (uint8_t)WAFEX_CIR3_FM_SIGN_EXTEND) != 0;
  (void)reserved;
  (void)sign_ext;
  switch (op) {
    case WAFEX_CIR3_OP_LOAD_TLS: {
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if ((fm & ~0x21u) != 0u || (sign_ext && width == 8u)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      if (src != 0u || src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      *io_needs_read = 1u;
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_LOAD_SCALED: {
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if ((fm & ~0x21u) != 0u || (sign_ext && width == 8u)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      *io_needs_read = 1u;
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_STORE_SCALED: {
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if ((fm & ~0x01u) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << dst)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << dst);
      }
      if (io_seen_store) *io_seen_store = 1u;
      if (io_total_stores) *io_total_stores += 1u;
      *io_needs_write = 1u;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_CTZ: {
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_CLZ: {
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      // fm=0: CountLeadingZeroes (returns width*8 on 0); fm=0x02: FindMSB (returns 0 on 0).
      if (fm != 0u && fm != 0x02u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (src2 != 0u || imm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_BFI: {
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      // fm=0x01: BFI (src=base/Dest, src2=insert/Src, imm=bf_width|(lsb<<8)).
      if (fm != (uint8_t)WAFEX_CIR3_FM_IMM_MODE) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      if ((imm >> 16) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      const uint32_t bf_width = (uint32_t)(imm & 0xffu);
      const uint32_t lsb = (uint32_t)((imm >> 8) & 0xffu);
      if (bf_width + lsb > (uint32_t)width * 8u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_LOAD_NZCV: {
      if (width != 4u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (src != 0u || src2 != 0u || imm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_LOAD_PF:
    case WAFEX_CIR3_OP_LOAD_AF: {
      if (width != 1u && width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (src != 0u || src2 != 0u || imm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SHIFT_FLAGS: {
      const uint16_t rsv = reserved;
      const uint8_t pf_slot = (uint8_t)(rsv & 0xffu);
      const uint8_t res_slot = (uint8_t)((rsv >> 8) & 0xffu);
      if (width != 1u && width != 2u && width != 4u && width != 8u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      }
      if ((fm & 0x9cu) != 0u || (fm & 0x60u) == 0x60u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      if ((rsv & 0xc0c0u) != 0u || pf_slot >= (uint8_t)WAFEX_CIR3_SLOT_COUNT ||
          res_slot >= (uint8_t)WAFEX_CIR3_SLOT_COUNT) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
      }
      if ((imm_mode && src2 != 0u) || (!imm_mode && imm != 0u)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (!imm_mode && src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (pf_slot >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << pf_slot)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << pf_slot);
      }
      if (res_slot >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << res_slot)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << res_slot);
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_ATOMIC_RMW: {
      // FEX OP_ATOMICSWAP / OP_ATOMICFETCH{ADD,SUB,AND,OR,XOR,CLR,NEG}:
      // w=1|2|4|8, dst=old(zext), src=addr, src2/imm=val, fm=(kind<<4)|IMM(0x01), kind 0..7.
      const uint8_t kind = (uint8_t)(fm >> 4);
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (kind >= 8u || (fm & 0x0eu) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (kind == 7u && imm_mode) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (kind == 7u && src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (imm_mode && src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (!imm_mode && imm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (kind != 7u && !imm_mode && src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (io_seen_store) *io_seen_store = 1u;
      if (io_total_stores) *io_total_stores += 1u;
      *io_needs_read = 1u;
      *io_needs_write = 1u;
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_CAS: {
      // FEX OP_CAS: w=1|2|4|8, dst=old(zext), src=addr, src2/imm=desired, rsv=expected_slot(0..63), fm=IMM(0x01).
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if ((fm & ~0x01u) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (imm_mode && src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (!imm_mode && imm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      const uint8_t exp_slot = (uint8_t)(reserved & 0x3fu);
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (exp_slot >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << exp_slot)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << exp_slot);
      }
      if (!imm_mode && src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (io_seen_store) *io_seen_store = 1u;
      if (io_total_stores) *io_total_stores += 1u;
      *io_needs_read = 1u;
      *io_needs_write = 1u;
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_ROTATE_FLAGS: {
      // FEX OP_ROTATEFLAGS: w=1|2|4|8, dst=0, src=result, src2/imm=count,
      // fm bits: 0=IMM_MODE, 5=DIR_RIGHT (0=ROL, 1=ROR); bits 1..4,6..7=0.
      const uint64_t cnt_mask = (width == 8u) ? 63ULL : 31ULL;
      if (width != 1u && width != 2u && width != 4u && width != 8u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      }
      if ((fm & ~0x21u) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (imm_mode && (src2 != 0u || imm > cnt_mask)) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (!imm_mode && imm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (!imm_mode && src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_COND_SUB_NZCV:
    case WAFEX_CIR3_OP_COND_ADD_NZCV: {
      const uint8_t cond = (uint8_t)((fm >> 4) & 0x0fu);
      const uint16_t rsv = reserved;
      if (width != 1u && width != 2u && width != 4u && width != 8u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      }
      if ((fm & 0x0eu) != 0u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      if (cond == 10u || cond == 11u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_COND;
      }
      if ((rsv & ~0x000fu) != 0u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
      }
      if (dst != 0u || (imm_mode && src2 != 0u) || (!imm_mode && imm != 0u)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (!imm_mode && src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_STORE_NZCV: {
      if (width != 4u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u && fm != (uint8_t)WAFEX_CIR3_FM_IMM_MODE) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      if (dst != 0u || src2 != 0u || (imm_mode && (src != 0u || (imm >> 32) != 0u))) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (!imm_mode && src >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_MUL: {
      if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      // fm=0x00: low mul; fm=0x01: unsigned high (UMULH); fm=0x02: signed high (MULH).
      if (fm != 0x00u && fm != 0x01u && fm != 0x02u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      if (imm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_ROR: {
      if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0x00u && fm != (uint8_t)WAFEX_CIR3_FM_IMM_MODE) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      if (imm_mode && src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (!imm_mode && src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_REV:
    case WAFEX_CIR3_OP_BSWAP: {
      if (width != 2u && width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0x00u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (src2 != 0u || imm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SHIFT_NZCV: {
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      // fm bits: 0=IMM, 2=WRITE_PF, 4=DISCARD_DST, 6..5=kind (0=SHL,1=SHR,2=SAR; 3=reserved).
      if ((fm & 0x8au) != 0u || ((fm >> 5) & 0x03u) == 3u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      if (discard_dst && dst != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (imm_mode && src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (!imm_mode && src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (!discard_dst && dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SELECT_CC: {
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      // fm bits: 0=IMM_MODE (true arm=imm), 3..1=0, 7..4=cc (0..15).
      if ((fm & 0x0eu) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (imm_mode && src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (!imm_mode && src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_ADC_SBB: {
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      // fm bits: 0=IMM, 1=NZCV, 2=PF, 3=AF, 4=DISCARD_DST, 5=SUB_BORROW (0=ADC, 1=SBB).
      if ((fm & 0xc0u) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (discard_dst && dst != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (imm_mode && src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (!imm_mode && src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (!discard_dst && dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_BITTEST: {
      if (width != 2u && width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      // fm bits: 0=IMM, 4=DISCARD_DST, 6..5=kind (0=BT,1=BTS,2=BTR,3=BTC), 1,2,3,7=0.
      if ((fm & 0x8eu) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (discard_dst && dst != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (imm_mode && src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (!imm_mode && src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (!discard_dst && dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_MULH: {
      if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      // fm bits: 0=IMM_MODE, 5=SIGNED (0=UMULH, 1=SMULH), 1..4 & 6..7=0.
      if ((fm & 0xdeu) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (imm_mode && src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (!imm_mode && src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_BITCOUNT: {
      if (width != 2u && width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      // fm bits: 6..5=kind (0=POPCNT, 1=CTZ, 2=BSWAP; 3 rejected), 2=WRITE_ZF (POPCNT only).
      const uint32_t kind = (fm >> 5) & 0x03u;
      if ((fm & 0x9bu) != 0u || kind == 3u || (kind != 0u && (fm & 0x04u) != 0u)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      if (src2 != 0u || imm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_LOAD_CTX_FIELD: {
      // fm: 0=DF (w=8), 1=FSBase (w=8), 2=GSBase (w=8),
      //     3=MXCSR (w=4|8), 4=FCW (w=2|4|8), 5=AbridgedFTW (u8, w=1|2|4|8; ignores pad byte 1203).
      if (fm <= 2u) {
        if (width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      } else if (fm == 3u) {
        if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      } else if (fm == 4u) {
        if (width != 2u && width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      } else if (fm == 5u) {
        if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      } else {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      if (src != 0u || src2 != 0u || imm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_DIV_REM: {
      // fm bits: 0=IMM_MODE, 5=SIGNED (0=U, 1=S), 6=REM (0=DIV, 1=REM), 7=HAS_UPPER (U or S), 1..4=0.
      const int has_upper = (fm & 0x80u) != 0u;
      if ((fm & 0x1eu) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (has_upper) {
        if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
        const uint8_t up_slot = (uint8_t)(reserved & 0x3fu);
        if (up_slot >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << up_slot)) == 0u) {
          if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
          if (io_upward_use) *io_upward_use |= (1ULL << up_slot);
        }
      } else {
        if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
        if (reserved != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
      }
      if (imm_mode && src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (!imm_mode && src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_CHECK_ALIGN: {
      if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst != 0u || src2 != 0u || imm < 2ULL || (imm & (imm - 1ULL)) != 0ULL) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SCALAR_FCMP: {
      if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src2 >= (uint8_t)WAFEX_CIR3_VEC_SLOTS) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_SLOT;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SCALAR_FALU_INSERT: {
      if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm > 5u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
          src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
          src2 >= (uint8_t)WAFEX_CIR3_VEC_SLOTS) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_SLOT;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_AXFLAG: {
      if (width != 4u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst != 0u || src != 0u || src2 != 0u || imm != 0u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SCALAR_FCONVERT_CMP: {
      if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm > 4u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (imm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (fm == 0u) {
        if (reserved != 4u && reserved != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
        if (src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS) return (uint32_t)WAFEX_CIR3_ERR_BAD_SLOT;
        if (src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) *io_local_def |= (1ULL << dst);
      } else if (fm == 1u) {
        if (reserved != 4u && reserved != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
        if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
            src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
            src2 >= (uint8_t)WAFEX_CIR3_VEC_SLOTS) return (uint32_t)WAFEX_CIR3_ERR_BAD_SLOT;
      } else if (fm == 2u) {
        if (reserved != 4u && reserved != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
        if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
            src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS) return (uint32_t)WAFEX_CIR3_ERR_BAD_SLOT;
        if (src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src2)) == 0u) {
          if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
          if (io_upward_use) *io_upward_use |= (1ULL << src2);
        }
      } else if (fm == 3u) {
        if (reserved > 7u) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
        if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
            src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
            src2 >= (uint8_t)WAFEX_CIR3_VEC_SLOTS) return (uint32_t)WAFEX_CIR3_ERR_BAD_SLOT;
      } else {
        if (reserved != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
        if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
            src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
            src2 >= (uint8_t)WAFEX_CIR3_VEC_SLOTS) return (uint32_t)WAFEX_CIR3_ERR_BAD_SLOT;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_PACKED_FALU_CMP: {
      if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm > 13u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (imm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
          src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
          src2 >= (uint8_t)WAFEX_CIR3_VEC_SLOTS) return (uint32_t)WAFEX_CIR3_ERR_BAD_SLOT;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_STORE_DF: {
      if (width != 1u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != (uint8_t)WAFEX_CIR3_FM_IMM_MODE) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst != 0u || src != 0u || src2 != 0u || imm > 1ULL) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_ROTATE_NZCV: {
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      // fm bits: 0=IMM_MODE, 4=DISCARD_DST, 5=DIR_RIGHT (0=ROL, 1=ROR); bits 1,2,3,6,7=0.
      if ((fm & 0xceu) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (discard_dst && dst != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (imm_mode && src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (!imm_mode && src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (!discard_dst && dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_STACK_PUSH_POP: {
      if (width != 2u && width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      // fm: 0x00=PUSH reg, 0x01=PUSH imm, 0x20=POP reg. All other values rejected.
      if (fm != 0x00u && fm != 0x01u && fm != 0x20u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (fm == 0x20u) {
        if (src != 0u || src2 != 0u || imm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        *io_needs_read = 1u;
        if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
          *io_local_def |= (1ULL << dst);
        }
      } else {
        if (dst != 0u || src2 != 0u || (imm_mode && src != 0u)) {
          return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        }
        if (!imm_mode && src >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
            (*io_local_def & (1ULL << src)) == 0u) {
          if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
          if (io_upward_use) *io_upward_use |= (1ULL << src);
        }
        if (io_seen_store) *io_seen_store = 1u;
        if (io_total_stores) *io_total_stores += 1u;
        *io_needs_write = 1u;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SET_SMALL_NZV: {
      if (width != 1u && width != 2u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst != 0u || src2 != 0u || imm != 0u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_LOAD: {
      if (!is_valid_mem_width(width) && width != 16u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if ((fm & ~0x01u) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      *io_needs_read = 1u;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_STORE: {
      if (!is_valid_mem_width(width) && width != 16u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if ((fm & ~0x01u) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst != 0u || src2 >= (uint8_t)WAFEX_CIR3_VEC_SLOTS) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (io_seen_store) *io_seen_store = 1u;
      if (io_total_stores) *io_total_stores += (width == 16u) ? 2u : 1u;
      *io_needs_write = 1u;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_MOV: {
      if (width != 16u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src2 != 0u || imm != 0u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_XOR:
    case WAFEX_CIR3_OP_VEC_AND:
    case WAFEX_CIR3_OP_VEC_OR: {
      if (width != 16u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
          src2 >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || imm != 0u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_ZIP_LO:
    case WAFEX_CIR3_OP_VEC_ZIP_HI: {
      if (width != 1u && width != 2u && width != 4u && width != 8u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      }
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
          src2 >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || imm != 0u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_FROM_GPR: {
      if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src2 != 0u || imm != 0u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_TO_GPR: {
      if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src2 != 0u || imm != 0u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_EXTRACT_ELEM: {
      if (width != 1u && width != 2u && width != 4u && width != 8u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      }
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src2 != 0u ||
          imm >= (uint64_t)(16u / width)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_INSERT_ELEM: {
      if (width != 1u && width != 2u && width != 4u && width != 8u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      }
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
          imm >= (uint64_t)(16u / width)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_CMPEQ_B: {
      if (width != 16u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
          src2 >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || imm != 0u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_PMOVMSKB: {
      if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm > 3u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src2 != 0u || imm != 0u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_ALU_EXT: {
      if (fm > 94u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (fm == 90u || fm == 91u) {
        if (width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
        if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src != 0u || src2 != 0u) {
          return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        }
        return (uint32_t)WAFEX_CIR3_OK;
      }
      if (imm != 0u || dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (fm == 0u || fm == 11u || fm == 12u || fm == 27u || fm == 28u ||
          (fm >= 60u && fm <= 69u) || fm >= 87u) {
        if (width != 16u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      } else if (fm == 86u) {
        if (width != 4u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      } else if (fm >= 70u) {
        if (width != 4u && width != 8u && width != 16u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      } else if (fm >= 32u && fm <= 36u) {
        if (width != 1u && width != 2u && width != 4u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      } else if (fm == 37u || fm == 38u || fm == 59u) {
        if (width != 1u && width != 2u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      } else if (fm == 39u) {
        if (width != 1u && width != 2u && width != 4u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      } else if (fm >= 40u && fm <= 51u) {
        if (width != 2u && width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      } else if (fm == 52u) {
        if (width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      } else if (fm == 57u) {
        if (width != 1u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      } else if (!is_valid_mem_width(width)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      }
      if (fm <= 4u || fm == 7u || fm == 8u || fm == 11u ||
          (fm >= 15u && fm <= 37u) || (fm >= 44u && fm <= 49u) ||
          (fm >= 51u && fm <= 53u) || fm == 58u || (fm >= 60u && fm <= 63u) ||
          (fm >= 65u && fm <= 68u) || (fm >= 70u && fm <= 85u) || fm >= 87u) {
        if (src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src2 >= (uint8_t)WAFEX_CIR3_VEC_SLOTS) {
          return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        }
      } else if (fm == 5u || fm == 9u || fm == 10u || (fm >= 12u && fm <= 14u) ||
                 (fm >= 38u && fm <= 43u) || fm == 50u || (fm >= 54u && fm <= 57u) ||
                 fm == 59u || fm == 64u || fm == 86u) {
        if (src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src2 != 0u) {
          return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        }
      } else if (fm == 69u) {
        if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
          if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
          if (io_upward_use) *io_upward_use |= (1ULL << src);
        }
        if (src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src2)) == 0u) {
          if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
          if (io_upward_use) *io_upward_use |= (1ULL << src2);
        }
      } else {
        if (src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
          if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
          if (io_upward_use) *io_upward_use |= (1ULL << src);
        }
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_BSL: {
      if (width != 16u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm > 10u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
          src2 >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || imm != 0u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_ELEM: {
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm > 1u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      const uint64_t nlanes = (uint64_t)(16u / width);
      if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || imm >= nlanes) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (fm == 0u) {
        if (reserved != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
        if (src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      } else {
        if (src2 >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || (uint64_t)reserved >= nlanes) {
          return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        }
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_SHIFT_I: {
      if (fm > 11u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (fm == 11u) {
        if (width != 16u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
        if (src2 != 0u || imm > 255u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      } else if (fm <= 2u) {
        if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
        if (src2 != 0u || imm > 255u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      } else if (fm >= 3u && fm <= 6u) {
        if (width != 1u && width != 2u && width != 4u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
        const uint64_t swbits = (uint64_t)width * 16u;
        if (imm > swbits || (fm >= 4u && imm == 0u)) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        if (fm == 4u || fm == 6u) {
          if (src2 >= (uint8_t)WAFEX_CIR3_VEC_SLOTS) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        } else if (src2 != 0u) {
          return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        }
      } else if (fm == 7u || fm == 8u) {
        if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
        const uint64_t wbits = (uint64_t)width * 8u;
        if (src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        if (fm == 7u && (imm == 0u || imm > wbits)) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        if (fm == 8u && imm >= wbits) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      } else {
        if (width != 2u && width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
        const uint64_t swbits = (uint64_t)width * 4u;
        if (src2 != 0u || imm >= swbits) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_CRC32: {
      if (imm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (fm == 0u) {
        if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
        if (src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src2)) == 0u) {
          if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
          if (io_upward_use) *io_upward_use |= (1ULL << src2);
        }
      } else if (fm == 1u) {
        if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
        if (src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      } else {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_CAS_PAIR: {
      if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (imm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (fm == 0u) {
        if (reserved != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
        if (dst != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
          if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
          if (io_upward_use) *io_upward_use |= (1ULL << src);
        }
        if (src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src2)) == 0u) {
          if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
          if (io_upward_use) *io_upward_use |= (1ULL << src2);
        }
      } else if (fm == 1u) {
        const uint8_t exp_lo = (uint8_t)((reserved >> 8) & 0x3fu);
        const uint8_t exp_hi = (uint8_t)(reserved & 0x3fu);
        if (dst == src2) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
          if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
          if (io_upward_use) *io_upward_use |= (1ULL << src);
        }
        if (exp_lo >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << exp_lo)) == 0u) {
          if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
          if (io_upward_use) *io_upward_use |= (1ULL << exp_lo);
        }
        if (exp_hi >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << exp_hi)) == 0u) {
          if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
          if (io_upward_use) *io_upward_use |= (1ULL << exp_hi);
        }
        if (io_seen_store) *io_seen_store = 1u;
        if (io_total_stores) *io_total_stores += 2u;
        *io_needs_read = 1u;
        *io_needs_write = 1u;
        if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) *io_local_def |= (1ULL << dst);
        if (src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT) *io_local_def |= (1ULL << src2);
      } else {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_EXTR: {
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      const uint64_t max_idx = (width == 1u) ? 32u : (uint64_t)(16u / width);
      if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
          src2 >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || imm >= max_idx) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_ADD_I:
    case WAFEX_CIR3_OP_VEC_SUB_I: {
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || src >= (uint8_t)WAFEX_CIR3_VEC_SLOTS ||
          src2 >= (uint8_t)WAFEX_CIR3_VEC_SLOTS || imm != 0u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_RMIF_NZCV: {
      if (width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      // fm bits: 7..4=mask4 (N,Z,!C,V), 0=IMM_MODE (src2 holds rotate 0..63), 3..1=0.
      if ((fm & 0x0eu) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst != 0u || src2 > 63u || (imm_mode && src != 0u)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (!imm_mode && src >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_EXTR: {
      if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      // fm bits: 7..2=lsb (0..wbits-1), 1..0=0 (imm must be 0). dst = (hi << (wbits-lsb)) | (lo >> lsb).
      const uint32_t wbits = (uint32_t)width * 8u;
      const uint32_t lsb = (uint32_t)(fm >> 2);
      if ((fm & 0x03u) != 0u || lsb >= wbits) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (imm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    default:
      return (uint32_t)WAFEX_CIR3_ERR_BAD_OP;
  }
}

typedef struct Cir3ValOpEnt {
  uint8_t width_ok;     /* bit0=w1, bit1=w2, bit2=w4, bit3=w8 */
  uint8_t fm_mask;      /* allowed fm bits (or exact if fm_eq) */
  uint8_t forbid_nz[2]; /* bit0=dst, bit1=src, bit2=src2 forbidden nonzero [imm=0, imm=1] */
  uint8_t flags;        /* bit0=fm_eq, bit1=no_sext_w8, bit2=discard_dst, bit3=writes_dst,
                           bit4=reads_src, bit5=reads_src2_reg, bit6=reads_src2_always, bit7=is_store */
} Cir3ValOpEnt;

static const uint8_t kCir3WidthBit[9] = { 0u, 1u, 2u, 0u, 4u, 0u, 0u, 0u, 8u };

/* Single-pass table covering ops 1..14 (96.8% of real ELF64 CIR records). */
static const Cir3ValOpEnt kCir3ValOpTable[15] = {
  /* 0 invalid */ { 0u,    0u,    { 0u, 0u }, 0u },
  /* 1 CONST   */ { 0x0cu, 0x01u, { 6u, 6u }, 0x01u | 0x08u },
  /* 2 COPY    */ { 0x0cu, 0x00u, { 4u, 4u }, 0x08u | 0x10u },
  /* 3 ADD     */ { 0x0fu, 0x1fu, { 0u, 4u }, 0x04u | 0x08u | 0x10u | 0x20u },
  /* 4 SUB     */ { 0x0fu, 0x1fu, { 0u, 4u }, 0x04u | 0x08u | 0x10u | 0x20u },
  /* 5 AND     */ { 0x0fu, 0x17u, { 0u, 4u }, 0x04u | 0x08u | 0x10u | 0x20u },
  /* 6 OR      */ { 0x0fu, 0x17u, { 0u, 4u }, 0x04u | 0x08u | 0x10u | 0x20u },
  /* 7 XOR     */ { 0x0fu, 0x17u, { 0u, 4u }, 0x04u | 0x08u | 0x10u | 0x20u },
  /* 8 SHL     */ { 0x0cu, 0x07u, { 0u, 4u }, 0x08u | 0x10u | 0x20u },
  /* 9 SHR     */ { 0x0cu, 0x07u, { 0u, 4u }, 0x08u | 0x10u | 0x20u },
  /* 10 SAR    */ { 0x0cu, 0x07u, { 0u, 4u }, 0x08u | 0x10u | 0x20u },
  /* 11 NOT    */ { 0x0cu, 0x00u, { 4u, 4u }, 0x08u | 0x10u },
  /* 12 LOAD   */ { 0x0fu, 0x21u, { 4u, 4u }, 0x02u | 0x08u | 0x10u },
  /* 13 STORE  */ { 0x0fu, 0x01u, { 1u, 1u }, 0x10u | 0x40u | 0x80u },
  /* 14 SELECT */ { 0x0cu, 0x1fu, { 0u, 4u }, 0x08u | 0x10u | 0x20u },
};

/* Outlined full validator used only for ops > 14 or rare error-code precedence. */
WAFEX_CIR_NOINLINE static uint32_t validate_cir3_record(const uint8_t *rec,
                                               uint64_t *io_local_def,
                                               uint64_t *io_upward_use,
                                               int enforce_inline_undef,
                                               uint32_t *io_seen_store,
                                               uint32_t *io_total_stores,
                                               uint32_t *io_needs_read,
                                               uint32_t *io_needs_write) {
  const uint8_t op = rec[0];
  const uint8_t width = rec[1];
  const uint8_t dst = rec[2];
  const uint8_t src = rec[3];
  const uint8_t src2 = rec[4];
  const uint8_t fm = rec[5];
  const uint16_t reserved = read_u16_le(rec + 6);
  const uint64_t imm = read_u64_le(rec + 8);

  if (reserved != 0u) {
    switch (op) {
      case WAFEX_CIR3_OP_LOAD_SCALED:
      case WAFEX_CIR3_OP_STORE_SCALED:
        if ((reserved & ~0x0007u) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
        break;
      case WAFEX_CIR3_OP_LOAD_TLS:
        if ((reserved & ~0x0001u) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
        break;
      case WAFEX_CIR3_OP_SCALAR_FCONVERT_CMP:
        if (reserved > 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
        break;
      case WAFEX_CIR3_OP_PACKED_FALU_CMP:
        if (reserved > 1u) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
        break;
      case WAFEX_CIR3_OP_SHIFT_FLAGS:
      case WAFEX_CIR3_OP_CAS_PAIR:
        if ((reserved & 0xc0c0u) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
        break;
      case WAFEX_CIR3_OP_COND_SUB_NZCV:
      case WAFEX_CIR3_OP_COND_ADD_NZCV:
        if ((reserved & ~0x000fu) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
        break;
      case WAFEX_CIR3_OP_CAS:
      case WAFEX_CIR3_OP_DIV_REM:
        if ((reserved & ~0x003fu) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
        break;
      case WAFEX_CIR3_OP_VEC_BSL:
        if (reserved >= (uint16_t)WAFEX_CIR3_VEC_SLOTS) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
        break;
      case WAFEX_CIR3_OP_VEC_ELEM:
        if (reserved >= 16u) return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
        break;
      default:
        return (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
    }
  }
  if ((uint8_t)(dst | src | src2) >= (uint8_t)WAFEX_CIR3_SLOT_COUNT) {
    return (uint32_t)WAFEX_CIR3_ERR_BAD_SLOT;
  }

  const int imm_mode = (fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) != 0;
  const int discard_dst = (fm & (uint8_t)WAFEX_CIR3_FM_DISCARD_DST) != 0;
  const int sign_ext = (fm & (uint8_t)WAFEX_CIR3_FM_SIGN_EXTEND) != 0;
  if (!imm_mode && imm != 0u &&
      op != (uint8_t)WAFEX_CIR3_OP_VEC_EXTRACT_ELEM &&
      op != (uint8_t)WAFEX_CIR3_OP_VEC_INSERT_ELEM &&
      op != (uint8_t)WAFEX_CIR3_OP_VEC_SHIFT_I &&
      op != (uint8_t)WAFEX_CIR3_OP_VEC_EXTR &&
      op != (uint8_t)WAFEX_CIR3_OP_VEC_ELEM &&
      op != (uint8_t)WAFEX_CIR3_OP_CHECK_ALIGN &&
      !(op == (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT && (fm == 90u || fm == 91u))) {
    return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
  }

  if (op >= WAFEX_CIR3_OP_CONST && op <= WAFEX_CIR3_OP_NOT) {
    if ((fm & 0xe0u) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
    if (op == (uint8_t)WAFEX_CIR3_OP_ADD || op == (uint8_t)WAFEX_CIR3_OP_SUB ||
        op == (uint8_t)WAFEX_CIR3_OP_AND || op == (uint8_t)WAFEX_CIR3_OP_OR ||
        op == (uint8_t)WAFEX_CIR3_OP_XOR) {
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
    } else if (width != 4u && width != 8u) {
      return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
    }
    if (discard_dst && dst != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
    switch (op) {
      case WAFEX_CIR3_OP_CONST:
        if (fm != (uint8_t)WAFEX_CIR3_FM_IMM_MODE) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
        if (src != 0u || src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        break;
      case WAFEX_CIR3_OP_COPY:
      case WAFEX_CIR3_OP_NOT:
        if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
        if (src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        break;
      case WAFEX_CIR3_OP_ADD:
      case WAFEX_CIR3_OP_SUB:
        if ((fm & ~0x1fu) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
        if (imm_mode && src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        break;
      case WAFEX_CIR3_OP_AND:
      case WAFEX_CIR3_OP_OR:
      case WAFEX_CIR3_OP_XOR:
        if ((fm & ~0x17u) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
        if (imm_mode && src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        break;
      case WAFEX_CIR3_OP_SHL:
      case WAFEX_CIR3_OP_SHR:
      case WAFEX_CIR3_OP_SAR:
        if ((fm & ~0x07u) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
        if (imm_mode && src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        break;
      default:
    return (uint32_t)WAFEX_CIR3_ERR_BAD_OP;
    }
    if (op != (uint8_t)WAFEX_CIR3_OP_CONST) {
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (op != (uint8_t)WAFEX_CIR3_OP_COPY && op != (uint8_t)WAFEX_CIR3_OP_NOT &&
          !imm_mode && src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
    }
    if (!discard_dst && dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
      *io_local_def |= (1ULL << dst);
    }
    return (uint32_t)WAFEX_CIR3_OK;
  }

  switch (op) {
    case WAFEX_CIR3_OP_LOAD: {
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if ((fm & ~0x21u) != 0u || (sign_ext && width == 8u)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      if (src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      (void)io_seen_store;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      *io_needs_read = 1u;
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_STORE: {
      if (!is_valid_mem_width(width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if ((fm & ~0x01u) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (io_seen_store) *io_seen_store = 1u;
      if (io_total_stores) *io_total_stores += 1u;
      *io_needs_write = 1u;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SELECT: {
      if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if ((fm & 0xe0u) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (imm_mode && src2 != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (!imm_mode && src2 >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src2)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src2);
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_BFE:
    case WAFEX_CIR3_OP_BFE_W: {
      if (op == (uint8_t)WAFEX_CIR3_OP_BFE_W) {
        if (width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      } else if (!is_valid_mem_width(width)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      }
      // fm=0x01: unsigned BFE; fm=0x21: signed SBFE. imm packs bf_width | (lsb << 8).
      if (fm != (uint8_t)WAFEX_CIR3_FM_IMM_MODE &&
          fm != (uint8_t)(WAFEX_CIR3_FM_IMM_MODE | WAFEX_CIR3_FM_SIGN_EXTEND)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      if (src2 != 0u || (imm >> 16) != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      const uint32_t bf_width = (uint32_t)(imm & 0xffu);
      const uint32_t lsb = (uint32_t)((imm >> 8) & 0xffu);
      if (bf_width + lsb > (uint32_t)width * 8u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (src >= (uint8_t)WAFEX_CIR3_GPR_COUNT && (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      if (dst >= (uint8_t)WAFEX_CIR3_GPR_COUNT) {
        *io_local_def |= (1ULL << dst);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_STORE_PF: {
      if (width != 1u && width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u && fm != (uint8_t)WAFEX_CIR3_FM_IMM_MODE) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      if (dst != 0u || src2 != 0u || (imm_mode && src != 0u)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (!imm_mode && src >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_STORE_AF: {
      if (width != 1u && width != 4u && width != 8u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u && fm != (uint8_t)WAFEX_CIR3_FM_IMM_MODE) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      if (dst != 0u || src2 != 0u || (imm_mode && src != 0u)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      if (!imm_mode && src >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
          (*io_local_def & (1ULL << src)) == 0u) {
        if (enforce_inline_undef) return (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        if (io_upward_use) *io_upward_use |= (1ULL << src);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_CARRY_INVERT: {
      if (width != 4u) return (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH;
      if (fm != 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      if (dst != 0u || src != 0u || src2 != 0u || imm != 0u) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    default:
      return validate_cir3_record_cold(
          op, width, dst, src, src2, fm, reserved, imm,
          io_local_def, io_upward_use, enforce_inline_undef,
          io_seen_store, io_total_stores, io_needs_read, io_needs_write);
  }
}

static uint32_t shadow_load_with_forward(const Cir3ShadowState *st,
                                         uint64_t ea, uint8_t width,
                                         const WafexColdIRMemOps *mem_ops,
                                         uint64_t *out_raw) {
  if (!is_canonical_same_page_ea(ea, width)) {
    return (uint32_t)WAFEX_CIR3_ERR_BAD_EA;
  }
  if (st->pending_store_count != 0u) {
    const uint64_t ld_end = ea + (uint64_t)width;
    for (uint32_t j = st->pending_store_count; j > 0u; --j) {
      const uint32_t k = j - 1u;
      const uint64_t st_ea = st->store_ea[k];
      const uint8_t st_w = st->store_width[k];
      const uint64_t st_end = st_ea + (uint64_t)st_w;
      if (ea == st_ea && width == st_w) {
        *out_raw = st->store_val[k];
        return (uint32_t)WAFEX_CIR3_OK;
      }
      if (ea < st_end && st_ea < ld_end) {
        return (uint32_t)WAFEX_CIR3_ERR_LOAD_AFTER_STORE;
      }
    }
  }
  if (mem_ops->read(mem_ops->ctx, ea, width, out_raw) != 0) {
    return (uint32_t)WAFEX_CIR3_ERR_MEM_READ_FAULT;
  }
  return (uint32_t)WAFEX_CIR3_OK;
}

static uint64_t cir_isqrt_2w(uint64_t hi, uint64_t lo, int top_pair, int *out_nonzero_rem) {
  uint64_t q = 0u;
  uint64_t rem = 0u;
  for (int i = top_pair; i >= 0; --i) {
    const uint32_t shift = (uint32_t)(i * 2);
    const uint64_t pair = (shift >= 64u)
                              ? ((hi >> (shift - 64u)) & 3ULL)
                              : ((lo >> shift) & 3ULL);
    rem = (rem << 2) | pair;
    const uint64_t trial = (q << 2) | 1ULL;
    if (rem >= trial) {
      rem -= trial;
      q = (q << 1) | 1ULL;
    } else {
      q <<= 1;
    }
  }
  *out_nonzero_rem = (rem != 0u);
  return q;
}

static uint32_t cir_sqrt_f32_bits(uint32_t abits) {
  const uint32_t sign = abits >> 31;
  const uint32_t exp = (abits >> 23) & 0xffu;
  const uint32_t frac = abits & 0x007fffffu;
  if (exp == 0xffu) {
    if (frac != 0u) return abits | 0x00400000u; /* quiet NaN propagation */
    return sign ? 0xffc00000u : 0x7f800000u;   /* sqrt(-Inf)=indef QNaN, sqrt(+Inf)=+Inf */
  }
  if (exp == 0u && frac == 0u) return abits;   /* sqrt(+/-0.0) = +/-0.0 */
  if (sign) return 0xffc00000u;                /* sqrt(negative) = indef QNaN */
  int32_t e = 0;
  uint64_t sig = 0u;
  if (exp != 0u) {
    e = (int32_t)exp - 127;
    sig = 0x00800000ULL | (uint64_t)frac;
  } else {
    e = -126;
    sig = (uint64_t)frac;
    while ((sig & 0x00800000ULL) == 0u) { sig <<= 1; --e; }
  }
  if ((e & 1) != 0) { sig <<= 1; --e; }
  uint32_t rexp = (uint32_t)((e / 2) + 127);
  int nz = 0;
  const uint64_t q = cir_isqrt_2w(0u, sig << 25, 24, &nz);
  uint64_t m = q >> 1;
  if ((q & 1u) != 0u && (nz || (m & 1u) != 0u)) ++m;
  if (m == (1ULL << 24)) { m >>= 1; ++rexp; }
  return (rexp << 23) | (uint32_t)(m & 0x007fffffu);
}

static uint64_t cir_sqrt_f64_bits(uint64_t abits) {
  const uint64_t sign = abits >> 63;
  const uint32_t exp = (uint32_t)((abits >> 52) & 0x7ffu);
  const uint64_t frac = abits & 0x000fffffffffffffULL;
  if (exp == 0x7ffu) {
    if (frac != 0u) return abits | 0x0008000000000000ULL; /* quiet NaN propagation */
    return sign ? 0xfff8000000000000ULL : 0x7ff0000000000000ULL;
  }
  if (exp == 0u && frac == 0u) return abits;
  if (sign) return 0xfff8000000000000ULL;
  int32_t e = 0;
  uint64_t sig = 0u;
  if (exp != 0u) {
    e = (int32_t)exp - 1023;
    sig = 0x0010000000000000ULL | frac;
  } else {
    e = -1022;
    sig = frac;
    while ((sig & 0x0010000000000000ULL) == 0u) { sig <<= 1; --e; }
  }
  if ((e & 1) != 0) { sig <<= 1; --e; }
  uint64_t rexp = (uint64_t)(int64_t)((e / 2) + 1023);
  int nz = 0;
  const uint64_t q = cir_isqrt_2w(sig >> 10, sig << 54, 53, &nz);
  uint64_t m = q >> 1;
  if ((q & 1u) != 0u && (nz || (m & 1u) != 0u)) ++m;
  if (m == (1ULL << 53)) { m >>= 1; ++rexp; }
  return (rexp << 52) | (m & 0x000fffffffffffffULL);
}

WAFEX_CIR_NOINLINE static uint32_t exec_cir3_record_cold(
    Cir3ShadowState *st, const uint8_t *rec, const WafexColdIRMemOps *mem_ops,
    uint8_t op, uint8_t width, uint8_t dst, uint8_t src, uint8_t src2,
    uint8_t fm, uint64_t imm) {
  const int imm_mode = (fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) != 0;
  const int write_nzcv = (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_NZCV) != 0;
  const int write_pf = (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_PF) != 0;
  const int write_af = (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_AF) != 0;
  const int discard_dst = (fm & (uint8_t)WAFEX_CIR3_FM_DISCARD_DST) != 0;
  const int sign_ext = (fm & (uint8_t)WAFEX_CIR3_FM_SIGN_EXTEND) != 0;
  (void)write_nzcv;
  (void)write_pf;
  (void)write_af;
  (void)discard_dst;
  (void)sign_ext;
  switch (op) {
    case WAFEX_CIR3_OP_LOAD_TLS: {
      const uint16_t sel = read_u16_le(rec + 6);
      const uint64_t seg_base = read_u64_le(st->entry_frame + ((sel == 0u) ? SnapshotFsBase : SnapshotGsBase));
      const uint64_t ea = seg_base + (imm_mode ? imm : 0u);
      uint64_t raw = 0u;
      const uint32_t err = shadow_load_with_forward(st, ea, width, mem_ops, &raw);
      if (err != (uint32_t)WAFEX_CIR3_OK) return err;
      st->slots[dst] = sign_ext ? sign_extend_val(raw, width) : (raw & width_mask(width));
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_LOAD_SCALED: {
      const uint16_t rsv = read_u16_le(rec + 6);
      const uint32_t shift = (uint32_t)(rsv & 0x3u);
      const uint64_t idx = (rsv & 0x4u) ? (uint64_t)(uint32_t)st->slots[src2] : st->slots[src2];
      const uint64_t ea = st->slots[src] + (idx << shift) + (imm_mode ? imm : 0u);
      uint64_t raw = 0u;
      const uint32_t err = shadow_load_with_forward(st, ea, width, mem_ops, &raw);
      if (err != (uint32_t)WAFEX_CIR3_OK) return err;
      st->slots[dst] = sign_ext ? sign_extend_val(raw, width) : (raw & width_mask(width));
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_STORE_SCALED: {
      const uint16_t rsv = read_u16_le(rec + 6);
      const uint32_t shift = (uint32_t)(rsv & 0x3u);
      const uint64_t idx = (rsv & 0x4u) ? (uint64_t)(uint32_t)st->slots[src2] : st->slots[src2];
      const uint64_t ea = st->slots[src] + (idx << shift) + (imm_mode ? imm : 0u);
      if (!is_canonical_same_page_ea(ea, width)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_EA;
      }
      if (mem_ops->probe_write(mem_ops->ctx, ea, width) != 0) {
        return (uint32_t)WAFEX_CIR3_ERR_MEM_PROBE_FAULT;
      }
      if (st->pending_store_count >= (uint32_t)WAFEX_CIR3_MAX_STORES) {
        return (uint32_t)WAFEX_CIR3_ERR_MULTI_STORE;
      }
      if (st->pending_store_count >= 1u && !mem_ops->read) {
        return (uint32_t)WAFEX_CIR3_ERR_NO_MEM_OPS;
      }
      st->store_ea[st->pending_store_count] = ea;
      st->store_width[st->pending_store_count] = width;
      st->store_val[st->pending_store_count] = st->slots[dst] & width_mask(width);
      st->pending_store_count += 1u;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_CTZ: {
      const uint64_t a = st->slots[src] & width_mask(width);
      const uint64_t bits = (uint64_t)width * 8ULL;
      st->slots[dst] = (a == 0u) ? bits : (uint64_t)__builtin_ctzll(a);
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_CLZ: {
      const uint64_t a = st->slots[src] & width_mask(width);
      if (fm == 0x02u) {
        // FindMSB: matches BitOps.cpp (0 on zero input, else 63 - clz64(a)).
        st->slots[dst] = (a == 0u) ? 0u : (uint64_t)(63 - __builtin_clzll(a));
      } else {
        // CountLeadingZeroes: matches BitOps.cpp (width*8 on zero input).
        const uint64_t bits = (uint64_t)width * 8ULL;
        st->slots[dst] = (a == 0u) ? bits
                                   : (uint64_t)((uint32_t)__builtin_clzll(a) - (64u - (uint32_t)bits));
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_BFI: {
      const uint32_t bf_width = (uint32_t)(imm & 0xffu);
      const uint32_t lsb = (uint32_t)((imm >> 8) & 0xffu);
      const uint64_t wmask = width_mask(width);
      if (bf_width == 0u) {
        st->slots[dst] = st->slots[src] & wmask;
        return (uint32_t)WAFEX_CIR3_OK;
      }
      if (bf_width == (uint32_t)width * 8u && lsb == 0u) {
        st->slots[dst] = st->slots[src2] & wmask;
        return (uint32_t)WAFEX_CIR3_OK;
      }
      const uint64_t fmask = (bf_width == 64u) ? UINT64_MAX : ((1ULL << bf_width) - 1ULL);
      const uint64_t ins_mask = fmask << lsb;
      st->slots[dst] = ((st->slots[src] & ~ins_mask) | ((st->slots[src2] & fmask) << lsb)) & wmask;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_LOAD_NZCV: {
      // Matches commit_cir3_phase3() & FEX RFLAG_NZCV_LOC (byte 3 holds N,Z,!C,V).
      st->slots[dst] =
          ((uint64_t)(st->orig_nzcv & 0x0fu) << 24) |
          ((uint64_t)(st->sf & 1u) << 31) |
          ((uint64_t)(st->zf & 1u) << 30) |
          ((uint64_t)((st->cf ^ 1u) & 1u) << 29) |
          ((uint64_t)(st->of & 1u) << 28);
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_LOAD_PF: {
      st->slots[dst] = (uint64_t)(st->pf_raw & 0xffu);
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_LOAD_AF: {
      st->slots[dst] = (uint64_t)(st->af_raw & 0x10u);
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SHIFT_FLAGS: {
      // Exact mirror of Source/Interface/Core/JIT/ShiftFlagOps.cpp:EmitVariableShiftFlags.
      const uint16_t rsv = read_u16_le(rec + 6u);
      const uint8_t pf_slot = (uint8_t)(rsv & 0xffu);
      const uint8_t res_slot = (uint8_t)((rsv >> 8) & 0xffu);
      const uint64_t res_val = st->slots[res_slot];
      const uint64_t src1_val = st->slots[src];
      const uint64_t cnt_raw = imm_mode ? imm : st->slots[src2];
      const uint64_t pf_val = st->slots[pf_slot];
      const uint32_t wbits = (uint32_t)width * 8u;
      const uint64_t wmask = width_mask(width);
      const uint32_t cnt = (uint32_t)(cnt_raw & ((width == 8u) ? 63u : 31u));
      if (cnt == 0u) {
        st->slots[dst] = pf_val;
        return (uint32_t)WAFEX_CIR3_OK;
      }
      const uint32_t kind = (fm >> 5) & 0x03u;
      const uint32_t invert_cf = (fm & 0x02u) ? 1u : 0u;
      uint32_t raw_cf = 0u;
      if (kind == 0u) { // LSL
        // Match ShiftFlagOps.cpp:88-106 for both untruncated i32 shifts and
        // width-masked ShiftNzcv results (bit wbits == src1[wbits-cnt] if cnt<=wbits, else 0).
        raw_cf = (cnt <= wbits) ? (uint32_t)(((src1_val & wmask) >> (wbits - cnt)) & 1u) : 0u;
      } else if (kind == 1u) { // LSR
        const uint32_t sh = cnt - 1u;
        raw_cf = (sh < wbits) ? (uint32_t)(((src1_val & wmask) >> sh) & 1u) : 0u;
      } else { // ASR: sign-extended source so counts > width yield sign bit without shift UB.
        const uint32_t sh = cnt - 1u;
        raw_cf = (sh < wbits)
                     ? (uint32_t)(((src1_val & wmask) >> sh) & 1u)
                     : (uint32_t)((src1_val >> (wbits - 1u)) & 1u);
      }
      st->slots[dst] = res_val & wmask;
      st->sf = (uint32_t)((res_val >> (wbits - 1u)) & 1u);
      st->zf = ((res_val & wmask) == 0u) ? 1u : 0u;
      // NZCV bit 29 stores !CF; invert_cf==1 stores raw_cf^1 -> architectural st->cf = raw_cf.
      st->cf = invert_cf ? raw_cf : (raw_cf ^ 1u);
      st->of = (uint32_t)(((src1_val ^ res_val) >> (wbits - 1u)) & 1u);
      st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_ATOMIC_RMW: {
      // Exact mirror of AtomicOps.cpp + GuestMemoryOps.cpp:1210-1400.
      // Phase 2 checks read + forwarding + unconditional probe_write; Phase 3 commits/rolls back.
      const uint64_t ea = st->slots[src];
      const uint64_t mask = width_mask(width);
      const uint8_t kind = (uint8_t)(fm >> 4);
      const uint64_t val = (kind == 7u) ? 0ULL : ((imm_mode ? imm : st->slots[src2]) & mask);
      uint64_t raw_old = 0u;
      const uint32_t err = shadow_load_with_forward(st, ea, width, mem_ops, &raw_old);
      if (err != (uint32_t)WAFEX_CIR3_OK) return err;
      if (mem_ops->probe_write(mem_ops->ctx, ea, width) != 0) {
        return (uint32_t)WAFEX_CIR3_ERR_MEM_PROBE_FAULT;
      }
      if (st->pending_store_count >= (uint32_t)WAFEX_CIR3_MAX_STORES) {
        return (uint32_t)WAFEX_CIR3_ERR_MULTI_STORE;
      }
      if (st->pending_store_count >= 1u && !mem_ops->read) {
        return (uint32_t)WAFEX_CIR3_ERR_NO_MEM_OPS;
      }
      const uint64_t old_val = raw_old & mask;
      uint64_t new_val = 0u;
      switch (kind) {
        case 0u: new_val = val; break;
        case 1u: new_val = old_val + val; break;
        case 2u: new_val = old_val - val; break;
        case 3u: new_val = old_val & val; break;
        case 4u: new_val = old_val | val; break;
        case 5u: new_val = old_val ^ val; break;
        case 6u: new_val = old_val & ~val; break;
        case 7u: new_val = 0ULL - old_val; break;
        default: return (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE;
      }
      st->store_ea[st->pending_store_count] = ea;
      st->store_width[st->pending_store_count] = width;
      st->store_val[st->pending_store_count] = new_val & mask;
      st->pending_store_count += 1u;
      st->slots[dst] = old_val;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_CAS: {
      // Exact mirror of AtomicOps.cpp + GuestMemoryOps.cpp:1210-1400.
      // Always probes write permission even on mismatch (x86 LOCK CMPXCHG faults on RO pages).
      const uint64_t ea = st->slots[src];
      const uint64_t mask = width_mask(width);
      const uint8_t exp_slot = (uint8_t)(read_u16_le(rec + 6) & 0x3fu);
      const uint64_t expected = st->slots[exp_slot] & mask;
      const uint64_t desired = (imm_mode ? imm : st->slots[src2]) & mask;
      uint64_t raw_old = 0u;
      const uint32_t err = shadow_load_with_forward(st, ea, width, mem_ops, &raw_old);
      if (err != (uint32_t)WAFEX_CIR3_OK) return err;
      if (mem_ops->probe_write(mem_ops->ctx, ea, width) != 0) {
        return (uint32_t)WAFEX_CIR3_ERR_MEM_PROBE_FAULT;
      }
      const uint64_t old_val = raw_old & mask;
      if (old_val == expected) {
        if (st->pending_store_count >= (uint32_t)WAFEX_CIR3_MAX_STORES) {
          return (uint32_t)WAFEX_CIR3_ERR_MULTI_STORE;
        }
        if (st->pending_store_count >= 1u && !mem_ops->read) {
          return (uint32_t)WAFEX_CIR3_ERR_NO_MEM_OPS;
        }
          st->store_ea[st->pending_store_count] = ea;
        st->store_width[st->pending_store_count] = width;
        st->store_val[st->pending_store_count] = desired;
        st->pending_store_count += 1u;
      }
      st->slots[dst] = old_val;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_ROTATE_FLAGS: {
      // Exact mirror of ShiftFlagOps.cpp:215-270 (EmitRotateFlags).
      // Updates ONLY CF (architectural C = result bit) and OF; preserves N/Z/PF/AF.
      const uint64_t cnt_mask = (width == 8u) ? 63ULL : 31ULL;
      const uint32_t cnt = (uint32_t)((imm_mode ? imm : st->slots[src2]) & cnt_mask);
      if (cnt == 0u) return (uint32_t)WAFEX_CIR3_OK;
      const uint32_t wbits = (uint32_t)width * 8u;
      const uint64_t res = st->slots[src] & width_mask(width);
      const int is_ror = (fm & 0x20u) != 0u;
      const uint32_t c_bit = is_ror ? (uint32_t)((res >> (wbits - 1u)) & 1u)
                                    : (uint32_t)(res & 1u);
      // ShiftFlagOps.cpp stores !c_bit in NZCV.C, which equals st->cf == c_bit.
      st->cf = c_bit;
      st->of = is_ror
          ? (uint32_t)(((res >> (wbits - 1u)) ^ (res >> (wbits - 2u))) & 1u)
          : (uint32_t)((res ^ (res >> (wbits - 1u))) & 1u);
      st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_COND_SUB_NZCV:
    case WAFEX_CIR3_OP_COND_ADD_NZCV: {
      // Exact mirror of ConditionalFlagOps.cpp:EmitConditionalFlags + ArithmeticFlags.h:255-265.
      const int is_sub = (op == (uint8_t)WAFEX_CIR3_OP_COND_SUB_NZCV);
      const uint8_t cond = (uint8_t)((fm >> 4) & 0x0fu);
      const uint8_t false_nzcv = (uint8_t)(read_u16_le(rec + 6u) & 0x0fu);
      if (eval_jcc(cond, st->sf, st->zf, st->cf, st->of, 0u)) {
        const uint32_t sbit = (uint32_t)width * 8u - 1u;
        const uint64_t mask = width_mask(width);
        const uint64_t a = st->slots[src] & mask;
        const uint64_t b = (imm_mode ? imm : st->slots[src2]) & mask;
        const uint64_t res = (is_sub ? (a - b) : (a + b)) & mask;
        st->sf = (uint32_t)((res >> sbit) & 1u);
        st->zf = (res == 0u) ? 1u : 0u;
        if (is_sub) {
          st->cf = (a < b) ? 1u : 0u; // NZCV.C=(a>=b) -> !C=(a<b)
          st->of = (uint32_t)((((a ^ b) & (a ^ res)) >> sbit) & 1u);
        } else {
          st->cf = (res < a) ? 0u : 1u; // NZCV.C=(res<a) -> !C=(res>=a)
          st->of = (uint32_t)((((~(a ^ b)) & (a ^ res)) >> sbit) & 1u);
        }
      } else {
        // FalseNZCV packs (N=8, Z=4, !C=2, V=1) directly into NZCV bits 31..28.
        st->sf = (uint32_t)((false_nzcv >> 3) & 1u);
        st->zf = (uint32_t)((false_nzcv >> 2) & 1u);
        st->cf = (uint32_t)(((false_nzcv >> 1) & 1u) ^ 1u);
        st->of = (uint32_t)(false_nzcv & 1u);
      }
      st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SHIFT_NZCV: {
      const uint32_t wbits = (uint32_t)width * 8u;
      const uint32_t sbit = wbits - 1u;
      const uint64_t mask = width_mask(width);
      const uint64_t a = st->slots[src] & mask;
      const uint32_t cnt =
          (uint32_t)((imm_mode ? imm : st->slots[src2]) & ((width == 8u) ? 63u : 31u));
      const uint32_t kind = (fm >> 5) & 0x03u;
      uint64_t res = a;
      if (cnt != 0u) {
        uint32_t cf = 0u;
        if (kind == 0u) { // SHL
          if (cnt < wbits) {
            res = (a << cnt) & mask;
            cf = (uint32_t)((a >> (wbits - cnt)) & 1u);
          } else if (cnt == wbits) {
            res = 0u;
            cf = (uint32_t)(a & 1u);
          } else {
            res = 0u;
            cf = 0u;
          }
          const uint32_t sf = (uint32_t)((res >> sbit) & 1u);
          st->sf = sf;
          st->zf = (res == 0u) ? 1u : 0u;
          st->cf = cf;
          if (cnt == 1u) st->of = (sf ^ cf) & 1u;
        } else if (kind == 1u) { // SHR
          if (cnt < wbits) {
            res = a >> cnt;
            cf = (uint32_t)((a >> (cnt - 1u)) & 1u);
          } else if (cnt == wbits) {
            res = 0u;
            cf = (uint32_t)((a >> sbit) & 1u);
          } else {
            res = 0u;
            cf = 0u;
          }
          st->sf = (uint32_t)((res >> sbit) & 1u);
          st->zf = (res == 0u) ? 1u : 0u;
          st->cf = cf;
          if (cnt == 1u) st->of = (uint32_t)((a >> sbit) & 1u);
        } else { // SAR
          const uint32_t sign = (uint32_t)((a >> sbit) & 1u);
          if (cnt < wbits) {
            res = arith_shr(a, cnt, sbit, mask);
            cf = (uint32_t)(arith_shr(a, cnt - 1u, sbit, mask) & 1u);
          } else {
            res = sign ? mask : 0u;
            cf = sign;
          }
          st->sf = (uint32_t)((res >> sbit) & 1u);
          st->zf = (res == 0u) ? 1u : 0u;
          st->cf = cf;
          if (cnt == 1u) st->of = 0u;
        }
        st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
        if (write_pf) {
          st->pf_raw = (uint32_t)(res & 0xffu);
          st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_PF;
        }
      }
      if (!discard_dst) {
        st->slots[dst] = res;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SELECT_CC: {
      const uint8_t cc = (uint8_t)((fm >> 4) & 0x0fu);
      const uint64_t mask = width_mask(width);
      const uint64_t fval = st->slots[src] & mask;
      const uint64_t tval = (imm_mode ? imm : st->slots[src2]) & mask;
      const uint32_t pf = pf_from_raw(st->pf_raw);
      st->slots[dst] = eval_jcc(cc, st->sf, st->zf, st->cf, st->of, pf) ? tval : fval;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_ADC_SBB: {
      const uint32_t sbit = (uint32_t)width * 8u - 1u;
      const uint64_t mask = width_mask(width);
      const uint64_t a = st->slots[src] & mask;
      const uint64_t b = (imm_mode ? imm : st->slots[src2]) & mask;
      const uint64_t cin = (uint64_t)(st->cf & 1u);
      const int is_sbb = (fm & 0x20u) != 0u;
      uint64_t res = 0u;
      uint32_t cout = 0u;
      uint32_t of = 0u;
      if (!is_sbb) {
        const uint64_t t = (a + b) & mask;
        res = (t + cin) & mask;
        cout = (uint32_t)((t < a) || (res < t));
        of = (uint32_t)((((~(a ^ b)) & (a ^ res)) >> sbit) & 1u);
      } else {
        const uint64_t t = (a - b) & mask;
        res = (t - cin) & mask;
        cout = (uint32_t)((a < b) || (t < cin));
        of = (uint32_t)((((a ^ b) & (a ^ res)) >> sbit) & 1u);
      }
      if (write_nzcv) {
        st->sf = (uint32_t)((res >> sbit) & 1u);
        st->zf = (res == 0u) ? 1u : 0u;
        st->cf = cout;
        st->of = of;
        st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
      }
      if (write_pf) {
        const uint32_t old_pf = st->pf_raw;
        st->pf_raw = (uint32_t)(res & 0xffu);
        st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_PF;
        if (!write_af && ((old_pf ^ st->pf_raw) & 0x10u) != 0u) {
          st->af_raw = (st->af_raw ^ 0x10u) & 0x10u;
          st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_AF;
        }
      }
      // SnapshotDispatch unpacks architectural AF as (af_raw ^ pf_raw) & 0x10.
      // When both PF and AF are written (pf_raw = res & 0xff), store (a ^ b) & 0x10
      // to avoid double-XORing res. When AF is written alone, compensate against the
      // existing shadow pf_raw so the unpacked AF equals (a ^ b ^ res) & 0x10 without
      // modifying pf_raw.
      if (write_af) {
        st->af_raw = write_pf ? (uint32_t)((a ^ b) & 0x10u)
                              : (uint32_t)(((a ^ b ^ res) ^ st->pf_raw) & 0x10u);
        st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_AF;
      }
      if (!discard_dst) {
        st->slots[dst] = res;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_STACK_PUSH_POP: {
      const uint64_t mask = width_mask(width);
      if (fm == 0x20u) { // POP
        const uint64_t pop_ea = st->slots[WAFEX_CIR3_RSP_SLOT];
        uint64_t raw = 0u;
        const uint32_t err = shadow_load_with_forward(st, pop_ea, width, mem_ops, &raw);
        if (err != (uint32_t)WAFEX_CIR3_OK) return err;
        st->slots[WAFEX_CIR3_RSP_SLOT] = pop_ea + (uint64_t)width;
        st->slots[dst] = raw & mask; // Intel SDM POP RSP writes popped value last
      } else { // PUSH
        const uint64_t push_ea = st->slots[WAFEX_CIR3_RSP_SLOT] - (uint64_t)width;
        if (!is_canonical_same_page_ea(push_ea, width)) {
          return (uint32_t)WAFEX_CIR3_ERR_BAD_EA;
        }
        if (mem_ops->probe_write(mem_ops->ctx, push_ea, width) != 0) {
          return (uint32_t)WAFEX_CIR3_ERR_MEM_PROBE_FAULT;
        }
        if (st->pending_store_count >= (uint32_t)WAFEX_CIR3_MAX_STORES) {
          return (uint32_t)WAFEX_CIR3_ERR_MULTI_STORE;
        }
        if (st->pending_store_count >= 1u && !mem_ops->read) {
          return (uint32_t)WAFEX_CIR3_ERR_NO_MEM_OPS;
        }
          st->store_ea[st->pending_store_count] = push_ea;
        st->store_width[st->pending_store_count] = width;
        st->store_val[st->pending_store_count] = (imm_mode ? imm : st->slots[src]) & mask;
        st->pending_store_count += 1u;
        st->slots[WAFEX_CIR3_RSP_SLOT] = push_ea;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SET_SMALL_NZV: {
      // Matches FlagOps.cpp:Op_SetSmallNZV (w=1|2): preserves CF/PF/AF, sets N/Z/V.
      const uint32_t wbits = (uint32_t)width * 8u;
      const uint64_t low_mask = width_mask(width);
      const uint64_t v = st->slots[src];
      st->sf = (uint32_t)((v >> (wbits - 1u)) & 1u);
      st->zf = ((v & low_mask) == 0u) ? 1u : 0u;
      st->of = (uint32_t)(((v >> wbits) ^ (v >> (wbits - 1u))) & 1u);
      st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_LOAD: {
      const uint64_t ea = st->slots[src] + (imm_mode ? imm : 0u);
      uint64_t cea[16]; uint8_t cw[16]; uint32_t coff[16];
      const uint32_t nc = split_vec_mem_chunks(ea, width, cea, cw, coff);
      if (nc == 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_EA;
      uint64_t lo = 0u, hi = 0u;
      for (uint32_t c = 0u; c < nc; ++c) {
        uint64_t raw = 0u;
        const uint32_t err = shadow_load_with_forward(st, cea[c], cw[c], mem_ops, &raw);
        if (err != (uint32_t)WAFEX_CIR3_OK) return err;
        raw &= width_mask(cw[c]);
        if (coff[c] < 8u) lo |= raw << (coff[c] * 8u);
        else hi |= raw << ((coff[c] - 8u) * 8u);
      }
      const uint32_t bit = 1u << dst;
      st->vec_lo[dst] = lo;
      st->vec_hi[dst] = hi;
      st->vec_loaded_mask |= bit;
      if (dst < 16u) st->vec_dirty_mask |= bit;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_STORE: {
      const uint64_t ea = st->slots[src] + (imm_mode ? imm : 0u);
      uint64_t cea[16]; uint8_t cw[16]; uint32_t coff[16];
      const uint32_t nc = split_vec_mem_chunks(ea, width, cea, cw, coff);
      if (nc == 0u) return (uint32_t)WAFEX_CIR3_ERR_BAD_EA;
      if (st->pending_store_count + nc > (uint32_t)WAFEX_CIR3_MAX_STORES) {
        return (uint32_t)WAFEX_CIR3_ERR_MULTI_STORE;
      }
      if (st->pending_store_count + nc > 1u && !mem_ops->read) {
        return (uint32_t)WAFEX_CIR3_ERR_NO_MEM_OPS;
      }
      for (uint32_t c = 0u; c < nc; ++c) {
        if (mem_ops->probe_write(mem_ops->ctx, cea[c], cw[c]) != 0) {
          return (uint32_t)WAFEX_CIR3_ERR_MEM_PROBE_FAULT;
        }
      }
      const uint32_t lerr = vec_ensure_loaded(st, src2);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      for (uint32_t c = 0u; c < nc; ++c) {
        const uint64_t v = ((coff[c] < 8u) ? (st->vec_lo[src2] >> (coff[c] * 8u))
                                           : (st->vec_hi[src2] >> ((coff[c] - 8u) * 8u))) & width_mask(cw[c]);
        st->store_ea[st->pending_store_count] = cea[c];
        st->store_width[st->pending_store_count] = cw[c];
        st->store_val[st->pending_store_count] = v;
        st->pending_store_count += 1u;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_MOV: {
      const uint32_t lerr = vec_ensure_loaded(st, src);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      const uint32_t dbit = 1u << dst;
      st->vec_lo[dst] = st->vec_lo[src];
      st->vec_hi[dst] = st->vec_hi[src];
      st->vec_loaded_mask |= dbit;
      if (dst < 16u) st->vec_dirty_mask |= dbit;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_XOR:
    case WAFEX_CIR3_OP_VEC_AND:
    case WAFEX_CIR3_OP_VEC_OR: {
      uint64_t rlo = 0u, rhi = 0u;
      if (!(op == (uint8_t)WAFEX_CIR3_OP_VEC_XOR && src == src2)) {
        uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        lerr = vec_ensure_loaded(st, src2);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        if (op == (uint8_t)WAFEX_CIR3_OP_VEC_XOR) {
          rlo = st->vec_lo[src] ^ st->vec_lo[src2];
          rhi = st->vec_hi[src] ^ st->vec_hi[src2];
        } else if (op == (uint8_t)WAFEX_CIR3_OP_VEC_AND) {
          rlo = st->vec_lo[src] & st->vec_lo[src2];
          rhi = st->vec_hi[src] & st->vec_hi[src2];
        } else {
          rlo = st->vec_lo[src] | st->vec_lo[src2];
          rhi = st->vec_hi[src] | st->vec_hi[src2];
        }
      }
      const uint32_t dbit = 1u << dst;
      st->vec_lo[dst] = rlo;
      st->vec_hi[dst] = rhi;
      st->vec_loaded_mask |= dbit;
      if (dst < 16u) st->vec_dirty_mask |= dbit;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_ZIP_LO:
    case WAFEX_CIR3_OP_VEC_ZIP_HI: {
      uint32_t lerr = vec_ensure_loaded(st, src);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      lerr = vec_ensure_loaded(st, src2);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      const uint64_t a = (op == (uint8_t)WAFEX_CIR3_OP_VEC_ZIP_LO)
                             ? st->vec_lo[src]
                             : st->vec_hi[src];
      const uint64_t b = (op == (uint8_t)WAFEX_CIR3_OP_VEC_ZIP_LO)
                             ? st->vec_lo[src2]
                             : st->vec_hi[src2];
      uint8_t ab[8], bb[8], out[16];
      for (uint8_t k = 0u; k < 8u; ++k) {
        ab[k] = (uint8_t)((a >> (k * 8u)) & 0xffu);
        bb[k] = (uint8_t)((b >> (k * 8u)) & 0xffu);
      }
      const uint8_t np = (uint8_t)(8u / width);
      for (uint8_t i = 0u; i < np; ++i) {
        const size_t si = (size_t)i * width;
        const size_t di = (size_t)(i * 2u) * width;
        for (uint8_t j = 0u; j < width; ++j) {
          out[di + j] = ab[si + j];
          out[di + width + j] = bb[si + j];
        }
      }
      const uint32_t dbit = 1u << dst;
      st->vec_lo[dst] = read_u64_le(out);
      st->vec_hi[dst] = read_u64_le(out + 8u);
      st->vec_loaded_mask |= dbit;
      if (dst < 16u) st->vec_dirty_mask |= dbit;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_FROM_GPR: {
      const uint32_t dbit = 1u << dst;
      st->vec_lo[dst] = st->slots[src] & width_mask(width);
      st->vec_hi[dst] = 0u;
      st->vec_loaded_mask |= dbit;
      if (dst < 16u) st->vec_dirty_mask |= dbit;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_TO_GPR: {
      const uint32_t lerr = vec_ensure_loaded(st, src);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      st->slots[dst] = st->vec_lo[src] & width_mask(width);
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_EXTRACT_ELEM: {
      const uint32_t lerr = vec_ensure_loaded(st, src);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      const uint32_t off = (uint32_t)imm * (uint32_t)width;
      const uint64_t half = (off < 8u) ? st->vec_lo[src] : st->vec_hi[src];
      const uint32_t shift = (off & 7u) * 8u;
      st->slots[dst] = (half >> shift) & width_mask(width);
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_INSERT_ELEM: {
      const uint32_t lerr = vec_ensure_loaded(st, src);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      uint64_t rlo = st->vec_lo[src];
      uint64_t rhi = st->vec_hi[src];
      const uint32_t off = (uint32_t)imm * (uint32_t)width;
      const uint32_t shift = (off & 7u) * 8u;
      const uint64_t wmask = width_mask(width);
      const uint64_t ins = (st->slots[src2] & wmask) << shift;
      const uint64_t clr = ~(wmask << shift);
      if (off < 8u) rlo = (rlo & clr) | ins;
      else rhi = (rhi & clr) | ins;
      const uint32_t dbit = 1u << dst;
      st->vec_lo[dst] = rlo;
      st->vec_hi[dst] = rhi;
      st->vec_loaded_mask |= dbit;
      if (dst < 16u) st->vec_dirty_mask |= dbit;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_CMPEQ_B: {
      uint32_t lerr = vec_ensure_loaded(st, src);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      lerr = vec_ensure_loaded(st, src2);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      const uint64_t dl = st->vec_lo[src] ^ st->vec_lo[src2];
      const uint64_t dh = st->vec_hi[src] ^ st->vec_hi[src2];
      const uint64_t nzl = ((dl & UINT64_C(0x7f7f7f7f7f7f7f7f)) + UINT64_C(0x7f7f7f7f7f7f7f7f)) | dl;
      const uint64_t nzh = ((dh & UINT64_C(0x7f7f7f7f7f7f7f7f)) + UINT64_C(0x7f7f7f7f7f7f7f7f)) | dh;
      const uint64_t rlo = ((~nzl & UINT64_C(0x8080808080808080)) >> 7) * UINT64_C(0xff);
      const uint64_t rhi = ((~nzh & UINT64_C(0x8080808080808080)) >> 7) * UINT64_C(0xff);
      const uint32_t dbit = 1u << dst;
      st->vec_lo[dst] = rlo;
      st->vec_hi[dst] = rhi;
      st->vec_loaded_mask |= dbit;
      if (dst < 16u) st->vec_dirty_mask |= dbit;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_PMOVMSKB: {
      const uint32_t lerr = vec_ensure_loaded(st, src);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      const uint64_t vl = st->vec_lo[src];
      const uint64_t vh = st->vec_hi[src];
      uint8_t vb[16];
      write_u64_le(vb, vl);
      write_u64_le(vb + 8u, vh);
      const uint32_t lw = 1u << fm;
      const uint32_t n = 16u / lw;
      uint32_t mask = 0u;
      for (uint32_t k = 0u; k < n; ++k) {
        mask |= (uint32_t)(((vb[k * lw + lw - 1u] >> 7u) & 1u) << k);
      }
      st->slots[dst] = (uint64_t)mask;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_ALU_EXT: {
      uint64_t rlo = 0u, rhi = 0u;
      if (fm == 0u) {
        // Exact VectorOps.cpp:435 operand order: Vector1 & ~Vector2
        uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        lerr = vec_ensure_loaded(st, src2);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        rlo = st->vec_lo[src] & ~st->vec_lo[src2];
        rhi = st->vec_hi[src] & ~st->vec_hi[src2];
      } else if (fm <= 4u) {
        uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        lerr = vec_ensure_loaded(st, src2);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        const uint64_t al = st->vec_lo[src], ah = st->vec_hi[src];
        const uint64_t bl = st->vec_lo[src2], bh = st->vec_hi[src2];
        const uint64_t mask = width_mask(width);
        const uint32_t np = (uint32_t)(8u / width);
        for (uint32_t i = 0u; i < np; ++i) {
          const uint32_t sh = i * (uint32_t)width * 8u;
          const uint64_t ul = (al >> sh) & mask, vl = (bl >> sh) & mask;
          const uint64_t uh = (ah >> sh) & mask, vh = (bh >> sh) & mask;
          uint64_t ol = 0u, oh = 0u;
          if (fm == 1u) { ol = (ul < vl) ? ul : vl; oh = (uh < vh) ? uh : vh; }
          else if (fm == 2u) { ol = (ul > vl) ? ul : vl; oh = (uh > vh) ? uh : vh; }
          else if (fm == 3u) {
            const int64_t sul = (int64_t)sign_extend_val(ul, width), svl = (int64_t)sign_extend_val(vl, width);
            const int64_t suh = (int64_t)sign_extend_val(uh, width), svh = (int64_t)sign_extend_val(vh, width);
            ol = (sul < svl) ? ul : vl; oh = (suh < svh) ? uh : vh;
          } else {
            const int64_t sul = (int64_t)sign_extend_val(ul, width), svl = (int64_t)sign_extend_val(vl, width);
            const int64_t suh = (int64_t)sign_extend_val(uh, width), svh = (int64_t)sign_extend_val(vh, width);
            ol = (sul > svl) ? ul : vl; oh = (suh > svh) ? uh : vh;
          }
          rlo |= (ol << sh);
          rhi |= (oh << sh);
        }
      } else if (fm == 5u) {
        const uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        const uint64_t al = st->vec_lo[src], ah = st->vec_hi[src];
        const uint64_t mask = width_mask(width);
        const uint32_t np = (uint32_t)(8u / width);
        for (uint32_t i = 0u; i < np; ++i) {
          const uint32_t sh = i * (uint32_t)width * 8u;
          if (((al >> sh) & mask) == 0u) rlo |= (mask << sh);
          if (((ah >> sh) & mask) == 0u) rhi |= (mask << sh);
        }
      } else if (fm == 6u) {
        const uint64_t mask = width_mask(width);
        const uint64_t lane = st->slots[src] & mask;
        const uint32_t np = (uint32_t)(8u / width);
        for (uint32_t i = 0u; i < np; ++i) {
          rlo |= (lane << (i * (uint32_t)width * 8u));
        }
        rhi = rlo;
      } else if (fm == 90u) {
        rlo = imm;
        rhi = 0ULL;
      } else if (fm == 91u) {
        const uint32_t lerr = vec_ensure_loaded(st, dst);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        rlo = st->vec_lo[dst];
        rhi = imm;
      } else if (fm >= 92u) {
        // Exact mirror of VectorMultiplyOps.cpp (PMULHRSW) & VectorSaturatingOps.cpp (PHADDSW/PHSUBSW).
        uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        lerr = vec_ensure_loaded(st, src2);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        uint16_t a[8], b[8], o[8];
        for (uint32_t k = 0u; k < 4u; ++k) {
          a[k] = (uint16_t)((st->vec_lo[src] >> (k * 16u)) & 0xffffULL);
          a[k + 4u] = (uint16_t)((st->vec_hi[src] >> (k * 16u)) & 0xffffULL);
          b[k] = (uint16_t)((st->vec_lo[src2] >> (k * 16u)) & 0xffffULL);
          b[k + 4u] = (uint16_t)((st->vec_hi[src2] >> (k * 16u)) & 0xffffULL);
        }
        if (fm == 92u) {
          for (uint32_t k = 0u; k < 8u; ++k) {
            const int32_t sa = (int32_t)(int16_t)a[k];
            const int32_t sb = (int32_t)(int16_t)b[k];
            const int32_t p = sa * sb; // fits in int32_t: max 32768^2 = 2^30
            const int32_t q14 = (p >= 0) ? (p / 16384) : -(((-p) + 16383) / 16384);
            const int32_t t = q14 + 1;
            const int32_t q1 = (t >= 0) ? (t / 2) : -(((-t) + 1) / 2);
            o[k] = (uint16_t)(q1 & 0xffff);
          }
        } else {
          const int is_sub = (fm == 94u);
          for (uint32_t k = 0u; k < 8u; ++k) {
            const uint16_t *p = (k < 4u) ? a : b;
            const uint32_t idx = (k < 4u) ? (k * 2u) : ((k - 4u) * 2u);
            const int32_t lhs = (int32_t)(int16_t)p[idx];
            const int32_t rhs = (int32_t)(int16_t)p[idx + 1u];
            int32_t s = is_sub ? (lhs - rhs) : (lhs + rhs);
            if (s > 32767) s = 32767;
            if (s < -32768) s = -32768;
            o[k] = (uint16_t)(s & 0xffff);
          }
        }
        rlo = 0ULL; rhi = 0ULL;
        for (uint32_t k = 0u; k < 4u; ++k) {
          rlo |= ((uint64_t)o[k]) << (k * 16u);
          rhi |= ((uint64_t)o[k + 4u]) << (k * 16u);
        }
      } else if (fm >= 86u) {
        uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        const uint32_t a0 = (uint32_t)(st->vec_lo[src] & 0xffffffffULL);
        const uint32_t a1 = (uint32_t)(st->vec_lo[src] >> 32u);
        const uint32_t a2 = (uint32_t)(st->vec_hi[src] & 0xffffffffULL);
        const uint32_t a3 = (uint32_t)(st->vec_hi[src] >> 32u);
        if (fm == 86u) {
          rlo = (uint64_t)sha_rotl32(a0, 30u);
          rhi = 0ULL;
        } else {
          lerr = vec_ensure_loaded(st, src2);
          if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
          const uint32_t b0 = (uint32_t)(st->vec_lo[src2] & 0xffffffffULL);
          const uint32_t b1 = (uint32_t)(st->vec_lo[src2] >> 32u);
          const uint32_t b2 = (uint32_t)(st->vec_hi[src2] & 0xffffffffULL);
          const uint32_t b3 = (uint32_t)(st->vec_hi[src2] >> 32u);
          uint32_t o0, o1, o2, o3;
          if (fm == 87u) {
            const uint32_t t0 = a0 ^ b1, t1 = a1 ^ b2, t2 = a2 ^ b3, t3 = a3;
            o0 = sha_rotl32(t0, 1u); o1 = sha_rotl32(t1, 1u); o2 = sha_rotl32(t2, 1u);
            o3 = sha_rotl32(t3, 1u) ^ sha_rotl32(t0, 2u);
          } else if (fm == 88u) {
            o0 = a0 + sha256_sig0_w(a1); o1 = a1 + sha256_sig0_w(a2);
            o2 = a2 + sha256_sig0_w(a3); o3 = a3 + sha256_sig0_w(b0);
          } else {
            o0 = a1 + sha256_sig1_w(b2); o1 = a2 + sha256_sig1_w(b3);
            o2 = a3 + sha256_sig1_w(o0); o3 = b0 + sha256_sig1_w(o1);
          }
          rlo = (uint64_t)o0 | ((uint64_t)o1 << 32u);
          rhi = (uint64_t)o2 | ((uint64_t)o3 << 32u);
        }
      } else if (fm >= 64u) {
        if (fm == 69u) {
          rlo = st->slots[src];
          rhi = st->slots[src2];
        } else if (fm >= 70u) {
          uint32_t lerr = vec_ensure_loaded(st, src);
          if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
          lerr = vec_ensure_loaded(st, src2);
          if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
          const uint8_t chosen = eval_jcc((uint8_t)(fm - 70u), st->sf, st->zf, st->cf, st->of, pf_from_raw(st->pf_raw)) ? src : src2;
          rlo = st->vec_lo[chosen];
          rhi = st->vec_hi[chosen];
          if (width == 4u) { rlo &= 0xffffffffULL; rhi = 0ULL; }
          else if (width == 8u) { rhi = 0ULL; }
        } else {
          uint32_t lerr = vec_ensure_loaded(st, src);
          if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
          uint8_t s[16], k[16], o[16];
          write_u64_le(s, st->vec_lo[src]);
          write_u64_le(s + 8u, st->vec_hi[src]);
          if (fm == 64u) {
            for (uint32_t i = 0u; i < 16u; ++i) o[i] = s[i];
            aes_inv_mix_columns(o);
          } else {
            lerr = vec_ensure_loaded(st, src2);
            if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
            write_u64_le(k, st->vec_lo[src2]);
            write_u64_le(k + 8u, st->vec_hi[src2]);
            const int inv = (fm == 67u || fm == 68u);
            const int mix = (fm == 65u || fm == 67u);
            aes_sub_shift_round(o, s, inv, mix);
            for (uint32_t i = 0u; i < 16u; ++i) o[i] ^= k[i];
          }
          rlo = read_u64_le(o);
          rhi = read_u64_le(o + 8u);
        }
      } else if (fm >= 58u) {
        uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        if (fm != 59u) {
          lerr = vec_ensure_loaded(st, src2);
          if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        }
        if (fm >= 60u) {
          const uint64_t a = (fm & 1u) ? st->vec_hi[src] : st->vec_lo[src];
          const uint64_t b = ((fm >> 1) & 1u) ? st->vec_hi[src2] : st->vec_lo[src2];
          uint64_t plo = 0u, phi = 0u;
          for (uint32_t bit = 0u; bit < 64u; ++bit) {
            if ((b >> bit) & 1ULL) {
              plo ^= (a << bit);
              if (bit > 0u) phi ^= (a >> (64u - bit));
            }
          }
          rlo = plo;
          rhi = phi;
        } else if (fm == 58u) {
          const uint64_t mask = width_mask(width);
          const uint32_t wbits = (uint32_t)width * 8u;
          const uint32_t pairs = (uint32_t)(8u / width);
          const uint64_t al = st->vec_lo[src], ah = st->vec_hi[src];
          const uint64_t bl = st->vec_lo[src2], bh = st->vec_hi[src2];
          rlo = 0u; rhi = 0u;
          for (uint32_t i = 0u; i < pairs; ++i) {
            const uint32_t i0 = 2u * i, i1 = 2u * i + 1u;
            const uint64_t a0 = (i0 * wbits < 64u) ? ((al >> (i0 * wbits)) & mask) : ((ah >> (i0 * wbits - 64u)) & mask);
            const uint64_t a1 = (i1 * wbits < 64u) ? ((al >> (i1 * wbits)) & mask) : ((ah >> (i1 * wbits - 64u)) & mask);
            const uint64_t b0 = (i0 * wbits < 64u) ? ((bl >> (i0 * wbits)) & mask) : ((bh >> (i0 * wbits - 64u)) & mask);
            const uint64_t b1 = (i1 * wbits < 64u) ? ((bl >> (i1 * wbits)) & mask) : ((bh >> (i1 * wbits - 64u)) & mask);
            rlo |= (((a0 + a1) & mask) << (i * wbits));
            rhi |= (((b0 + b1) & mask) << (i * wbits));
          }
        } else {
          uint8_t ab[16], db[16];
          write_u64_le(ab, st->vec_lo[src]);
          write_u64_le(ab + 8u, st->vec_hi[src]);
          for (uint32_t k = 0u; k < 16u; ++k) db[k] = 0u;
          const uint8_t sw = (uint8_t)(width * 2u);
          const uint32_t n = (uint32_t)(8u / width);
          const int64_t smin = (width == 1u) ? -128 : -32768;
          const int64_t smax = (width == 1u) ? 127 : 32767;
          const uint64_t dmask = width_mask(width);
          for (uint32_t i = 0u; i < n; ++i) {
            uint64_t ua = 0u;
            for (uint32_t k = 0u; k < (uint32_t)sw; ++k) ua |= ((uint64_t)ab[i * sw + k]) << (k * 8u);
            int64_t sa = (int64_t)sign_extend_val(ua, sw);
            if (sa < smin) sa = smin;
            else if (sa > smax) sa = smax;
            const uint64_t o = ((uint64_t)sa) & dmask;
            for (uint32_t k = 0u; k < (uint32_t)width; ++k) db[i * width + k] = (uint8_t)((o >> (k * 8u)) & 0xffu);
          }
          rlo = read_u64_le(db);
          rhi = read_u64_le(db + 8u);
        }
      } else if (fm >= 40u) {
        uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        const int two_src = (fm >= 44u && fm <= 49u) || (fm >= 51u && fm <= 53u);
        if (two_src) {
          lerr = vec_ensure_loaded(st, src2);
          if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        }
        uint8_t ab[16], bb[16], db[16];
        write_u64_le(ab, st->vec_lo[src]);
        write_u64_le(ab + 8u, st->vec_hi[src]);
        if (two_src) {
          write_u64_le(bb, st->vec_lo[src2]);
          write_u64_le(bb + 8u, st->vec_hi[src2]);
        }
        for (uint32_t k = 0u; k < 16u; ++k) db[k] = 0u;
        if (fm <= 52u) {
          const uint8_t sw = (uint8_t)(width / 2u);
          const uint64_t smask = width_mask(sw);
          const uint64_t dmask = width_mask(width);
          const uint32_t n = (uint32_t)(16u / width);
          for (uint32_t i = 0u; i < n; ++i) {
            uint64_t o = 0u;
            if (fm <= 49u) {
              const uint32_t idx = ((fm == 41u || fm == 43u || fm == 45u || fm == 47u || fm == 49u) ? n : 0u) + i;
              uint64_t ua = 0u, ub = 0u;
              for (uint32_t k = 0u; k < (uint32_t)sw; ++k) ua |= ((uint64_t)ab[idx * sw + k]) << (k * 8u);
              ua &= smask;
              if (two_src) {
                for (uint32_t k = 0u; k < (uint32_t)sw; ++k) ub |= ((uint64_t)bb[idx * sw + k]) << (k * 8u);
                ub &= smask;
              }
              if (fm == 40u || fm == 41u) o = sign_extend_val(ua, sw) & dmask;
              else if (fm == 42u || fm == 43u) o = ua;
              else if (fm == 44u || fm == 45u) o = ((uint64_t)((int64_t)sign_extend_val(ua, sw) * (int64_t)sign_extend_val(ub, sw))) & dmask;
              else if (fm == 46u || fm == 47u) o = (ua * ub) & dmask;
              else o = (ua >= ub) ? (ua - ub) : (ub - ua);
            } else {
              uint64_t u0 = 0u, u1 = 0u, acc = 0u;
              for (uint32_t k = 0u; k < (uint32_t)sw; ++k) {
                u0 |= ((uint64_t)ab[(2u * i) * sw + k]) << (k * 8u);
                u1 |= ((uint64_t)ab[(2u * i + 1u) * sw + k]) << (k * 8u);
              }
              if (two_src) {
                for (uint32_t k = 0u; k < (uint32_t)width; ++k) acc |= ((uint64_t)bb[i * width + k]) << (k * 8u);
              }
              if (fm == 52u) o = (u0 + u1 + acc) & dmask;
              else o = ((uint64_t)((int64_t)sign_extend_val(u0, sw) + (int64_t)sign_extend_val(u1, sw)) + acc) & dmask;
            }
            for (uint32_t k = 0u; k < (uint32_t)width; ++k) db[i * width + k] = (uint8_t)((o >> (k * 8u)) & 0xffu);
          }
        } else if (fm == 53u) {
          const uint64_t mask = width_mask(width);
          const uint32_t n = (uint32_t)(16u / width);
          for (uint32_t i = 0u; i < n; ++i) {
            uint64_t ua = 0u, ub = 0u;
            for (uint32_t k = 0u; k < (uint32_t)width; ++k) {
              ua |= ((uint64_t)ab[i * width + k]) << (k * 8u);
              ub |= ((uint64_t)bb[i * width + k]) << (k * 8u);
            }
            if ((ua & mask) > (ub & mask)) {
              for (uint32_t k = 0u; k < (uint32_t)width; ++k) db[i * width + k] = 0xffu;
            }
          }
        } else if (fm <= 56u) {
          const uint64_t mask = width_mask(width);
          const uint32_t n = (uint32_t)(16u / width);
          uint64_t acc = 0u;
          for (uint32_t i = 0u; i < n; ++i) {
            uint64_t v = 0u;
            for (uint32_t k = 0u; k < (uint32_t)width; ++k) v |= ((uint64_t)ab[i * width + k]) << (k * 8u);
            v &= mask;
            if (i == 0u) acc = v;
            else if (fm == 54u) acc = (acc + v) & mask;
            else if (fm == 55u) { if (v < acc) acc = v; }
            else { if (v > acc) acc = v; }
          }
          for (uint32_t k = 0u; k < (uint32_t)width; ++k) db[k] = (uint8_t)((acc >> (k * 8u)) & 0xffu);
        } else {
          for (uint32_t i = 0u; i < 16u; ++i) {
            uint8_t v = ab[i], c = 0u;
            while (v) { c = (uint8_t)(c + (v & 1u)); v >>= 1; }
            db[i] = c;
          }
        }
        rlo = read_u64_le(db);
        rhi = read_u64_le(db + 8u);
      } else if (fm >= 27u) {
        uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        if (fm <= 37u) {
          lerr = vec_ensure_loaded(st, src2);
          if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        }
        if (fm == 27u || fm == 28u) {
          // VectorShuffleOps.cpp:235-287: PSHUFB masks with 0x8f; VTBL1 checks idx < 16.
          uint8_t tb[16], ib[16], db[16];
          write_u64_le(tb, st->vec_lo[src]);
          write_u64_le(tb + 8u, st->vec_hi[src]);
          write_u64_le(ib, st->vec_lo[src2]);
          write_u64_le(ib + 8u, st->vec_hi[src2]);
          for (uint32_t k = 0u; k < 16u; ++k) {
            if (fm == 27u) db[k] = (ib[k] & 0x80u) ? 0u : tb[ib[k] & 0x0fu];
            else db[k] = (ib[k] < 16u) ? tb[ib[k]] : 0u;
          }
          rlo = read_u64_le(db);
          rhi = read_u64_le(db + 8u);
        } else if (fm <= 31u) {
          // VectorScalarShiftOps.cpp:96-163: 64-bit unsigned count from vec_lo[src2].
          const uint64_t cnt = st->vec_lo[src2];
          const uint32_t wbits = (uint32_t)width * 8u;
          const uint64_t mask = width_mask(width);
          const uint32_t np = (uint32_t)(8u / width);
          const uint64_t al = st->vec_lo[src], ah = st->vec_hi[src];
          if (fm < 31u && cnt >= (uint64_t)wbits) {
            rlo = 0u;
            rhi = 0u;
          } else {
            const uint32_t sh = (fm == 31u && cnt >= (uint64_t)(wbits - 1u)) ? (wbits - 1u) : (uint32_t)cnt;
            for (uint32_t i = 0u; i < np; ++i) {
              const uint32_t lsh = i * wbits;
              for (int half = 0; half < 2; ++half) {
                const uint64_t ua = ((half ? ah : al) >> lsh) & mask;
                uint64_t o = ua;
                if (sh != 0u) {
                  if (fm == 29u) o = (ua << sh) & mask;
                  else if (fm == 30u) o = ua >> sh;
                  else {
                    const uint64_t sfill = (~0ULL << (wbits - sh)) & mask;
                    o = (ua >> sh) | ((ua >> (wbits - 1u)) ? sfill : 0ULL);
                  }
                }
                if (half) rhi |= (o << lsh); else rlo |= (o << lsh);
              }
            }
          }
        } else if (fm <= 34u) {
          // VectorNarrowOps.cpp:18-165: pair narrow from (src=Lower, src2=Upper).
          const uint8_t sw = (uint8_t)(width * 2u);
          const uint32_t sbits = (uint32_t)sw * 8u;
          const uint32_t wbits = (uint32_t)width * 8u;
          const uint64_t smask = width_mask(sw);
          const uint64_t dmask = width_mask(width);
          const int64_t dsmin = (int64_t)(-(1LL << (wbits - 1u)));
          const int64_t dsmax = (int64_t)((1ULL << (wbits - 1u)) - 1ULL);
          uint8_t sb_lo[16], sb_hi[16], db[16];
          write_u64_le(sb_lo, st->vec_lo[src]);
          write_u64_le(sb_lo + 8u, st->vec_hi[src]);
          write_u64_le(sb_hi, st->vec_lo[src2]);
          write_u64_le(sb_hi + 8u, st->vec_hi[src2]);
          const uint32_t n_half = (uint32_t)(8u / width);
          for (uint32_t half = 0u; half < 2u; ++half) {
            const uint8_t *sp = half ? sb_hi : sb_lo;
            for (uint32_t i = 0u; i < n_half; ++i) {
              uint64_t us = 0u;
              for (uint32_t k = 0u; k < (uint32_t)sw; ++k) {
                us |= ((uint64_t)sp[i * sw + k]) << (k * 8u);
              }
              us &= smask;
              const int64_t ss = (int64_t)sign_extend_val(us, sw);
              uint64_t o = 0u;
              if (fm == 32u) o = (uint64_t)(ss < dsmin ? dsmin : ss > dsmax ? dsmax : ss) & dmask;
              else if (fm == 33u) o = (ss < 0) ? 0ULL : ((uint64_t)ss > dmask ? dmask : (uint64_t)ss);
              else o = (us > dmask) ? dmask : us;
              (void)sbits;
              for (uint32_t k = 0u; k < (uint32_t)width; ++k) {
                db[(half * n_half + i) * width + k] = (uint8_t)((o >> (k * 8u)) & 0xffu);
              }
            }
          }
          rlo = read_u64_le(db);
          rhi = read_u64_le(db + 8u);
        } else if (fm <= 37u) {
          const uint64_t al = st->vec_lo[src], ah = st->vec_hi[src];
          const uint64_t bl = st->vec_lo[src2], bh = st->vec_hi[src2];
          const uint32_t wbits = (uint32_t)width * 8u;
          const uint64_t mask = width_mask(width);
          const uint32_t np = (uint32_t)(8u / width);
          for (uint32_t i = 0u; i < np; ++i) {
            const uint32_t sh = i * wbits;
            for (int half = 0; half < 2; ++half) {
              const uint64_t ua = ((half ? ah : al) >> sh) & mask;
              const uint64_t ub = ((half ? bh : bl) >> sh) & mask;
              uint64_t o = 0u;
              if (fm == 35u) {
                const int64_t sa = (int64_t)sign_extend_val(ua, width);
                const int64_t sb = (int64_t)sign_extend_val(ub, width);
                o = (((uint64_t)(sa * sb)) >> wbits) & mask;
              } else if (fm == 36u) {
                o = ((ua * ub) >> wbits) & mask;
              } else {
                o = (ua + ub + 1ULL) >> 1;
              }
              if (half) rhi |= (o << sh); else rlo |= (o << sh);
            }
          }
        } else {
          // VectorShuffleOps.cpp:94-108,337-338: VREV32 (grp=4) / VREV64 (grp=8).
          uint8_t sb[16], db[16];
          write_u64_le(sb, st->vec_lo[src]);
          write_u64_le(sb + 8u, st->vec_hi[src]);
          const uint32_t grp = (fm == 38u) ? 4u : 8u;
          const uint32_t epg = grp / (uint32_t)width;
          for (uint32_t g = 0u; g < 16u / grp; ++g) {
            for (uint32_t e = 0u; e < epg; ++e) {
              const uint32_t dst_off = g * grp + e * width;
              const uint32_t src_off = g * grp + (epg - 1u - e) * width;
              for (uint32_t k = 0u; k < (uint32_t)width; ++k) db[dst_off + k] = sb[src_off + k];
            }
          }
          rlo = read_u64_le(db);
          rhi = read_u64_le(db + 8u);
        }
      } else if (fm >= 15u) {
        uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        lerr = vec_ensure_loaded(st, src2);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        if (fm <= 18u) {
          // Exact mirror of VectorShuffleOps.cpp:66-88 (MakeLaneShuffle(16, width, Kind)).
          uint8_t ab[16], bb[16], db[16];
          write_u64_le(ab, st->vec_lo[src]);
          write_u64_le(ab + 8u, st->vec_hi[src]);
          write_u64_le(bb, st->vec_lo[src2]);
          write_u64_le(bb + 8u, st->vec_hi[src2]);
          const uint32_t n = (uint32_t)(16u / width);
          for (uint32_t o = 0u; o < n; ++o) {
            uint32_t sl = 0u;
            int from_hi = 0;
            if (fm == 15u || fm == 16u) {
              from_hi = (o >= n / 2u);
              sl = (o % (n / 2u)) * 2u + ((fm == 16u) ? 1u : 0u);
            } else {
              from_hi = (int)(o & 1u);
              sl = (o / 2u) * 2u + ((fm == 18u) ? 1u : 0u);
            }
            const uint8_t *sp = from_hi ? (bb + sl * width) : (ab + sl * width);
            for (uint32_t k = 0u; k < (uint32_t)width; ++k) db[o * width + k] = sp[k];
          }
          rlo = read_u64_le(db);
          rhi = read_u64_le(db + 8u);
        } else {
          const uint64_t al = st->vec_lo[src], ah = st->vec_hi[src];
          const uint64_t bl = st->vec_lo[src2], bh = st->vec_hi[src2];
          const uint32_t wbits = (uint32_t)width * 8u;
          const uint64_t mask = width_mask(width);
          const uint64_t smin = 1ULL << (wbits - 1u);
          const uint64_t smax = smin - 1ULL;
          const uint32_t np = (uint32_t)(8u / width);
          for (uint32_t i = 0u; i < np; ++i) {
            const uint32_t sh = i * wbits;
            const uint64_t ual = (al >> sh) & mask, ubl = (bl >> sh) & mask;
            const uint64_t uah = (ah >> sh) & mask, ubh = (bh >> sh) & mask;
            uint64_t ol = 0u, oh = 0u;
            for (int half = 0; half < 2; ++half) {
              const uint64_t ua = half ? uah : ual;
              const uint64_t ub = half ? ubh : ubl;
              uint64_t o = 0u;
              if (fm == 19u) {
                o = (ua * ub) & mask;
              } else if (fm == 20u) {
                const uint64_t s = (ua + ub) & mask;
                o = (s < ua) ? mask : s;
              } else if (fm == 21u) {
                o = (ua < ub) ? 0ULL : (ua - ub);
              } else if (fm == 22u) {
                const int64_t sa = (int64_t)sign_extend_val(ua, width);
                const int64_t sb = (int64_t)sign_extend_val(ub, width);
                const uint64_t s = (ua + ub) & mask;
                const int64_t ss = (int64_t)sign_extend_val(s, width);
                if (sa > 0 && sb > 0 && ss < 0) o = smax;
                else if (sa < 0 && sb < 0 && ss >= 0) o = smin;
                else o = s;
              } else if (fm == 23u) {
                const int64_t sa = (int64_t)sign_extend_val(ua, width);
                const int64_t sb = (int64_t)sign_extend_val(ub, width);
                const uint64_t d = (ua - ub) & mask;
                const int64_t sd = (int64_t)sign_extend_val(d, width);
                if (sa >= 0 && sb < 0 && sd < 0) o = smax;
                else if (sa < 0 && sb > 0 && sd >= 0) o = smin;
                else o = d;
              } else if (fm == 24u) {
                o = (ub >= wbits) ? 0ULL : ((ua << ub) & mask);
              } else if (fm == 25u) {
                o = (ub >= wbits) ? 0ULL : (ua >> ub);
              } else {
                const uint32_t c = (ub >= (uint64_t)(wbits - 1u)) ? (wbits - 1u) : (uint32_t)ub;
                if (c == 0u) o = ua;
                else {
                  const uint64_t sfill = (~0ULL << (wbits - c)) & mask;
                  o = (ua >> c) | ((ua >> (wbits - 1u)) ? sfill : 0ULL);
                }
              }
              if (half) oh = o; else ol = o;
            }
            rlo |= (ol << sh);
            rhi |= (oh << sh);
          }
        }
      } else if (fm == 7u || fm == 8u || fm == 11u) {
        uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        lerr = vec_ensure_loaded(st, src2);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        const uint64_t al = st->vec_lo[src], ah = st->vec_hi[src];
        const uint64_t bl = st->vec_lo[src2], bh = st->vec_hi[src2];
        if (fm == 11u) {
          rlo = al | ~bl;
          rhi = ah | ~bh;
        } else {
          const uint64_t mask = width_mask(width);
          const uint32_t np = (uint32_t)(8u / width);
          for (uint32_t i = 0u; i < np; ++i) {
            const uint32_t sh = i * (uint32_t)width * 8u;
            const uint64_t ul = (al >> sh) & mask, vl = (bl >> sh) & mask;
            const uint64_t uh = (ah >> sh) & mask, vh = (bh >> sh) & mask;
            int cl = 0, ch = 0;
            if (fm == 7u) { cl = (ul == vl); ch = (uh == vh); }
            else {
              cl = ((int64_t)sign_extend_val(ul, width) > (int64_t)sign_extend_val(vl, width));
              ch = ((int64_t)sign_extend_val(uh, width) > (int64_t)sign_extend_val(vh, width));
            }
            if (cl) rlo |= (mask << sh);
            if (ch) rhi |= (mask << sh);
          }
        }
      } else {
        const uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        const uint64_t al = st->vec_lo[src], ah = st->vec_hi[src];
        if (fm == 12u) {
          rlo = ~al;
          rhi = ~ah;
        } else {
          const uint64_t mask = width_mask(width);
          const uint32_t np = (uint32_t)(8u / width);
          for (uint32_t i = 0u; i < np; ++i) {
            const uint32_t sh = i * (uint32_t)width * 8u;
            const uint64_t ul = (al >> sh) & mask, uh = (ah >> sh) & mask;
            const int64_t sl = (int64_t)sign_extend_val(ul, width);
            const int64_t shv = (int64_t)sign_extend_val(uh, width);
            uint64_t ol = 0u, oh = 0u;
            if (fm == 9u) { ol = (sl > 0) ? mask : 0u; oh = (shv > 0) ? mask : 0u; }
            else if (fm == 10u) { ol = (sl < 0) ? mask : 0u; oh = (shv < 0) ? mask : 0u; }
            else if (fm == 13u) { ol = (0ULL - ul) & mask; oh = (0ULL - uh) & mask; }
            else { ol = (sl < 0 ? (0ULL - ul) : ul) & mask; oh = (shv < 0 ? (0ULL - uh) : uh) & mask; }
            rlo |= (ol << sh);
            rhi |= (oh << sh);
          }
        }
      }
      const uint32_t dbit = 1u << dst;
      st->vec_lo[dst] = rlo;
      st->vec_hi[dst] = rhi;
      st->vec_loaded_mask |= dbit;
      if (dst < 16u) st->vec_dirty_mask |= dbit;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_SHIFT_I: {
      // fm=0..2: VectorShiftOps.cpp:114-180; fm=3..10: Narrow/Rounded/Sat/SignedWiden shifts.
      uint32_t lerr = vec_ensure_loaded(st, src);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      const uint32_t raw_sh = (uint32_t)imm;
      uint64_t rlo = 0u, rhi = 0u;
      if (fm == 11u) {
        // Exact mirror of AESCryptoOps.cpp:271-301 (VAESKeyGenAssist).
        uint8_t s[16], o[16];
        write_u64_le(s, st->vec_lo[src]);
        write_u64_le(s + 8u, st->vec_hi[src]);
        static const uint8_t sw[16] = {4, 5, 6, 7, 5, 6, 7, 4, 12, 13, 14, 15, 13, 14, 15, 12};
        for (uint32_t i = 0u; i < 16u; ++i) o[i] = aes_sbox_lookup(s[sw[i]]);
        o[4] = (uint8_t)(o[4] ^ (uint8_t)raw_sh);
        o[12] = (uint8_t)(o[12] ^ (uint8_t)raw_sh);
        rlo = read_u64_le(o);
        rhi = read_u64_le(o + 8u);
      } else if (fm <= 2u) {
        const uint32_t wbits = (uint32_t)width * 8u;
        const uint64_t mask = width_mask(width);
        const uint32_t np = (uint32_t)(8u / width);
        const uint64_t al = st->vec_lo[src], ah = st->vec_hi[src];
        if (fm < 2u && raw_sh >= wbits) {
          rlo = 0u;
          rhi = 0u;
        } else {
          const uint32_t sh = (fm == 2u && raw_sh >= wbits) ? (wbits - 1u) : raw_sh;
          for (uint32_t i = 0u; i < np; ++i) {
            const uint32_t lsh = i * wbits;
            const uint64_t el = (al >> lsh) & mask;
            const uint64_t eh = (ah >> lsh) & mask;
            uint64_t ol = 0u, oh = 0u;
            if (sh == 0u) {
              ol = el; oh = eh;
            } else if (fm == 0u) {
              ol = (el << sh) & mask; oh = (eh << sh) & mask;
            } else if (fm == 1u) {
              ol = el >> sh; oh = eh >> sh;
            } else {
              const uint64_t sfill = (~0ULL << (wbits - sh)) & mask;
              ol = (el >> sh) | ((el >> (wbits - 1u)) ? sfill : 0ULL);
              oh = (eh >> sh) | ((eh >> (wbits - 1u)) ? sfill : 0ULL);
            }
            rlo |= (ol << lsh);
            rhi |= (oh << lsh);
          }
        }
      } else if (fm >= 3u && fm <= 6u) {
        const uint8_t sw = (uint8_t)(width * 2u);
        const uint32_t swbits = (uint32_t)sw * 8u;
        const uint64_t smask = width_mask(sw);
        const uint64_t dmask = width_mask(width);
        const uint32_t n = (uint32_t)(8u / width);
        uint8_t ab[16], bb[16], db[16];
        write_u64_le(ab, st->vec_lo[src]);
        write_u64_le(ab + 8u, st->vec_hi[src]);
        for (uint32_t k = 0u; k < 16u; ++k) db[k] = 0u;
        if (fm == 4u || fm == 6u) {
          lerr = vec_ensure_loaded(st, src2);
          if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
          write_u64_le(bb, st->vec_lo[src2]);
          write_u64_le(bb + 8u, st->vec_hi[src2]);
        }
        if (fm == 4u) {
          for (uint32_t k = 0u; k < 8u; ++k) db[k] = ab[k];
        }
        for (uint32_t half = 0u; half < 2u; ++half) {
          if (fm == 4u && half == 0u) continue;
          if ((fm == 3u || fm == 5u) && half == 1u) continue;
          const uint8_t *inb = ((fm == 4u || fm == 6u) && half == 1u) ? bb : ab;
          for (uint32_t i = 0u; i < n; ++i) {
            uint64_t x = 0u;
            for (uint32_t k = 0u; k < (uint32_t)sw; ++k) x |= ((uint64_t)inb[i * sw + k]) << (k * 8u);
            x &= smask;
            uint64_t o = (raw_sh == swbits) ? 0u : (x >> raw_sh);
            if (fm == 5u || fm == 6u) o = (o + ((x >> (raw_sh - 1u)) & 1ULL));
            o &= dmask;
            for (uint32_t k = 0u; k < (uint32_t)width; ++k) db[half * 8u + i * width + k] = (uint8_t)((o >> (k * 8u)) & 0xffu);
          }
        }
        rlo = read_u64_le(db);
        rhi = read_u64_le(db + 8u);
      } else if (fm == 7u || fm == 8u) {
        const uint32_t wbits = (uint32_t)width * 8u;
        const uint64_t mask = width_mask(width);
        const uint32_t n = (uint32_t)(16u / width);
        const uint64_t smin = (width == 8u) ? 0x8000000000000000ULL : (1ULL << (wbits - 1u));
        const uint64_t smax = (width == 8u) ? 0x7fffffffffffffffULL : ((1ULL << (wbits - 1u)) - 1ULL);
        uint8_t ab[16], db[16];
        write_u64_le(ab, st->vec_lo[src]);
        write_u64_le(ab + 8u, st->vec_hi[src]);
        for (uint32_t i = 0u; i < n; ++i) {
          uint64_t x = 0u;
          for (uint32_t k = 0u; k < (uint32_t)width; ++k) x |= ((uint64_t)ab[i * width + k]) << (k * 8u);
          x &= mask;
          uint64_t o = 0u;
          if (fm == 7u) {
            if (raw_sh == wbits) {
              o = 0u;
            } else {
              const uint64_t sx = sign_extend_val(x, width);
              const uint64_t ashr = (sx >> raw_sh) | ((sx >> 63u) ? (~0ULL << (64u - raw_sh)) : 0ULL);
              const uint64_t rem = sx & ((1ULL << raw_sh) - 1ULL);
              const uint64_t half = 1ULL << (raw_sh - 1u);
              o = (ashr + ((rem >= half) ? 1ULL : 0ULL)) & mask;
            }
          } else {
            if (raw_sh == 0u) {
              o = x;
            } else {
              const uint64_t sx = sign_extend_val(x, width);
              const uint64_t sh = sign_extend_val((x << raw_sh) & mask, width);
              const uint64_t rev = (sh >> raw_sh) | ((sh >> 63u) ? (~0ULL << (64u - raw_sh)) : 0ULL);
              o = (rev != sx) ? ((sx >> 63u) ? smin : smax) : (sh & mask);
            }
          }
          for (uint32_t k = 0u; k < (uint32_t)width; ++k) db[i * width + k] = (uint8_t)((o >> (k * 8u)) & 0xffu);
        }
        rlo = read_u64_le(db);
        rhi = read_u64_le(db + 8u);
      } else {
        const uint8_t sw = (uint8_t)(width / 2u);
        const uint64_t dmask = width_mask(width);
        const uint32_t n = (uint32_t)(16u / width);
        const uint32_t base = (fm == 10u) ? n : 0u;
        uint8_t ab[16], db[16];
        write_u64_le(ab, st->vec_lo[src]);
        write_u64_le(ab + 8u, st->vec_hi[src]);
        for (uint32_t i = 0u; i < n; ++i) {
          uint64_t ua = 0u;
          for (uint32_t k = 0u; k < (uint32_t)sw; ++k) ua |= ((uint64_t)ab[(base + i) * sw + k]) << (k * 8u);
          const uint64_t o = ((sign_extend_val(ua, sw) & dmask) << raw_sh) & dmask;
          for (uint32_t k = 0u; k < (uint32_t)width; ++k) db[i * width + k] = (uint8_t)((o >> (k * 8u)) & 0xffu);
        }
        rlo = read_u64_le(db);
        rhi = read_u64_le(db + 8u);
      }
      const uint32_t dbit = 1u << dst;
      st->vec_lo[dst] = rlo;
      st->vec_hi[dst] = rhi;
      st->vec_loaded_mask |= dbit;
      if (dst < 16u) st->vec_dirty_mask |= dbit;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_CRC32: {
      if (fm == 1u) {
        // Exact mirror of MoveOps.cpp:183-215 (OP_RBIT 32/64-bit, zero flags).
        uint64_t v = (width == 4u) ? (st->slots[src] & 0xffffffffULL) : st->slots[src];
        v = ((v >> 1u) & 0x5555555555555555ULL) | ((v & 0x5555555555555555ULL) << 1u);
        v = ((v >> 2u) & 0x3333333333333333ULL) | ((v & 0x3333333333333333ULL) << 2u);
        v = ((v >> 4u) & 0x0f0f0f0f0f0f0f0fULL) | ((v & 0x0f0f0f0f0f0f0f0fULL) << 4u);
        v = ((v >> 8u) & 0x00ff00ff00ff00ffULL) | ((v & 0x00ff00ff00ff00ffULL) << 8u);
        v = ((v >> 16u) & 0x0000ffff0000ffffULL) | ((v & 0x0000ffff0000ffffULL) << 16u);
        v = (v >> 32u) | (v << 32u);
        st->slots[dst] = (width == 4u) ? (v >> 32u) : v;
        return (uint32_t)WAFEX_CIR3_OK;
      }
      // Exact mirror of ChecksumOps.cpp:50-80 (CRC32C reflected polynomial 0x82f63b78).
      uint32_t crc = (uint32_t)(st->slots[src] & 0xffffffffULL);
      uint64_t data = st->slots[src2] & width_mask(width);
      for (uint32_t byte_i = 0u; byte_i < (uint32_t)width; ++byte_i) {
        crc ^= (uint32_t)(data & 0xffULL);
        data >>= 8u;
        for (uint32_t bit = 0u; bit < 8u; ++bit) {
          const uint32_t mask = (uint32_t)(0u - (crc & 1u));
          crc = (crc >> 1u) ^ (0x82f63b78u & mask);
        }
      }
      st->slots[dst] = (uint64_t)crc;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_CAS_PAIR: {
      // Exact mirror of AtomicPairOps.cpp (OP_CASPAIR 32/64-bit halves, zero flags).
      const uint64_t mask = width_mask(width);
      if (fm == 0u) {
        st->caspair_des_lo = st->slots[src] & mask;
        st->caspair_des_hi = st->slots[src2] & mask;
        st->caspair_width = width;
        st->caspair_armed = 1u;
        return (uint32_t)WAFEX_CIR3_OK;
      }
      if (st->caspair_armed == 0u || st->caspair_width != width) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      }
      const uint64_t ea = st->slots[src];
      if (ea > UINT64_MAX - (uint64_t)width) return (uint32_t)WAFEX_CIR3_ERR_BAD_EA;
      const uint64_t ea_hi = ea + (uint64_t)width;
      if (!is_canonical_same_page_ea(ea, width) || !is_canonical_same_page_ea(ea_hi, width)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_EA;
      }
      const uint16_t rsv = read_u16_le(rec + 6);
      const uint8_t exp_lo_slot = (uint8_t)((rsv >> 8) & 0x3fu);
      const uint8_t exp_hi_slot = (uint8_t)(rsv & 0x3fu);
      const uint64_t exp_lo = st->slots[exp_lo_slot] & mask;
      const uint64_t exp_hi = st->slots[exp_hi_slot] & mask;
      const uint64_t des_lo = st->caspair_des_lo & mask;
      const uint64_t des_hi = st->caspair_des_hi & mask;
      uint64_t raw_lo = 0u, raw_hi = 0u;
      uint32_t err = shadow_load_with_forward(st, ea, width, mem_ops, &raw_lo);
      if (err != (uint32_t)WAFEX_CIR3_OK) return err;
      err = shadow_load_with_forward(st, ea_hi, width, mem_ops, &raw_hi);
      if (err != (uint32_t)WAFEX_CIR3_OK) return err;
      // Always probe write permission on BOTH halves even on mismatch (x86 LOCK CMPXCHG8B/16B).
      if (mem_ops->probe_write(mem_ops->ctx, ea, width) != 0) {
        return (uint32_t)WAFEX_CIR3_ERR_MEM_PROBE_FAULT;
      }
      if (mem_ops->probe_write(mem_ops->ctx, ea_hi, width) != 0) {
        return (uint32_t)WAFEX_CIR3_ERR_MEM_PROBE_FAULT;
      }
      const uint64_t old_lo = raw_lo & mask;
      const uint64_t old_hi = raw_hi & mask;
      if (old_lo == exp_lo && old_hi == exp_hi) {
        if (st->pending_store_count + 2u > (uint32_t)WAFEX_CIR3_MAX_STORES) {
          return (uint32_t)WAFEX_CIR3_ERR_MULTI_STORE;
        }
        if (!mem_ops->read) {
          return (uint32_t)WAFEX_CIR3_ERR_NO_MEM_OPS;
        }
          st->store_ea[st->pending_store_count] = ea;
        st->store_width[st->pending_store_count] = width;
        st->store_val[st->pending_store_count] = des_lo;
        st->pending_store_count += 1u;
        st->store_ea[st->pending_store_count] = ea_hi;
        st->store_width[st->pending_store_count] = width;
        st->store_val[st->pending_store_count] = des_hi;
        st->pending_store_count += 1u;
      }
      st->slots[dst] = old_lo;
      st->slots[src2] = old_hi;
      st->caspair_armed = 0u;
      st->caspair_width = 0u;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_BSL: {
      const uint8_t mslot = (uint8_t)read_u16_le(rec + 6);
      uint32_t lerr = vec_ensure_loaded(st, src);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      lerr = vec_ensure_loaded(st, src2);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      lerr = vec_ensure_loaded(st, mslot);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      uint64_t rlo = 0u, rhi = 0u;
      if (fm == 0u) {
        rlo = (st->vec_lo[src] & st->vec_lo[mslot]) | (st->vec_lo[src2] & ~st->vec_lo[mslot]);
        rhi = (st->vec_hi[src] & st->vec_hi[mslot]) | (st->vec_hi[src2] & ~st->vec_hi[mslot]);
      } else if (fm >= 1u && fm <= 3u) {
        uint32_t X[4] = {(uint32_t)st->vec_lo[src], (uint32_t)(st->vec_lo[src] >> 32u),
                         (uint32_t)st->vec_hi[src], (uint32_t)(st->vec_hi[src] >> 32u)};
        uint32_t E = (uint32_t)st->vec_lo[src2];
        const uint32_t W[4] = {(uint32_t)st->vec_lo[mslot], (uint32_t)(st->vec_lo[mslot] >> 32u),
                               (uint32_t)st->vec_hi[mslot], (uint32_t)(st->vec_hi[mslot] >> 32u)};
        for (uint32_t r = 0u; r < 4u; ++r) {
          const uint32_t f = (fm == 1u) ? (X[3] ^ (X[1] & (X[2] ^ X[3])))
                           : (fm == 2u) ? (X[1] ^ X[2] ^ X[3])
                           : ((X[1] & X[2]) | (X[1] & X[3]) | (X[2] & X[3]));
          const uint32_t t = E + sha_rotl32(X[0], 5u) + f + W[r];
          E = X[3]; X[3] = X[2]; X[2] = sha_rotl32(X[1], 30u); X[1] = X[0]; X[0] = t;
        }
        rlo = (uint64_t)X[0] | ((uint64_t)X[1] << 32u);
        rhi = (uint64_t)X[2] | ((uint64_t)X[3] << 32u);
      } else if (fm == 4u || fm == 5u) {
        uint32_t X[4], Y[4];
        const uint8_t xs = (fm == 5u) ? src2 : src;
        const uint8_t ys = (fm == 5u) ? src : src2;
        X[0] = (uint32_t)st->vec_lo[xs]; X[1] = (uint32_t)(st->vec_lo[xs] >> 32u);
        X[2] = (uint32_t)st->vec_hi[xs]; X[3] = (uint32_t)(st->vec_hi[xs] >> 32u);
        Y[0] = (uint32_t)st->vec_lo[ys]; Y[1] = (uint32_t)(st->vec_lo[ys] >> 32u);
        Y[2] = (uint32_t)st->vec_hi[ys]; Y[3] = (uint32_t)(st->vec_hi[ys] >> 32u);
        const uint32_t W[4] = {(uint32_t)st->vec_lo[mslot], (uint32_t)(st->vec_lo[mslot] >> 32u),
                               (uint32_t)st->vec_hi[mslot], (uint32_t)(st->vec_hi[mslot] >> 32u)};
        for (uint32_t r = 0u; r < 4u; ++r) {
          const uint32_t t = Y[3] + sha256_big_sig1(Y[0]) + sha256_ch(Y[0], Y[1], Y[2]) + W[r];
          const uint32_t nx0 = t + sha256_big_sig0(X[0]) + sha256_maj(X[0], X[1], X[2]);
          const uint32_t ny0 = X[3] + t;
          Y[3] = Y[2]; Y[2] = Y[1]; Y[1] = Y[0]; Y[0] = ny0;
          X[3] = X[2]; X[2] = X[1]; X[1] = X[0]; X[0] = nx0;
        }
        const uint32_t *out = (fm == 4u) ? X : Y;
        rlo = (uint64_t)out[0] | ((uint64_t)out[1] << 32u);
        rhi = (uint64_t)out[2] | ((uint64_t)out[3] << 32u);
      } else if (fm == 6u) {
        uint32_t stw[8] = {
          (uint32_t)(st->vec_hi[src2] >> 32u), (uint32_t)(st->vec_hi[src2] & 0xffffffffULL),
          (uint32_t)(st->vec_hi[src] >> 32u),  (uint32_t)(st->vec_hi[src] & 0xffffffffULL),
          (uint32_t)(st->vec_lo[src2] >> 32u), (uint32_t)(st->vec_lo[src2] & 0xffffffffULL),
          (uint32_t)(st->vec_lo[src] >> 32u),  (uint32_t)(st->vec_lo[src] & 0xffffffffULL)
        };
        const uint32_t W[2] = {(uint32_t)st->vec_lo[mslot], (uint32_t)(st->vec_lo[mslot] >> 32u)};
        for (uint32_t r = 0u; r < 2u; ++r) {
          const uint32_t a = stw[(0u + 8u - r) & 7u], b = stw[(1u + 8u - r) & 7u];
          const uint32_t c = stw[(2u + 8u - r) & 7u], d = stw[(3u + 8u - r) & 7u];
          const uint32_t e = stw[(4u + 8u - r) & 7u], f = stw[(5u + 8u - r) & 7u];
          const uint32_t g = stw[(6u + 8u - r) & 7u], h = stw[(7u + 8u - r) & 7u];
          const uint32_t t1 = h + sha256_big_sig1(e) + sha256_ch(e, f, g) + W[r];
          stw[(3u + 8u - r) & 7u] = d + t1;
          stw[(7u + 8u - r) & 7u] = t1 + sha256_big_sig0(a) + sha256_maj(a, b, c);
        }
        rlo = (uint64_t)stw[3] | ((uint64_t)stw[2] << 32u);
        rhi = (uint64_t)stw[7] | ((uint64_t)stw[6] << 32u);
      } else if (fm == 9u || fm == 10u) {
        // Exact mirror of VectorDotOps.cpp:75-105 (VSDot4 fm=9, VUSDot4 fm=10; rsv=Acc).
        uint8_t v1b[16], v2b[16], ab[16], db[16];
        write_u64_le(v1b, st->vec_lo[src]); write_u64_le(v1b + 8u, st->vec_hi[src]);
        write_u64_le(v2b, st->vec_lo[src2]); write_u64_le(v2b + 8u, st->vec_hi[src2]);
        write_u64_le(ab, st->vec_lo[mslot]); write_u64_le(ab + 8u, st->vec_hi[mslot]);
        for (uint32_t i = 0u; i < 4u; ++i) {
          uint32_t acc = (uint32_t)ab[i*4u] | ((uint32_t)ab[i*4u+1u] << 8u) |
                         ((uint32_t)ab[i*4u+2u] << 16u) | ((uint32_t)ab[i*4u+3u] << 24u);
          for (uint32_t k = 0u; k < 4u; ++k) {
            const int32_t x = (fm == 10u) ? (int32_t)v1b[i*4u+k] : (int32_t)(int8_t)v1b[i*4u+k];
            const int32_t y = (int32_t)(int8_t)v2b[i*4u+k];
            acc += (uint32_t)(x * y);
          }
          db[i*4u]    = (uint8_t)(acc & 0xffu);
          db[i*4u+1u] = (uint8_t)((acc >> 8u) & 0xffu);
          db[i*4u+2u] = (uint8_t)((acc >> 16u) & 0xffu);
          db[i*4u+3u] = (uint8_t)((acc >> 24u) & 0xffu);
        }
        rlo = read_u64_le(db);
        rhi = read_u64_le(db + 8u);
      } else {
        uint8_t s1b[16], s2b[16], idx[16], db[16];
        write_u64_le(s1b, st->vec_lo[src]); write_u64_le(s1b + 8u, st->vec_hi[src]);
        write_u64_le(s2b, st->vec_lo[src2]); write_u64_le(s2b + 8u, st->vec_hi[src2]);
        write_u64_le(idx, st->vec_lo[mslot]); write_u64_le(idx + 8u, st->vec_hi[mslot]);
        for (uint32_t i = 0u; i < 16u; ++i) {
          if (fm == 7u) db[i] = (idx[i] < 16u) ? s1b[idx[i]] : ((idx[i] < 32u) ? s2b[idx[i] - 16u] : 0u);
          else db[i] = (idx[i] < 16u) ? s2b[idx[i]] : s1b[i];
        }
        rlo = read_u64_le(db);
        rhi = read_u64_le(db + 8u);
      }
      const uint32_t dbit = 1u << dst;
      st->vec_lo[dst] = rlo;
      st->vec_hi[dst] = rhi;
      st->vec_loaded_mask |= dbit;
      if (dst < 16u) st->vec_dirty_mask |= dbit;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_ELEM: {
      uint32_t lerr = vec_ensure_loaded(st, src);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      uint8_t db[16];
      const uint32_t dbit = 1u << dst;
      if (fm == 0u) {
        uint8_t sb[16];
        write_u64_le(sb, st->vec_lo[src]);
        write_u64_le(sb + 8u, st->vec_hi[src]);
        const uint32_t soff = (uint32_t)imm * (uint32_t)width;
        for (uint32_t k = 0u; k < 16u; ++k) {
          db[k] = sb[soff + (k % (uint32_t)width)];
        }
      } else {
        lerr = vec_ensure_loaded(st, src2);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        uint8_t sb[16];
        write_u64_le(db, st->vec_lo[src]);
        write_u64_le(db + 8u, st->vec_hi[src]);
        write_u64_le(sb, st->vec_lo[src2]);
        write_u64_le(sb + 8u, st->vec_hi[src2]);
        const uint32_t soff = (uint32_t)read_u16_le(rec + 6) * (uint32_t)width;
        const uint32_t doff = (uint32_t)imm * (uint32_t)width;
        for (uint32_t k = 0u; k < (uint32_t)width; ++k) {
          db[doff + k] = sb[soff + k];
        }
      }
      st->vec_lo[dst] = read_u64_le(db);
      st->vec_hi[dst] = read_u64_le(db + 8u);
      st->vec_loaded_mask |= dbit;
      if (dst < 16u) st->vec_dirty_mask |= dbit;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_EXTR: {
      // Exact mirror of VectorShuffleOps.cpp:195-225: concat [Upper(src), Lower(src2)].
      uint32_t lerr = vec_ensure_loaded(st, src);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      lerr = vec_ensure_loaded(st, src2);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      uint8_t cat[32];
      write_u64_le(cat, st->vec_lo[src]);
      write_u64_le(cat + 8u, st->vec_hi[src]);
      write_u64_le(cat + 16u, st->vec_lo[src2]);
      write_u64_le(cat + 24u, st->vec_hi[src2]);
      const uint32_t start = (uint32_t)imm * (uint32_t)width;
      uint8_t out_b[16];
      for (uint32_t k = 0u; k < 16u; ++k) {
        out_b[k] = (start + k < 32u) ? cat[start + k] : 0u;
      }
      const uint32_t dbit = 1u << dst;
      st->vec_lo[dst] = read_u64_le(out_b);
      st->vec_hi[dst] = read_u64_le(out_b + 8u);
      st->vec_loaded_mask |= dbit;
      if (dst < 16u) st->vec_dirty_mask |= dbit;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_VEC_ADD_I:
    case WAFEX_CIR3_OP_VEC_SUB_I: {
      uint32_t lerr = vec_ensure_loaded(st, src);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      lerr = vec_ensure_loaded(st, src2);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      const int is_sub = (op == (uint8_t)WAFEX_CIR3_OP_VEC_SUB_I);
      const uint64_t al = st->vec_lo[src], ah = st->vec_hi[src];
      const uint64_t bl = st->vec_lo[src2], bh = st->vec_hi[src2];
      uint64_t rlo = 0u, rhi = 0u;
      if (width == 8u) {
        rlo = is_sub ? (al - bl) : (al + bl);
        rhi = is_sub ? (ah - bh) : (ah + bh);
      } else {
        const uint64_t mask = width_mask(width);
        const uint32_t np = (uint32_t)(8u / width);
        for (uint32_t i = 0u; i < np; ++i) {
          const uint32_t sh = i * (uint32_t)width * 8u;
          const uint64_t el = (is_sub ? (((al >> sh) & mask) - ((bl >> sh) & mask))
                                      : (((al >> sh) & mask) + ((bl >> sh) & mask))) & mask;
          const uint64_t eh = (is_sub ? (((ah >> sh) & mask) - ((bh >> sh) & mask))
                                      : (((ah >> sh) & mask) + ((bh >> sh) & mask))) & mask;
          rlo |= (el << sh);
          rhi |= (eh << sh);
        }
      }
      const uint32_t dbit = 1u << dst;
      st->vec_lo[dst] = rlo;
      st->vec_hi[dst] = rhi;
      st->vec_loaded_mask |= dbit;
      if (dst < 16u) st->vec_dirty_mask |= dbit;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_RMIF_NZCV: {
      // Matches FlagOps.cpp:Op_RmifNZCV (RFLAG_NZCV_LOC bits 31..28 = N,Z,!C,V).
      const uint32_t mask4 = (uint32_t)((fm >> 4) & 0x0fu);
      if (mask4 != 0u) {
        const uint32_t rot = (uint32_t)(src2 & 63u);
        const uint64_t val = imm_mode ? imm : st->slots[src];
        const uint64_t rotated = (rot == 0u) ? val : ((val >> rot) | (val << (64u - rot)));
        const uint32_t n4 = (uint32_t)(rotated & 0x0fu);
        if (mask4 & 0x08u) st->sf = (n4 >> 3) & 1u;
        if (mask4 & 0x04u) st->zf = (n4 >> 2) & 1u;
        if (mask4 & 0x02u) st->cf = ((n4 >> 1) & 1u) ^ 1u; // !C -> architectural CF
        if (mask4 & 0x01u) st->of = n4 & 1u;
        st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_EXTR: {
      const uint32_t wbits = (uint32_t)width * 8u;
      const uint64_t mask = width_mask(width);
      const uint32_t lsb = (uint32_t)(fm >> 2);
      const uint64_t lo = st->slots[src] & mask;
      const uint64_t hi = st->slots[src2] & mask;
      st->slots[dst] = (lsb == 0u) ? lo : (((lo >> lsb) | (hi << (wbits - lsb))) & mask);
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_BITTEST: {
      const uint32_t wbits = (uint32_t)width * 8u;
      const uint64_t mask = width_mask(width);
      const uint64_t a = st->slots[src] & mask;
      const uint64_t raw_bit = imm_mode ? imm : st->slots[src2];
      const uint32_t bit = (uint32_t)(raw_bit & (wbits - 1u));
      const uint64_t bmask = 1ULL << bit;
      const uint32_t kind = (fm >> 5) & 0x03u;
      st->cf = (uint32_t)((a >> bit) & 1u);
      st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
      if (!discard_dst) {
        uint64_t res = a;
        if (kind == 1u) res = a | bmask;      // BTS
        else if (kind == 2u) res = a & ~bmask; // BTR
        else if (kind == 3u) res = a ^ bmask;  // BTC
        st->slots[dst] = res & mask;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_MULH: {
      const int is_signed = (fm & 0x20u) != 0u;
      if (width == 4u) {
        const uint32_t u0 = (uint32_t)(st->slots[src] & 0xffffffffULL);
        const uint32_t u1 = (uint32_t)((imm_mode ? imm : st->slots[src2]) & 0xffffffffULL);
        if (!is_signed) {
          st->slots[dst] = ((uint64_t)u0 * (uint64_t)u1) >> 32;
        } else {
          const int64_t p = (int64_t)(int32_t)u0 * (int64_t)(int32_t)u1;
          st->slots[dst] = ((uint64_t)p >> 32) & 0xffffffffULL;
        }
      } else {
        const uint64_t u0 = st->slots[src];
        const uint64_t u1 = imm_mode ? imm : st->slots[src2];
        st->slots[dst] = is_signed ? mulh64(u0, u1) : umulh64(u0, u1);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_BITCOUNT: {
      const uint64_t a = st->slots[src] & width_mask(width);
      const uint32_t kind = (fm >> 5) & 0x03u;
      if (kind == 0u) { // POPCNT (pure-C SWAR, zero libcalls)
        st->slots[dst] = swar_popcnt64(a);
        if ((fm & 0x04u) != 0u) {
          st->zf = (a == 0u) ? 1u : 0u;
          st->sf = 0u; st->cf = 0u; st->of = 0u; st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
          st->pf_raw = 0x01u; st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_PF; // pf_from_raw(0x01) == 0
          st->af_raw = 0u; st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_AF;
        }
      } else if (kind == 1u) { // CTZ (returns wbits on 0)
        st->slots[dst] = (a == 0u) ? ((uint64_t)width * 8ULL) : (uint64_t)__builtin_ctzll(a);
      } else { // BSWAP
        if (width == 2u) {
          st->slots[dst] = (uint64_t)__builtin_bswap16((uint16_t)a);
        } else if (width == 4u) {
          st->slots[dst] = (uint64_t)__builtin_bswap32((uint32_t)a);
        } else {
          st->slots[dst] = __builtin_bswap64(a);
        }
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_LOAD_CTX_FIELD: {
      if (fm == 0u) st->slots[dst] = (st->dirty_flags & WAFEX_CIR_DF_DF) ? st->df_val : (uint64_t)((st->entry_frame[SnapshotFlags + 10] >> 7) & 1u);
      else if (fm == 1u) st->slots[dst] = read_u64_le(st->entry_frame + SnapshotFsBase);
      else if (fm == 2u) st->slots[dst] = read_u64_le(st->entry_frame + SnapshotGsBase);
      else if (fm == 3u) st->slots[dst] = (uint64_t)read_u32_le(st->entry_frame + SnapshotMxcsr);
      else if (fm == 4u) st->slots[dst] = (uint64_t)read_u16_le(st->entry_frame + SnapshotFCW);
      else st->slots[dst] = (uint64_t)st->entry_frame[SnapshotFTW];
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_STORE_DF: {
      st->df_val = imm & 1ULL;
      st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_DF;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_ROTATE_NZCV: {
      const uint32_t wbits = (uint32_t)width * 8u;
      const uint32_t sbit = wbits - 1u;
      const uint64_t mask = width_mask(width);
      const uint64_t a = st->slots[src] & mask;
      const uint32_t raw_cnt =
          (uint32_t)((imm_mode ? imm : st->slots[src2]) & ((width == 8u) ? 63u : 31u));
      const uint32_t cnt = raw_cnt & (wbits - 1u);
      const int is_ror = (fm & 0x20u) != 0u;
      uint64_t res = a;
      if (cnt != 0u) {
        res = is_ror ? (((a >> cnt) | (a << (wbits - cnt))) & mask)
                     : (((a << cnt) | (a >> (wbits - cnt))) & mask);
      }
      if (raw_cnt != 0u) {
        const uint32_t cf = is_ror ? (uint32_t)((res >> sbit) & 1u)
                                   : (uint32_t)(res & 1u);
        st->cf = cf;
        if (raw_cnt == 1u) {
          st->of = is_ror
              ? (uint32_t)(((res >> sbit) ^ (res >> (sbit - 1u))) & 1u)
              : (uint32_t)(((res >> sbit) ^ cf) & 1u);
        }
        st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
      }
      if (!discard_dst) {
        st->slots[dst] = res;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_DIV_REM: {
      const int is_signed = (fm & 0x20u) != 0u;
      const int is_rem = (fm & 0x40u) != 0u;
      const int has_upper = (fm & 0x80u) != 0u;
      if (has_upper) {
        const uint8_t up_slot = (uint8_t)(read_u16_le(rec + 6) & 0x3fu);
        const uint64_t mask = width_mask(width);
        const uint64_t lo = st->slots[src] & mask;
        const uint64_t hi = st->slots[up_slot] & mask;
        const uint64_t d = (imm_mode ? imm : st->slots[src2]) & mask;
        if (d == 0u) return (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT;
        if (!is_signed) {
          if (hi >= d) return (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT;
          if (width == 8u) {
            uint64_t q = 0u, r = 0u;
            if (!udivmod128by64(hi, lo, d, &q, &r)) {
              return (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT;
            }
            st->slots[dst] = is_rem ? r : q;
          } else {
            const uint64_t num = (hi << ((uint32_t)width * 8u)) | lo;
            st->slots[dst] = is_rem ? (num % d) : (num / d);
          }
        } else if (width == 8u) {
          uint64_t q = 0u, r = 0u;
          if (!sdivmod128by64(hi, lo, d, &q, &r)) {
            return (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT;
          }
          st->slots[dst] = is_rem ? r : q;
        } else {
          const uint32_t wbits = (uint32_t)width * 8u;
          const uint32_t dbits = wbits * 2u;
          const uint64_t num_u = (hi << wbits) | lo;
          const uint64_t dsign = (dbits == 64u) ? num_u : (num_u & ((1ULL << dbits) - 1ULL));
          const uint64_t nsign_bit = 1ULL << (dbits - 1u);
          const int64_t snum = (dsign & nsign_bit)
                                   ? (int64_t)(dsign | ~((dbits == 64u) ? ~0ULL : ((1ULL << dbits) - 1ULL)))
                                   : (int64_t)dsign;
          const uint64_t dsign_bit = 1ULL << (wbits - 1u);
          const int64_t sd = (d & dsign_bit) ? (int64_t)(d | ~mask) : (int64_t)d;
          if (snum == (int64_t)UINT64_C(0x8000000000000000) && sd == -1) {
            return (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT;
          }
          const int64_t qmax = (int64_t)(mask >> 1u);
          const int64_t qmin = -qmax - 1;
          const int64_t sq = snum / sd;
          if (sq < qmin || sq > qmax) return (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT;
          const int64_t sr = snum % sd;
          st->slots[dst] = (uint64_t)(is_rem ? sr : sq) & mask;
        }
        return (uint32_t)WAFEX_CIR3_OK;
      }
      if (width == 4u) {
        const uint32_t u0 = (uint32_t)(st->slots[src] & 0xffffffffULL);
        const uint32_t u1 = (uint32_t)((imm_mode ? imm : st->slots[src2]) & 0xffffffffULL);
        if (u1 == 0u) return (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT;
        if (!is_signed) {
          st->slots[dst] = (uint64_t)(is_rem ? (u0 % u1) : (u0 / u1));
        } else {
          const int32_t s0 = (int32_t)u0;
          const int32_t s1 = (int32_t)u1;
          if (s0 == (int32_t)0x80000000u && s1 == -1) return (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT;
          st->slots[dst] = (uint64_t)(uint32_t)(is_rem ? (s0 % s1) : (s0 / s1));
        }
      } else {
        const uint64_t u0 = st->slots[src];
        const uint64_t u1 = imm_mode ? imm : st->slots[src2];
        if (u1 == 0u) return (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT;
        if (!is_signed) {
          st->slots[dst] = is_rem ? (u0 % u1) : (u0 / u1);
        } else {
          const int64_t s0 = (int64_t)u0;
          const int64_t s1 = (int64_t)u1;
          if (s0 == (int64_t)UINT64_C(0x8000000000000000) && s1 == -1) {
            return (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT;
          }
          st->slots[dst] = (uint64_t)(is_rem ? (s0 % s1) : (s0 / s1));
        }
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_CHECK_ALIGN: {
      const uint64_t addr = (width == 4u) ? (st->slots[src] & 0xffffffffULL) : st->slots[src];
      if ((addr & (imm - 1ULL)) != 0ULL) {
        return (uint32_t)WAFEX_CIR3_ERR_MEM_PROBE_FAULT;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SCALAR_FCMP: {
      uint32_t lerr = vec_ensure_loaded(st, src);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      lerr = vec_ensure_loaded(st, src2);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      if (width == 4u) {
        const uint32_t abits = (uint32_t)(st->vec_lo[src] & 0xffffffffULL);
        const uint32_t bbits = (uint32_t)(st->vec_lo[src2] & 0xffffffffULL);
        const int a_nan = ((abits & 0x7f800000u) == 0x7f800000u) && ((abits & 0x007fffffu) != 0u);
        const int b_nan = ((bbits & 0x7f800000u) == 0x7f800000u) && ((bbits & 0x007fffffu) != 0u);
        if (a_nan || b_nan) {
          st->sf = 0u; st->zf = 0u; st->cf = 0u; st->of = 1u; // ARM NZCV 0x30000000
        } else {
          float a = 0.0f, b = 0.0f;
          __builtin_memcpy(&a, &abits, 4u);
          __builtin_memcpy(&b, &bbits, 4u);
          if (a < b)      { st->sf = 1u; st->zf = 0u; st->cf = 1u; st->of = 0u; } // 0x80000000
          else if (a == b){ st->sf = 0u; st->zf = 1u; st->cf = 0u; st->of = 0u; } // 0x60000000
          else            { st->sf = 0u; st->zf = 0u; st->cf = 0u; st->of = 0u; } // 0x20000000
        }
      } else {
        const uint64_t abits = st->vec_lo[src];
        const uint64_t bbits = st->vec_lo[src2];
        const int a_nan = ((abits & 0x7ff0000000000000ULL) == 0x7ff0000000000000ULL) &&
                          ((abits & 0x000fffffffffffffULL) != 0ULL);
        const int b_nan = ((bbits & 0x7ff0000000000000ULL) == 0x7ff0000000000000ULL) &&
                          ((bbits & 0x000fffffffffffffULL) != 0ULL);
        if (a_nan || b_nan) {
          st->sf = 0u; st->zf = 0u; st->cf = 0u; st->of = 1u;
        } else {
          double a = 0.0, b = 0.0;
          __builtin_memcpy(&a, &abits, 8u);
          __builtin_memcpy(&b, &bbits, 8u);
          if (a < b)      { st->sf = 1u; st->zf = 0u; st->cf = 1u; st->of = 0u; }
          else if (a == b){ st->sf = 0u; st->zf = 1u; st->cf = 0u; st->of = 0u; }
          else            { st->sf = 0u; st->zf = 0u; st->cf = 0u; st->of = 0u; }
        }
      }
      st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SCALAR_FALU_INSERT: {
      uint32_t lerr = vec_ensure_loaded(st, src);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      lerr = vec_ensure_loaded(st, src2);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      const uint64_t src_lo = st->vec_lo[src];
      const uint64_t src_hi = st->vec_hi[src];
      if (width == 4u) {
        const uint32_t abits = (uint32_t)(src_lo & 0xffffffffULL);
        const uint32_t bbits = (uint32_t)(st->vec_lo[src2] & 0xffffffffULL);
        float a = 0.0f, b = 0.0f;
        __builtin_memcpy(&a, &abits, 4u);
        __builtin_memcpy(&b, &bbits, 4u);
        uint32_t rbits = 0u;
        if (fm <= 3u) {
          float r = 0.0f;
          if (fm == 0u) r = a + b;
          else if (fm == 1u) r = a - b;
          else if (fm == 2u) r = a * b;
          else r = a / b;
          __builtin_memcpy(&rbits, &r, 4u);
        } else {
          const int a_nan = ((abits & 0x7f800000u) == 0x7f800000u) && ((abits & 0x007fffffu) != 0u);
          const int b_nan = ((bbits & 0x7f800000u) == 0x7f800000u) && ((bbits & 0x007fffffu) != 0u);
          const int unord = a_nan || b_nan;
          if (fm == 4u) rbits = (!unord && (a < b)) ? abits : bbits;
          else          rbits = (!unord && (a > b)) ? abits : bbits;
        }
        st->vec_lo[dst] = (src_lo & 0xffffffff00000000ULL) | (uint64_t)rbits;
        st->vec_hi[dst] = src_hi;
      } else {
        const uint64_t abits = src_lo;
        const uint64_t bbits = st->vec_lo[src2];
        double a = 0.0, b = 0.0;
        __builtin_memcpy(&a, &abits, 8u);
        __builtin_memcpy(&b, &bbits, 8u);
        uint64_t rbits = 0u;
        if (fm <= 3u) {
          double r = 0.0;
          if (fm == 0u) r = a + b;
          else if (fm == 1u) r = a - b;
          else if (fm == 2u) r = a * b;
          else r = a / b;
          __builtin_memcpy(&rbits, &r, 8u);
        } else {
          const int a_nan = ((abits & 0x7ff0000000000000ULL) == 0x7ff0000000000000ULL) &&
                            ((abits & 0x000fffffffffffffULL) != 0ULL);
          const int b_nan = ((bbits & 0x7ff0000000000000ULL) == 0x7ff0000000000000ULL) &&
                            ((bbits & 0x000fffffffffffffULL) != 0ULL);
          const int unord = a_nan || b_nan;
          if (fm == 4u) rbits = (!unord && (a < b)) ? abits : bbits;
          else          rbits = (!unord && (a > b)) ? abits : bbits;
        }
        st->vec_lo[dst] = rbits;
        st->vec_hi[dst] = src_hi;
      }
      const uint32_t dbit = 1u << dst;
      st->vec_loaded_mask |= dbit;
      st->vec_dirty_mask |= dbit;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_AXFLAG: {
      // Exact mirror of FloatConditionOps.cpp:EmitAXFlag (N'=0, Z'=Z|V, C_arm'=C_arm&~V, V'=0).
      // Since st->cf stores x86 CF = !C_arm, C_arm' = !cf & !v => cf' = cf | v.
      const uint32_t z = st->zf & 1u;
      const uint32_t cf = st->cf & 1u;
      const uint32_t v = st->of & 1u;
      st->sf = 0u;
      st->zf = z | v;
      st->cf = cf | v;
      st->of = 0u;
      st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SCALAR_FCONVERT_CMP: {
      const uint16_t rsv = read_u16_le(rec + 6);
      if (fm == 0u) {
        // Float_ToGPR_ZS (cvttss2si / cvttsd2si): strict UB-free NaN/Inf/range check -> x86 integer indefinite.
        const uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        const uint64_t indef = (width == 4u) ? 0x0000000080000000ULL : 0x8000000000000000ULL;
        uint64_t out = indef;
        if (rsv == 4u) {
          const uint32_t abits = (uint32_t)(st->vec_lo[src] & 0xffffffffULL);
          const int is_nan = ((abits & 0x7f800000u) == 0x7f800000u) && ((abits & 0x007fffffu) != 0u);
          if (!is_nan) {
            float f = 0.0f;
            __builtin_memcpy(&f, &abits, 4u);
            if (width == 4u) {
              if (f >= -2147483648.0f && f < 2147483648.0f) {
                out = (uint64_t)(uint32_t)(int32_t)f;
              }
            } else {
              if (f >= -9223372036854775808.0f && f < 9223372036854775808.0f) {
                out = (uint64_t)(int64_t)f;
              }
            }
          }
        } else {
          const uint64_t abits = st->vec_lo[src];
          const int is_nan = ((abits & 0x7ff0000000000000ULL) == 0x7ff0000000000000ULL) &&
                             ((abits & 0x000fffffffffffffULL) != 0ULL);
          if (!is_nan) {
            double d = 0.0;
            __builtin_memcpy(&d, &abits, 8u);
            if (width == 4u) {
              if (d >= -2147483648.0 && d < 2147483648.0) {
                out = (uint64_t)(uint32_t)(int32_t)d;
              }
            } else {
              if (d >= -9223372036854775808.0 && d < 9223372036854775808.0) {
                out = (uint64_t)(int64_t)d;
              }
            }
          }
        }
        st->slots[dst] = out;
        return (uint32_t)WAFEX_CIR3_OK;
      }
      if (fm == 1u) {
        // VFToFScalarInsert (cvtss2sd / cvtsd2ss): preserve upper XMM bytes of vec[src].
        uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        lerr = vec_ensure_loaded(st, src2);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        const uint64_t pres_lo = st->vec_lo[src];
        const uint64_t pres_hi = st->vec_hi[src];
        if (width == 4u) {
          uint32_t rbits = 0u;
          if (rsv == 8u) {
            double d = 0.0;
            const uint64_t sbits = st->vec_lo[src2];
            __builtin_memcpy(&d, &sbits, 8u);
            const float f = (float)d;
            __builtin_memcpy(&rbits, &f, 4u);
          } else {
            rbits = (uint32_t)(st->vec_lo[src2] & 0xffffffffULL);
          }
          st->vec_lo[dst] = (pres_lo & 0xffffffff00000000ULL) | (uint64_t)rbits;
        } else {
          uint64_t rbits = 0u;
          if (rsv == 4u) {
            float f = 0.0f;
            const uint32_t sbits = (uint32_t)(st->vec_lo[src2] & 0xffffffffULL);
            __builtin_memcpy(&f, &sbits, 4u);
            const double d = (double)f;
            __builtin_memcpy(&rbits, &d, 8u);
          } else {
            rbits = st->vec_lo[src2];
          }
          st->vec_lo[dst] = rbits;
        }
        st->vec_hi[dst] = pres_hi;
        const uint32_t dbit = 1u << dst;
        st->vec_loaded_mask |= dbit;
        st->vec_dirty_mask |= dbit;
        return (uint32_t)WAFEX_CIR3_OK;
      }
      if (fm == 2u) {
        // VSToFGPRInsert (cvtsi2ss / cvtsi2sd): preserve upper XMM bytes of vec[src].
        const uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        const uint64_t pres_lo = st->vec_lo[src];
        const uint64_t pres_hi = st->vec_hi[src];
        const int64_t sval = (rsv == 4u) ? (int64_t)(int32_t)(uint32_t)(st->slots[src2] & 0xffffffffULL)
                                         : (int64_t)st->slots[src2];
        if (width == 4u) {
          const float f = (rsv == 4u) ? (float)(int32_t)sval : (float)sval;
          uint32_t rbits = 0u;
          __builtin_memcpy(&rbits, &f, 4u);
          st->vec_lo[dst] = (pres_lo & 0xffffffff00000000ULL) | (uint64_t)rbits;
        } else {
          const double d = (rsv == 4u) ? (double)(int32_t)sval : (double)sval;
          uint64_t rbits = 0u;
          __builtin_memcpy(&rbits, &d, 8u);
          st->vec_lo[dst] = rbits;
        }
        st->vec_hi[dst] = pres_hi;
        const uint32_t dbit = 1u << dst;
        st->vec_loaded_mask |= dbit;
        st->vec_dirty_mask |= dbit;
        return (uint32_t)WAFEX_CIR3_OK;
      }
      if (fm == 3u) {
        // fm == 3u: VFCMPScalarInsert (cmpss / cmpsd), pred rsv in 0..7.
        uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        lerr = vec_ensure_loaded(st, src2);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        const uint64_t pres_lo = st->vec_lo[src];
        const uint64_t pres_hi = st->vec_hi[src];
        int match = 0;
        if (width == 4u) {
          const uint32_t abits = (uint32_t)(pres_lo & 0xffffffffULL);
          const uint32_t bbits = (uint32_t)(st->vec_lo[src2] & 0xffffffffULL);
          const int a_nan = ((abits & 0x7f800000u) == 0x7f800000u) && ((abits & 0x007fffffu) != 0u);
          const int b_nan = ((bbits & 0x7f800000u) == 0x7f800000u) && ((bbits & 0x007fffffu) != 0u);
          const int unord = a_nan || b_nan;
          float a = 0.0f, b = 0.0f;
          __builtin_memcpy(&a, &abits, 4u);
          __builtin_memcpy(&b, &bbits, 4u);
          if (rsv == 0u)      match = !unord && (a == b);
          else if (rsv == 1u) match = !unord && (a < b);
          else if (rsv == 2u) match = !unord && (a <= b);
          else if (rsv == 3u) match = unord;
          else if (rsv == 4u) match = unord || (a != b);
          else if (rsv == 5u) match = !unord;
          else if (rsv == 6u) match = unord || !(a < b);
          else                match = unord || !(a <= b);
          st->vec_lo[dst] = (pres_lo & 0xffffffff00000000ULL) | (match ? 0xffffffffULL : 0ULL);
        } else {
          const uint64_t abits = pres_lo;
          const uint64_t bbits = st->vec_lo[src2];
          const int a_nan = ((abits & 0x7ff0000000000000ULL) == 0x7ff0000000000000ULL) &&
                            ((abits & 0x000fffffffffffffULL) != 0ULL);
          const int b_nan = ((bbits & 0x7ff0000000000000ULL) == 0x7ff0000000000000ULL) &&
                            ((bbits & 0x000fffffffffffffULL) != 0ULL);
          const int unord = a_nan || b_nan;
          double a = 0.0, b = 0.0;
          __builtin_memcpy(&a, &abits, 8u);
          __builtin_memcpy(&b, &bbits, 8u);
          if (rsv == 0u)      match = !unord && (a == b);
          else if (rsv == 1u) match = !unord && (a < b);
          else if (rsv == 2u) match = !unord && (a <= b);
          else if (rsv == 3u) match = unord;
          else if (rsv == 4u) match = unord || (a != b);
          else if (rsv == 5u) match = !unord;
          else if (rsv == 6u) match = unord || !(a < b);
          else                match = unord || !(a <= b);
          st->vec_lo[dst] = match ? 0xffffffffffffffffULL : 0ULL;
        }
        st->vec_hi[dst] = pres_hi;
        const uint32_t dbit = 1u << dst;
        st->vec_loaded_mask |= dbit;
        st->vec_dirty_mask |= dbit;
        return (uint32_t)WAFEX_CIR3_OK;
      }
      // fm == 4u: VFSqrtScalarInsert (sqrtss / sqrtsd), pure freestanding integer sqrt.
      {
        uint32_t lerr = vec_ensure_loaded(st, src);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        lerr = vec_ensure_loaded(st, src2);
        if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
        const uint64_t pres_lo = st->vec_lo[src];
        const uint64_t pres_hi = st->vec_hi[src];
        if (width == 4u) {
          const uint32_t rbits = cir_sqrt_f32_bits((uint32_t)(st->vec_lo[src2] & 0xffffffffULL));
          st->vec_lo[dst] = (pres_lo & 0xffffffff00000000ULL) | (uint64_t)rbits;
        } else {
          st->vec_lo[dst] = cir_sqrt_f64_bits(st->vec_lo[src2]);
        }
        st->vec_hi[dst] = pres_hi;
        const uint32_t dbit = 1u << dst;
        st->vec_loaded_mask |= dbit;
        st->vec_dirty_mask |= dbit;
        return (uint32_t)WAFEX_CIR3_OK;
      }
    }
    case WAFEX_CIR3_OP_PACKED_FALU_CMP: {
      uint32_t lerr = vec_ensure_loaded(st, src);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      lerr = vec_ensure_loaded(st, src2);
      if (lerr != (uint32_t)WAFEX_CIR3_OK) return lerr;
      const uint64_t a_words[2] = {st->vec_lo[src], st->vec_hi[src]};
      const uint64_t b_words[2] = {st->vec_lo[src2], st->vec_hi[src2]};
      const int nwords = (read_u16_le(rec + 6) == 1u) ? 1 : 2;
      uint64_t out_words[2] = {0u, 0u};
      if (width == 4u) {
        for (int w = 0; w < nwords; ++w) {
          uint64_t res_w = 0u;
          for (int lane = 0; lane < 2; ++lane) {
            const uint32_t shift = (uint32_t)(lane * 32);
            const uint32_t abits = (uint32_t)((a_words[w] >> shift) & 0xffffffffULL);
            const uint32_t bbits = (uint32_t)((b_words[w] >> shift) & 0xffffffffULL);
            const int a_nan = ((abits & 0x7f800000u) == 0x7f800000u) && ((abits & 0x007fffffu) != 0u);
            const int b_nan = ((bbits & 0x7f800000u) == 0x7f800000u) && ((bbits & 0x007fffffu) != 0u);
            const int unord = a_nan || b_nan;
            float a = 0.0f, b = 0.0f;
            __builtin_memcpy(&a, &abits, 4u);
            __builtin_memcpy(&b, &bbits, 4u);
            uint32_t rbits = 0u;
            if (fm <= 3u) {
              float r = 0.0f;
              if (fm == 0u) r = a + b;
              else if (fm == 1u) r = a - b;
              else if (fm == 2u) r = a * b;
              else r = a / b;
              __builtin_memcpy(&rbits, &r, 4u);
            } else if (fm <= 11u) {
              int match = 0;
              if (fm == 4u)       match = !unord && (a == b);
              else if (fm == 5u)  match = unord || (a != b);
              else if (fm == 6u)  match = !unord && (a < b);
              else if (fm == 7u)  match = !unord && (a <= b);
              else if (fm == 8u)  match = !unord && (a > b);
              else if (fm == 9u)  match = !unord;
              else if (fm == 10u) match = unord;
              else                match = !unord && (a >= b);
              rbits = match ? 0xffffffffu : 0u;
            } else if (fm == 12u) {
              rbits = (!unord && (a < b)) ? abits : bbits;
            } else {
              rbits = (!unord && (a > b)) ? abits : bbits;
            }
            res_w |= ((uint64_t)rbits) << shift;
          }
          out_words[w] = res_w;
        }
      } else {
        for (int w = 0; w < nwords; ++w) {
          const uint64_t abits = a_words[w];
          const uint64_t bbits = b_words[w];
          const int a_nan = ((abits & 0x7ff0000000000000ULL) == 0x7ff0000000000000ULL) &&
                            ((abits & 0x000fffffffffffffULL) != 0ULL);
          const int b_nan = ((bbits & 0x7ff0000000000000ULL) == 0x7ff0000000000000ULL) &&
                            ((bbits & 0x000fffffffffffffULL) != 0ULL);
          const int unord = a_nan || b_nan;
          double a = 0.0, b = 0.0;
          __builtin_memcpy(&a, &abits, 8u);
          __builtin_memcpy(&b, &bbits, 8u);
          uint64_t rbits = 0u;
          if (fm <= 3u) {
            double r = 0.0;
            if (fm == 0u) r = a + b;
            else if (fm == 1u) r = a - b;
            else if (fm == 2u) r = a * b;
            else r = a / b;
            __builtin_memcpy(&rbits, &r, 8u);
          } else if (fm <= 11u) {
            int match = 0;
            if (fm == 4u)       match = !unord && (a == b);
            else if (fm == 5u)  match = unord || (a != b);
            else if (fm == 6u)  match = !unord && (a < b);
            else if (fm == 7u)  match = !unord && (a <= b);
            else if (fm == 8u)  match = !unord && (a > b);
            else if (fm == 9u)  match = !unord;
            else if (fm == 10u) match = unord;
            else                match = !unord && (a >= b);
            rbits = match ? 0xffffffffffffffffULL : 0u;
          } else if (fm == 12u) {
            rbits = (!unord && (a < b)) ? abits : bbits;
          } else {
            rbits = (!unord && (a > b)) ? abits : bbits;
          }
          out_words[w] = rbits;
        }
      }
      st->vec_lo[dst] = out_words[0];
      st->vec_hi[dst] = out_words[1];
      const uint32_t dbit = 1u << dst;
      st->vec_loaded_mask |= dbit;
      st->vec_dirty_mask |= dbit;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_STORE_NZCV: {
      // Matches init_shadow_state(), commit_cir3_phase3(), and OP_LOAD_NZCV=19u
      // (byte 3 of RFLAG_NZCV_LOC holds N, Z, !C, V, and preserved low nibble).
      const uint32_t word = (uint32_t)((imm_mode ? imm : st->slots[src]) & 0xffffffffULL);
      const uint8_t b3 = (uint8_t)((word >> 24) & 0xffu);
      st->orig_nzcv = b3;
      st->sf = (uint32_t)((b3 >> 7) & 1u);
      st->zf = (uint32_t)((b3 >> 6) & 1u);
      st->cf = (uint32_t)(((b3 >> 5) & 1u) ^ 1u);
      st->of = (uint32_t)((b3 >> 4) & 1u);
      st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_MUL: {
      if (width == 4u) {
        const uint32_t u0 = (uint32_t)(st->slots[src] & 0xffffffffULL);
        const uint32_t u1 = (uint32_t)(st->slots[src2] & 0xffffffffULL);
        if (fm == 0x00u) {
          st->slots[dst] = (uint64_t)(uint32_t)((uint64_t)u0 * (uint64_t)u1);
        } else if (fm == 0x01u) {
          st->slots[dst] = ((uint64_t)u0 * (uint64_t)u1) >> 32;
        } else {
          const int64_t p = (int64_t)(int32_t)u0 * (int64_t)(int32_t)u1;
          st->slots[dst] = ((uint64_t)p >> 32) & 0xffffffffULL;
        }
      } else {
        const uint64_t u0 = st->slots[src];
        const uint64_t u1 = st->slots[src2];
        if (fm == 0x00u) {
          st->slots[dst] = u0 * u1;
        } else if (fm == 0x01u) {
          st->slots[dst] = umulh64(u0, u1);
        } else {
          st->slots[dst] = mulh64(u0, u1);
        }
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_ROR: {
      const uint32_t wbits = (width == 4u) ? 32u : 64u;
      const uint64_t mask = (width == 4u) ? 0xffffffffULL : 0xffffffffffffffffULL;
      const uint64_t a = st->slots[src] & mask;
      const uint64_t b = (imm_mode ? imm : st->slots[src2]) & mask;
      const uint32_t cnt = (uint32_t)(b & (wbits - 1u));
      st->slots[dst] = (cnt == 0u) ? a : (((a >> cnt) | (a << (wbits - cnt))) & mask);
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_REV:
    case WAFEX_CIR3_OP_BSWAP: {
      const uint64_t a = st->slots[src];
      if (width == 2u) {
        st->slots[dst] = (uint64_t)__builtin_bswap16((uint16_t)(a & 0xffffULL));
      } else if (width == 4u) {
        st->slots[dst] = (uint64_t)__builtin_bswap32((uint32_t)(a & 0xffffffffULL));
      } else {
        st->slots[dst] = __builtin_bswap64(a);
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    default:
      return (uint32_t)WAFEX_CIR3_ERR_BAD_OP;
  }
}

WAFEX_CIR_INLINE uint32_t exec_cir3_record(Cir3ShadowState *st,
                                           const uint8_t *rec,
                                           const WafexColdIRMemOps *mem_ops) {
  const uint8_t op = rec[0];
  const uint8_t width = rec[1];
  const uint8_t dst = rec[2];
  const uint8_t src = rec[3];
  const uint8_t src2 = rec[4];
  const uint8_t fm = rec[5];
  const uint64_t imm = read_u64_le(rec + 8);

  // Hot path covering ~92%+ of real C/C++ ELF64 records (op 1..14, 17, 20, 25, 37, 41).
  switch (op) {
    case WAFEX_CIR3_OP_CONST:
      st->slots[dst] = imm & width_mask(width);
      return (uint32_t)WAFEX_CIR3_OK;
    case WAFEX_CIR3_OP_COPY:
      st->slots[dst] = st->slots[src] & width_mask(width);
      return (uint32_t)WAFEX_CIR3_OK;
    case WAFEX_CIR3_OP_NOT:
      st->slots[dst] = (~st->slots[src]) & width_mask(width);
      return (uint32_t)WAFEX_CIR3_OK;
    case WAFEX_CIR3_OP_ADD: {
      const uint64_t mask = width_mask(width);
      const uint64_t a = st->slots[src] & mask;
      const uint64_t b = ((fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) ? imm : st->slots[src2]) & mask;
      const uint64_t res = (a + b) & mask;
      if ((fm & (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF | WAFEX_CIR3_FM_WRITE_AF)) != 0u) {
        const uint32_t sbit = (uint32_t)width * 8u - 1u;
        if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_NZCV) {
          st->sf = (uint32_t)((res >> sbit) & 1u);
          st->zf = (res == 0u) ? 1u : 0u;
          st->cf = (res < a) ? 1u : 0u;
          st->of = (uint32_t)((((~(a ^ b)) & (a ^ res)) >> sbit) & 1u);
          st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
        }
        if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_PF) {
          const uint32_t old_pf = st->pf_raw;
          st->pf_raw = (uint32_t)(res & 0xffu);
          st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_PF;
          if (!(fm & (uint8_t)WAFEX_CIR3_FM_WRITE_AF) && ((old_pf ^ st->pf_raw) & 0x10u) != 0u) {
            st->af_raw = (st->af_raw ^ 0x10u) & 0x10u;
            st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_AF;
          }
        }
        if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_AF) {
          st->af_raw = (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_PF)
                           ? (uint32_t)((a ^ b) & 0x10u)
                           : (uint32_t)(((a ^ b ^ res) ^ st->pf_raw) & 0x10u);
          st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_AF;
        }
      }
      if (!(fm & (uint8_t)WAFEX_CIR3_FM_DISCARD_DST)) {
        st->slots[dst] = res;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SUB: {
      const uint64_t mask = width_mask(width);
      const uint64_t a = st->slots[src] & mask;
      const uint64_t b = ((fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) ? imm : st->slots[src2]) & mask;
      const uint64_t res = (a - b) & mask;
      if ((fm & (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF | WAFEX_CIR3_FM_WRITE_AF)) != 0u) {
        const uint32_t sbit = (uint32_t)width * 8u - 1u;
        if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_NZCV) {
          st->sf = (uint32_t)((res >> sbit) & 1u);
          st->zf = (res == 0u) ? 1u : 0u;
          st->cf = (a < b) ? 1u : 0u;
          st->of = (uint32_t)((((a ^ b) & (a ^ res)) >> sbit) & 1u);
          st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
        }
        if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_PF) {
          const uint32_t old_pf = st->pf_raw;
          st->pf_raw = (uint32_t)(res & 0xffu);
          st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_PF;
          if (!(fm & (uint8_t)WAFEX_CIR3_FM_WRITE_AF) && ((old_pf ^ st->pf_raw) & 0x10u) != 0u) {
            st->af_raw = (st->af_raw ^ 0x10u) & 0x10u;
            st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_AF;
          }
        }
        if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_AF) {
          st->af_raw = (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_PF)
                           ? (uint32_t)((a ^ b) & 0x10u)
                           : (uint32_t)(((a ^ b ^ res) ^ st->pf_raw) & 0x10u);
          st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_AF;
        }
      }
      if (!(fm & (uint8_t)WAFEX_CIR3_FM_DISCARD_DST)) {
        st->slots[dst] = res;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_AND:
    case WAFEX_CIR3_OP_OR:
    case WAFEX_CIR3_OP_XOR: {
      const uint64_t mask = width_mask(width);
      const uint64_t a = st->slots[src] & mask;
      const uint64_t b = ((fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) ? imm : st->slots[src2]) & mask;
      const uint64_t res = (op == (uint8_t)WAFEX_CIR3_OP_AND) ? (a & b)
                         : (op == (uint8_t)WAFEX_CIR3_OP_OR)  ? (a | b) : (a ^ b);
      if ((fm & (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF)) != 0u) {
        if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_NZCV) {
          const uint32_t sbit = (uint32_t)width * 8u - 1u;
          st->sf = (uint32_t)((res >> sbit) & 1u);
          st->zf = (res == 0u) ? 1u : 0u;
          st->cf = 0u; st->of = 0u; st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
        }
        if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_PF) {
          st->pf_raw = (uint32_t)(res & 0xffu);
          st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_PF;
        }
      }
      if (!(fm & (uint8_t)WAFEX_CIR3_FM_DISCARD_DST)) {
        st->slots[dst] = res;
      }
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SHL: {
      const uint32_t wbits = (uint32_t)width * 8u;
      const uint32_t sbit = wbits - 1u;
      const uint64_t mask = width_mask(width);
      const uint64_t a = st->slots[src] & mask;
      const uint64_t b = ((fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) ? imm : st->slots[src2]) & mask;
      const uint32_t cnt = (uint32_t)(b & sbit);
      const uint64_t res = (a << cnt) & mask;
      if (cnt != 0u && (fm & (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF)) != 0u) {
        if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_NZCV) {
          st->sf = (uint32_t)((res >> sbit) & 1u);
          st->zf = (res == 0u) ? 1u : 0u;
          st->cf = (uint32_t)((a >> (wbits - cnt)) & 1u);
          if (cnt == 1u) st->of = (st->sf ^ st->cf) & 1u;
          st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
        }
        if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_PF) {
          st->pf_raw = (uint32_t)(res & 0xffu);
          st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_PF;
        }
      }
      st->slots[dst] = res;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SHR: {
      const uint32_t wbits = (uint32_t)width * 8u;
      const uint32_t sbit = wbits - 1u;
      const uint64_t mask = width_mask(width);
      const uint64_t a = st->slots[src] & mask;
      const uint64_t b = ((fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) ? imm : st->slots[src2]) & mask;
      const uint32_t cnt = (uint32_t)(b & sbit);
      const uint64_t res = a >> cnt;
      if (cnt != 0u && (fm & (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF)) != 0u) {
        if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_NZCV) {
          st->sf = (uint32_t)((res >> sbit) & 1u);
          st->zf = (res == 0u) ? 1u : 0u;
          st->cf = (uint32_t)((a >> (cnt - 1u)) & 1u);
          if (cnt == 1u) st->of = (uint32_t)((a >> sbit) & 1u);
          st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
        }
        if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_PF) {
          st->pf_raw = (uint32_t)(res & 0xffu);
          st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_PF;
        }
      }
      st->slots[dst] = res;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SAR: {
      const uint32_t wbits = (uint32_t)width * 8u;
      const uint32_t sbit = wbits - 1u;
      const uint64_t mask = width_mask(width);
      const uint64_t a = st->slots[src] & mask;
      const uint64_t b = ((fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) ? imm : st->slots[src2]) & mask;
      const uint32_t cnt = (uint32_t)(b & sbit);
      const uint64_t res = arith_shr(a, cnt, sbit, mask);
      if (cnt != 0u && (fm & (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF)) != 0u) {
        if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_NZCV) {
          st->sf = (uint32_t)((res >> sbit) & 1u);
          st->zf = (res == 0u) ? 1u : 0u;
          st->cf = (uint32_t)(arith_shr(a, cnt - 1u, sbit, mask) & 1u);
          if (cnt == 1u) st->of = 0u;
          st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
        }
        if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_PF) {
          st->pf_raw = (uint32_t)(res & 0xffu);
          st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_PF;
        }
      }
      st->slots[dst] = res;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_LOAD: {
      const uint64_t ea = st->slots[src] + ((fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) ? imm : 0u);
      uint64_t raw = 0u;
      const uint32_t err = shadow_load_with_forward(st, ea, width, mem_ops, &raw);
      if (err != (uint32_t)WAFEX_CIR3_OK) return err;
      st->slots[dst] = (fm & (uint8_t)WAFEX_CIR3_FM_SIGN_EXTEND)
                           ? sign_extend_val(raw, width)
                           : (raw & width_mask(width));
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_STORE: {
      const uint64_t ea = st->slots[src] + ((fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) ? imm : 0u);
      if (!is_canonical_same_page_ea(ea, width)) {
        return (uint32_t)WAFEX_CIR3_ERR_BAD_EA;
      }
      if (mem_ops->probe_write(mem_ops->ctx, ea, width) != 0) {
        return (uint32_t)WAFEX_CIR3_ERR_MEM_PROBE_FAULT;
      }
      const uint32_t cnt = st->pending_store_count;
      if (cnt >= (uint32_t)WAFEX_CIR3_MAX_STORES) {
        return (uint32_t)WAFEX_CIR3_ERR_MULTI_STORE;
      }
      if (cnt >= 1u && !mem_ops->read) {
        return (uint32_t)WAFEX_CIR3_ERR_NO_MEM_OPS;
      }
      st->store_ea[cnt] = ea;
      st->store_width[cnt] = width;
      st->store_val[cnt] = st->slots[src2] & width_mask(width);
      st->pending_store_count = cnt + 1u;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_SELECT: {
      const uint8_t cond = (uint8_t)((fm >> 1) & 0x0fu);
      const uint64_t mask = (width == 4u) ? 0xffffffffULL : 0xffffffffffffffffULL;
      const uint64_t tval = st->slots[src] & mask;
      const uint64_t fval = ((fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) ? imm : st->slots[src2]) & mask;
      const uint32_t pf = pf_from_raw(st->pf_raw);
      st->slots[dst] = eval_jcc(cond, st->sf, st->zf, st->cf, st->of, pf) ? tval : fval;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    case WAFEX_CIR3_OP_CARRY_INVERT:
      st->cf ^= 1u;
      st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
      return (uint32_t)WAFEX_CIR3_OK;
    case WAFEX_CIR3_OP_STORE_PF:
      st->pf_raw = (uint32_t)(((fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) ? imm : st->slots[src]) & 0xffu);
      st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_PF;
      return (uint32_t)WAFEX_CIR3_OK;
    case WAFEX_CIR3_OP_STORE_AF:
      st->af_raw = (uint32_t)(((fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) ? imm : st->slots[src]) & 0x10u);
      st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_AF;
      return (uint32_t)WAFEX_CIR3_OK;
    case WAFEX_CIR3_OP_BFE:
    case WAFEX_CIR3_OP_BFE_W: {
      const uint32_t bf_width = (uint32_t)(imm & 0xffu);
      const uint32_t lsb = (uint32_t)((imm >> 8) & 0xffu);
      if (bf_width == 0u) {
        st->slots[dst] = 0u;
        return (uint32_t)WAFEX_CIR3_OK;
      }
      const uint64_t wmask = width_mask(width);
      const uint64_t fmask = (bf_width == 64u) ? UINT64_MAX : ((1ULL << bf_width) - 1ULL);
      uint64_t res = ((st->slots[src] & wmask) >> lsb) & fmask;
      if ((fm & (uint8_t)WAFEX_CIR3_FM_SIGN_EXTEND) && bf_width < 64u) {
        const uint64_t sign_bit = 1ULL << (bf_width - 1u);
        if ((res & sign_bit) != 0u) {
          res = (res | ~fmask) & wmask;
        }
      }
      st->slots[dst] = res;
      return (uint32_t)WAFEX_CIR3_OK;
    }
    default:
      return exec_cir3_record_cold(st, rec, mem_ops, op, width, dst, src, src2, fm, imm);
  }
}

WAFEX_CIR_NOINLINE static int commit_cir3_phase3_slow(Cir3ShadowState *st,
                                                     uint8_t *frame,
                                                     const WafexColdIRMemOps *mem_ops,
                                                     uint32_t completed_insns,
                                                     uint64_t next_rip,
                                                     uint32_t taken,
                                                     WafexColdIR2BResult *out_result) {
  if (st->pending_store_count != 0u) {
    if (st->pending_store_count > 1u) {
      if (!mem_ops || !mem_ops->read) {
        return fail3(out_result, WAFEX_CIR3_ERR_NO_MEM_OPS);
      }
      for (uint32_t i = 0; i < st->pending_store_count; ++i) {
        uint64_t orig = 0u;
        if (mem_ops->read(mem_ops->ctx, st->store_ea[i], st->store_width[i], &orig) != 0) {
          return fail3(out_result, WAFEX_CIR3_ERR_MEM_READ_FAULT);
        }
        st->store_orig[i] = orig & width_mask(st->store_width[i]);
        st->store_orig_valid[i] = 1u;
      }
    }
    for (uint32_t i = 0; i < st->pending_store_count; ++i) {
      if (mem_ops->write(mem_ops->ctx, st->store_ea[i], st->store_width[i], st->store_val[i]) != 0) {
        int rollback_failed = 0;
        for (uint32_t j = i; j > 0u; --j) {
          const uint32_t k = j - 1u;
          if (!st->store_orig_valid[k] ||
              mem_ops->write(mem_ops->ctx, st->store_ea[k], st->store_width[k], st->store_orig[k]) != 0) {
            rollback_failed = 1;
          }
        }
        if (rollback_failed) {
          out_result->status = (uint32_t)WAFEX_CIR3_ERR_MEM_ROLLBACK_FAILED;
          out_result->completed_insns = 0u;
          out_result->next_rip = 0u;
          out_result->taken = 0u;
          out_result->committed_store = i;
          return 0;
        }
        return fail3(out_result, WAFEX_CIR3_ERR_MEM_WRITE_FAULT);
      }
    }
  }

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  __builtin_memcpy(frame + SnapshotGpr, st->slots, (size_t)WAFEX_CIR3_GPR_COUNT * 8u);
#else
  for (uint32_t i = 0; i < (uint32_t)WAFEX_CIR3_GPR_COUNT; ++i) {
    write_u64_le(frame + SnapshotGpr + (size_t)i * 8u, st->slots[i]);
  }
#endif
  if (st->vec_dirty_mask) {
    uint32_t m = st->vec_dirty_mask & 0xffffu;
    for (uint32_t i = 0u; m != 0u; ++i, m >>= 1) {
      if (m & 1u) {
        uint8_t *xp = frame + SnapshotXmm + (size_t)i * 16u;
        write_u64_le(xp, st->vec_lo[i]);
        write_u64_le(xp + 8u, st->vec_hi[i]);
      }
    }
  }
  const uint8_t df = st->dirty_flags;
  if (df != 0u) {
    if (df & (uint8_t)WAFEX_CIR_DF_NZCV) {
      const uint8_t new_nzcv = (uint8_t)(
          (st->orig_nzcv & 0x0fu) |
          ((st->sf & 1u) << 7) |
          ((st->zf & 1u) << 6) |
          (((st->cf ^ 1u) & 1u) << 5) |
          ((st->of & 1u) << 4));
      frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = new_nzcv;
    }
    if (df & (uint8_t)WAFEX_CIR_DF_PF) {
      write_u32_le(frame + SnapshotParity, st->pf_raw);
    }
    if (df & (uint8_t)WAFEX_CIR_DF_AF) {
      write_u32_le(frame + SnapshotAux, st->af_raw);
    }
    if (df & (uint8_t)WAFEX_CIR_DF_DF) {
      frame[SnapshotFlags + 10] = st->df_val ? 0xffu : 0x01u;
    }
  }
  write_u64_le(frame + SnapshotRip, next_rip);

  out_result->status = WAFEX_CIR3_OK;
  out_result->completed_insns = completed_insns;
  out_result->next_rip = next_rip;
  out_result->taken = taken;
  out_result->committed_store = st->pending_store_count;
  return 1;
}

WAFEX_CIR_INLINE int commit_cir3_phase3(Cir3ShadowState *st,
                                        uint8_t *frame,
                                        const WafexColdIRMemOps *mem_ops,
                                        uint32_t completed_insns,
                                        uint64_t next_rip,
                                        uint32_t taken,
                                        WafexColdIR2BResult *out_result) {
  if (st->pending_store_count == 0u && st->vec_dirty_mask == 0u && st->dirty_flags == 0u) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    __builtin_memcpy(frame + SnapshotGpr, st->slots, (size_t)WAFEX_CIR3_GPR_COUNT * 8u);
#else
    for (uint32_t i = 0; i < (uint32_t)WAFEX_CIR3_GPR_COUNT; ++i) {
      write_u64_le(frame + SnapshotGpr + (size_t)i * 8u, st->slots[i]);
    }
#endif
    write_u64_le(frame + SnapshotRip, next_rip);
    out_result->status = WAFEX_CIR3_OK;
    out_result->completed_insns = completed_insns;
    out_result->next_rip = next_rip;
    out_result->taken = taken;
    out_result->committed_store = 0u;
    return 1;
  }
  return commit_cir3_phase3_slow(st, frame, mem_ops, completed_insns, next_rip, taken, out_result);
}

typedef struct Cir4BlkInfo {
  const uint8_t *recs;
  uint16_t exec_recs;
  uint8_t term_kind;
  uint8_t cond_kind;
  uint8_t edge_flags;
  uint8_t guest_insns;
  uint64_t ft_target;
  uint64_t tk_target;
} Cir4BlkInfo;

static int validate_cir4_blob(const uint8_t *buf, size_t buf_len,
                              uint8_t *out_meta_flags, uint32_t *out_status,
                              Cir4BlkInfo *opt_blks, uint8_t *opt_max_steps) {
  if (buf_len < (size_t)WAFEX_CIR4_HEADER_BYTES) {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_LENGTH;
    return 0;
  }
  const uint32_t total_bytes = read_u32_le(buf + 4);
  const uint64_t entry_rip = read_u64_le(buf + 8);
  const uint8_t block_count = buf[16];
  const uint8_t max_steps = buf[17];
  const uint8_t hdr_flags = buf[18];
  const uint8_t hdr_reserved = buf[19];
  const uint32_t total_recs = read_u32_le(buf + 20);

  // Reject legacy CIR4 blobs lacking SAFE_PRED (e.g. pre-W183 JRCXZ/LOOP blobs
  // that clobbered preserved arithmetic flags via discarded AND+WRITE_NZCV).
  if (hdr_flags != (uint8_t)WAFEX_CIR4_HDR_FLAG_SAFE_PRED || hdr_reserved != 0u) {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED;
    return 0;
  }
  if (block_count < 1u || block_count > (uint8_t)WAFEX_CIR4_MAX_BLOCKS) {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_BLOCK_COUNT;
    return 0;
  }
  if (max_steps < 1u || max_steps > (uint8_t)WAFEX_CIR4_MAX_STEPS) {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_STEP_LIMIT;
    return 0;
  }
  if (total_recs > (uint32_t)WAFEX_CIR3_MAX_RECORDS) {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_REC_COUNT;
    return 0;
  }
  const uint32_t expected_bytes =
      (uint32_t)WAFEX_CIR4_HEADER_BYTES +
      (uint32_t)block_count * (uint32_t)WAFEX_CIR4_BLOCK_BYTES +
      total_recs * (uint32_t)WAFEX_CIR3_RECORD_BYTES;
  if (total_bytes != expected_bytes || buf_len != (size_t)expected_bytes) {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_LENGTH;
    return 0;
  }
  if (!is_canonical_rip(entry_rip)) {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_RIP;
    return 0;
  }

  const uint8_t *blk_base = buf + (size_t)WAFEX_CIR4_HEADER_BYTES;
  const uint8_t *rec_base = blk_base + (size_t)block_count * (size_t)WAFEX_CIR4_BLOCK_BYTES;

  Cir4BlkInfo local_blks[WAFEX_CIR4_MAX_BLOCKS];
  Cir4BlkInfo *blks = opt_blks ? opt_blks : local_blks;
  uint64_t gen_def[WAFEX_CIR4_MAX_BLOCKS];
  uint64_t upward_use[WAFEX_CIR4_MAX_BLOCKS];
  uint64_t in_def[WAFEX_CIR4_MAX_BLOCKS];
  uint64_t all_upward_use = 0u;
  uint32_t rec_cursor = 0u;
  uint32_t needs_read = 0u;
  uint32_t needs_write = 0u;

  for (uint32_t b = 0; b < (uint32_t)block_count; ++b) {
    const uint8_t *bd = blk_base + (size_t)b * (size_t)WAFEX_CIR4_BLOCK_BYTES;
    const uint16_t rec_start = read_u16_le(bd + 0);
    const uint16_t rec_count = read_u16_le(bd + 2);
    const uint8_t term_kind = bd[4];
    const uint8_t cond_kind = bd[5];
    const uint8_t edge_flags = bd[6];
    const uint8_t guest_insns = bd[7];
    const uint64_t ft_target = read_u64_le(bd + 8);
    const uint64_t tk_target = read_u64_le(bd + 16);

    if ((uint32_t)rec_start != rec_cursor || (uint32_t)rec_count > total_recs - rec_cursor) {
      *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_REC_COUNT;
      return 0;
    }
    const uint8_t *blk_recs = rec_base + (size_t)rec_cursor * (size_t)WAFEX_CIR3_RECORD_BYTES;
    rec_cursor += (uint32_t)rec_count;

    if ((edge_flags & ~0x07u) != 0u) {
      *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
      return 0;
    }
    const int ft_int = (edge_flags & (uint8_t)WAFEX_CIR4_EDGE_FT_INTERNAL) != 0;
    const int tk_int = (edge_flags & (uint8_t)WAFEX_CIR4_EDGE_TK_INTERNAL) != 0;
    const int temp_pred = (edge_flags & (uint8_t)WAFEX_CIR4_EDGE_TEMP_PRED) != 0;
    if (temp_pred) {
      if (term_kind != (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC) {
        *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        return 0;
      }
      if (rec_count == 0u) {
        *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_REC_COUNT;
        return 0;
      }
      const uint8_t *pred =
          blk_recs + (size_t)(rec_count - 1u) * (size_t)WAFEX_CIR3_RECORD_BYTES;
      const uint8_t pfm = pred[5];
      const int is_and = (pred[0] == (uint8_t)WAFEX_CIR3_OP_AND);
      const int is_sub = (pred[0] == (uint8_t)WAFEX_CIR3_OP_SUB);
      const int pred_reg_ok =
          (pfm == (uint8_t)(WAFEX_CIR3_FM_DISCARD_DST | WAFEX_CIR3_FM_WRITE_NZCV)) &&
          (is_sub || pred[3] == pred[4]) && read_u64_le(pred + 8) == 0u;
      const int pred_imm_ok =
          (pfm == (uint8_t)(WAFEX_CIR3_FM_DISCARD_DST | WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_IMM_MODE)) &&
          pred[4] == 0u;
      if ((!is_and && !is_sub) ||
          (pred[1] != 4u && pred[1] != 8u) ||
          pred[2] != 0u ||
          read_u16_le(pred + 6) != 0u ||
          (!pred_reg_ok && !pred_imm_ok)) {
        *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND;
        return 0;
      }
    }

    if (guest_insns > (uint8_t)WAFEX_CIR3_MAX_GUEST_INSNS ||
        (rec_count > 0u && guest_insns == 0u)) {
      *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_GUEST_INSNS;
      return 0;
    }

    if (term_kind == (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE) {
      if (cond_kind != 0u) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_COND; return 0; }
      if (tk_int || tk_target != 0u) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_RIP; return 0; }
      if (ft_int ? ft_target >= (uint64_t)block_count : !is_canonical_rip(ft_target)) {
        *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_RIP;
        return 0;
      }
      if (rec_count == 0u && !ft_int) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_REC_COUNT; return 0; }
    } else if (term_kind == (uint8_t)WAFEX_CIR3_TERM_DIRECT_JMP) {
      if (cond_kind != 0u) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_COND; return 0; }
      if (ft_int || !is_canonical_rip(ft_target)) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_RIP; return 0; }
      if (tk_int ? tk_target >= (uint64_t)block_count : !is_canonical_rip(tk_target)) {
        *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_RIP;
        return 0;
      }
    } else if (term_kind == (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC) {
      if (cond_kind > 15u) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_COND; return 0; }
      if (ft_int ? ft_target >= (uint64_t)block_count : !is_canonical_rip(ft_target)) {
        *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_RIP;
        return 0;
      }
      if (tk_int ? tk_target >= (uint64_t)block_count : !is_canonical_rip(tk_target)) {
        *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_RIP;
        return 0;
      }
    } else if (term_kind == (uint8_t)WAFEX_CIR3_TERM_CALL_REL) {
      if (edge_flags != 0u) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND; return 0; }
      if (cond_kind != 0u) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_COND; return 0; }
      if (!is_canonical_rip(ft_target) || !is_canonical_rip(tk_target)) {
        *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_RIP;
        return 0;
      }
      needs_write = 1u;
    } else if (term_kind == (uint8_t)WAFEX_CIR3_TERM_RET) {
      if (edge_flags != 0u) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND; return 0; }
      if (cond_kind != 0u) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_COND; return 0; }
      if (!is_canonical_rip(ft_target) || tk_target != 0u) {
        *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_RIP;
        return 0;
      }
      needs_read = 1u;
    } else if (term_kind == (uint8_t)WAFEX_CIR3_TERM_INDIRECT_JMP) {
      if (edge_flags != 0u) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND; return 0; }
      if (ft_target != 0u || tk_target != 0u) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_RIP; return 0; }
      if (cond_kind >= (uint8_t)WAFEX_CIR3_SLOT_COUNT) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_SLOT; return 0; }
    } else {
      *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_TERM;
      return 0;
    }

    uint64_t local_def = 0u;
    uint64_t local_use = 0u;
    uint32_t blk_seen_store = 0u;
    uint32_t blk_stores = (term_kind == (uint8_t)WAFEX_CIR3_TERM_CALL_REL) ? 1u : 0u;
    const uint8_t *rec = blk_recs;
    for (uint32_t i = 0; i < (uint32_t)rec_count; ++i, rec += WAFEX_CIR3_RECORD_BYTES) {
      const uint32_t op = rec[0];
      if (__builtin_expect((uint32_t)(op - 1u) < 14u, 1)) {
        const uint32_t width = rec[1];
        const uint32_t dst = rec[2];
        const uint32_t src = rec[3];
        const uint32_t src2 = rec[4];
        const uint32_t fm = rec[5];
        const Cir3ValOpEnt e = kCir3ValOpTable[op];
        const uint32_t fl = e.flags;
        const uint32_t imm_mode = fm & 1u;
        const uint32_t discard = ((fl & 4u) != 0u) && ((fm & 0x10u) != 0u);
        const uint32_t fz = (uint32_t)(e.forbid_nz[imm_mode] | (uint8_t)discard);
        const uint32_t wbit = (width <= 8u) ? (uint32_t)kCir3WidthBit[width] : 0u;
        const uint32_t bad = (uint32_t)(read_u16_le(rec + 6) != 0u) |
                             (uint32_t)((dst | src | src2) >= 64u) |
                             (uint32_t)(!imm_mode && read_u64_le(rec + 8) != 0u) |
                             (uint32_t)((wbit & e.width_ok) == 0u) |
                             (uint32_t)((fl & 1u) ? (fm != e.fm_mask) : ((fm & (uint32_t)(uint8_t)~e.fm_mask) != 0u)) |
                             (uint32_t)(((fl & 2u) != 0u) && ((fm & 0x20u) != 0u) && width == 8u) |
                             (uint32_t)(((fz & 1u) && dst != 0u) || ((fz & 2u) && src != 0u) || ((fz & 4u) && src2 != 0u));
        if (__builtin_expect(!bad, 1)) {
          if ((fl & 0x10u) && src >= 16u && (local_def & (1ULL << src)) == 0ULL) local_use |= (1ULL << src);
          if (((fl & 0x40u) || ((fl & 0x20u) && !imm_mode)) && src2 >= 16u && (local_def & (1ULL << src2)) == 0ULL) {
            local_use |= (1ULL << src2);
          }
          if (op == (uint32_t)WAFEX_CIR3_OP_LOAD) needs_read = 1u;
          if (fl & 0x80u) { blk_stores += 1u; needs_write = 1u; }
          if ((fl & 0x08u) && !discard && dst >= 16u) local_def |= (1ULL << dst);
          continue;
        }
      }
      const uint32_t err = validate_cir3_record(rec, &local_def, &local_use, 0,
                                                &blk_seen_store, &blk_stores,
                                                &needs_read, &needs_write);
      if (__builtin_expect(err != (uint32_t)WAFEX_CIR3_OK, 0)) { *out_status = err; return 0; }
    }
    if (blk_stores > (uint32_t)WAFEX_CIR3_MAX_STORES) {
      *out_status = (uint32_t)WAFEX_CIR3_ERR_MULTI_STORE;
      return 0;
    }
    (void)blk_seen_store;
    if (term_kind == (uint8_t)WAFEX_CIR3_TERM_INDIRECT_JMP &&
        cond_kind >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
        (local_def & (1ULL << cond_kind)) == 0u) {
      local_use |= (1ULL << cond_kind);
    }

    blks[b].recs = blk_recs;
    blks[b].exec_recs = temp_pred ? (uint16_t)(rec_count - 1u) : rec_count;
    blks[b].term_kind = term_kind;
    blks[b].cond_kind = cond_kind;
    blks[b].edge_flags = edge_flags;
    blks[b].guest_insns = guest_insns;
    blks[b].ft_target = ft_target;
    blks[b].tk_target = tk_target;
    gen_def[b] = local_def;
    upward_use[b] = local_use;
    all_upward_use |= local_use;
  }
  if (rec_cursor != total_recs) {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_REC_COUNT;
    return 0;
  }

  // Must-def fixed-point across internal CFG edges starting from block 0.
  if (all_upward_use != 0u) {
    for (uint32_t b = 0; b < (uint32_t)block_count; ++b) {
      in_def[b] = 0u;
    }
    uint32_t reachable_mask = 1u;
    int changed = 1;
    while (changed) {
      changed = 0;
      for (uint32_t b = 0; b < (uint32_t)block_count; ++b) {
        if ((reachable_mask & (1u << b)) == 0u) continue;
        const uint8_t term_kind = blks[b].term_kind;
        const uint8_t edge_flags = blks[b].edge_flags;
        const uint64_t out_b = in_def[b] | gen_def[b];
        if ((term_kind == (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE ||
             term_kind == (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC) &&
            (edge_flags & (uint8_t)WAFEX_CIR4_EDGE_FT_INTERNAL) != 0) {
          const uint32_t succ = (uint32_t)blks[b].ft_target;
          const uint32_t sbit = 1u << succ;
          if ((reachable_mask & sbit) == 0u) {
            reachable_mask |= sbit; in_def[succ] = out_b; changed = 1;
          } else {
            const uint64_t next_in = in_def[succ] & out_b;
            if (next_in != in_def[succ]) { in_def[succ] = next_in; changed = 1; }
          }
        }
        if ((term_kind == (uint8_t)WAFEX_CIR3_TERM_DIRECT_JMP ||
             term_kind == (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC) &&
            (edge_flags & (uint8_t)WAFEX_CIR4_EDGE_TK_INTERNAL) != 0) {
          const uint32_t succ = (uint32_t)blks[b].tk_target;
          const uint32_t sbit = 1u << succ;
          if ((reachable_mask & sbit) == 0u) {
            reachable_mask |= sbit; in_def[succ] = out_b; changed = 1;
          } else {
            const uint64_t next_in = in_def[succ] & out_b;
            if (next_in != in_def[succ]) { in_def[succ] = next_in; changed = 1; }
          }
        }
      }
    }
    for (uint32_t b = 0; b < (uint32_t)block_count; ++b) {
      if ((reachable_mask & (1u << b)) != 0u && (upward_use[b] & ~in_def[b]) != 0u) {
        *out_status = (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
        return 0;
      }
    }
  }

  uint8_t meta = (uint8_t)(WAFEX_CIR3_META_VALIDATED | WAFEX_CIR3_META_IS_CIR4);
  if (needs_read) meta |= (uint8_t)WAFEX_CIR3_META_NEEDS_READ;
  if (needs_write) meta |= (uint8_t)WAFEX_CIR3_META_NEEDS_WRITE;
  *out_meta_flags = meta;
  *out_status = (uint32_t)WAFEX_CIR3_OK;
  if (opt_max_steps) *opt_max_steps = max_steps;
  return 1;
}

static int validate_cir3_blob(const uint8_t *buf, size_t buf_len,
                              uint8_t *out_meta_flags, uint32_t *out_status) {
  if (buf_len < (size_t)WAFEX_CIR3_HEADER_BYTES) {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_LENGTH;
    return 0;
  }
  if (read_u32_le(buf) != 0x33524943u /* "CIR3" */) {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_MAGIC;
    return 0;
  }

  const uint32_t total_bytes = read_u32_le(buf + 4);
  const uint64_t entry_rip = read_u64_le(buf + 8);
  const uint64_t fallthrough_rip = read_u64_le(buf + 16);
  const uint64_t taken_rip = read_u64_le(buf + 24);
  const uint8_t term_kind = buf[32];
  const uint8_t cond_kind = buf[33];
  const uint16_t guest_insns = read_u16_le(buf + 34);
  const uint32_t rec_count = read_u32_le(buf + 36);

  if (!is_canonical_rip(entry_rip) || !is_canonical_rip(fallthrough_rip)) {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_RIP;
    return 0;
  }
  if (term_kind == (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE ||
      term_kind == (uint8_t)WAFEX_CIR3_TERM_RET) {
    if (taken_rip != 0u) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_RIP; return 0; }
    if (cond_kind != 0u) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_COND; return 0; }
  } else if (term_kind == (uint8_t)WAFEX_CIR3_TERM_DIRECT_JMP ||
             term_kind == (uint8_t)WAFEX_CIR3_TERM_CALL_REL) {
    if (!is_canonical_rip(taken_rip)) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_RIP; return 0; }
    if (cond_kind != 0u) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_COND; return 0; }
  } else if (term_kind == (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC) {
    if (!is_canonical_rip(taken_rip)) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_RIP; return 0; }
    if (cond_kind > 15u) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_COND; return 0; }
  } else if (term_kind == (uint8_t)WAFEX_CIR3_TERM_INDIRECT_JMP) {
    if (fallthrough_rip != 0u || taken_rip != 0u) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_RIP; return 0; }
    if (cond_kind >= (uint8_t)WAFEX_CIR3_SLOT_COUNT) { *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_SLOT; return 0; }
  } else {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_TERM;
    return 0;
  }

  if (guest_insns < 1u || guest_insns > (uint16_t)WAFEX_CIR3_MAX_GUEST_INSNS) {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_GUEST_INSNS;
    return 0;
  }
  if (rec_count > (uint32_t)WAFEX_CIR3_MAX_RECORDS ||
      (rec_count == 0u && term_kind == (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE)) {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_REC_COUNT;
    return 0;
  }
  const uint32_t expected_bytes =
      (uint32_t)WAFEX_CIR3_HEADER_BYTES +
      rec_count * (uint32_t)WAFEX_CIR3_RECORD_BYTES;
  if (total_bytes != expected_bytes || buf_len != (size_t)expected_bytes) {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_BAD_LENGTH;
    return 0;
  }

  uint64_t static_def = 0u;
  uint32_t total_stores = (term_kind == (uint8_t)WAFEX_CIR3_TERM_CALL_REL) ? 1u : 0u;
  uint32_t seen_store = 0u;
  uint32_t needs_read = (term_kind == (uint8_t)WAFEX_CIR3_TERM_RET) ? 1u : 0u;
  uint32_t needs_write = (term_kind == (uint8_t)WAFEX_CIR3_TERM_CALL_REL) ? 1u : 0u;

  const uint8_t *vrec = buf + (size_t)WAFEX_CIR3_HEADER_BYTES;
  for (uint32_t i = 0; i < rec_count; ++i, vrec += WAFEX_CIR3_RECORD_BYTES) {
    const uint32_t op = vrec[0];
    if (__builtin_expect((uint32_t)(op - 1u) < 14u, 1)) {
      const uint32_t width = vrec[1];
      const uint32_t dst = vrec[2];
      const uint32_t src = vrec[3];
      const uint32_t src2 = vrec[4];
      const uint32_t fm = vrec[5];
      const Cir3ValOpEnt e = kCir3ValOpTable[op];
      const uint32_t fl = e.flags;
      const uint32_t imm_mode = fm & 1u;
      const uint32_t discard = ((fl & 4u) != 0u) && ((fm & 0x10u) != 0u);
      const uint32_t fz = (uint32_t)(e.forbid_nz[imm_mode] | (uint8_t)discard);
      const uint32_t wbit = (width <= 8u) ? (uint32_t)kCir3WidthBit[width] : 0u;
      const uint32_t bad = (uint32_t)(read_u16_le(vrec + 6) != 0u) |
                           (uint32_t)((dst | src | src2) >= 64u) |
                           (uint32_t)(!imm_mode && read_u64_le(vrec + 8) != 0u) |
                           (uint32_t)((wbit & e.width_ok) == 0u) |
                           (uint32_t)((fl & 1u) ? (fm != e.fm_mask) : ((fm & (uint32_t)(uint8_t)~e.fm_mask) != 0u)) |
                           (uint32_t)(((fl & 2u) != 0u) && ((fm & 0x20u) != 0u) && width == 8u) |
                           (uint32_t)(((fz & 1u) && dst != 0u) || ((fz & 2u) && src != 0u) || ((fz & 4u) && src2 != 0u));
      if (__builtin_expect(!bad, 1)) {
        if (__builtin_expect(((fl & 0x10u) && src >= 16u && (static_def & (1ULL << src)) == 0ULL) ||
                             (((fl & 0x40u) || ((fl & 0x20u) && !imm_mode)) && src2 >= 16u && (static_def & (1ULL << src2)) == 0ULL), 0)) {
          *out_status = (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
          return 0;
        }
        if (op == (uint32_t)WAFEX_CIR3_OP_LOAD) needs_read = 1u;
        if (fl & 0x80u) { total_stores += 1u; needs_write = 1u; }
        if ((fl & 0x08u) && !discard && dst >= 16u) static_def |= (1ULL << dst);
        continue;
      }
    }
    const uint32_t err = validate_cir3_record(vrec, &static_def, NULL, 1,
                                              &seen_store, &total_stores,
                                              &needs_read, &needs_write);
    if (__builtin_expect(err != (uint32_t)WAFEX_CIR3_OK, 0)) { *out_status = err; return 0; }
  }
  if (total_stores > (uint32_t)WAFEX_CIR3_MAX_STORES) {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_MULTI_STORE;
    return 0;
  }
  (void)seen_store;
  if (term_kind == (uint8_t)WAFEX_CIR3_TERM_INDIRECT_JMP &&
      cond_kind >= (uint8_t)WAFEX_CIR3_GPR_COUNT &&
      (static_def & (1ULL << cond_kind)) == 0u) {
    *out_status = (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP;
    return 0;
  }

  uint8_t meta = (uint8_t)WAFEX_CIR3_META_VALIDATED;
  if (needs_read) meta |= (uint8_t)WAFEX_CIR3_META_NEEDS_READ;
  if (needs_write) meta |= (uint8_t)WAFEX_CIR3_META_NEEDS_WRITE;
  if (total_stores > 1u) meta |= (uint8_t)WAFEX_CIR3_META_MULTI_STORE;
  *out_meta_flags = meta;
  *out_status = (uint32_t)WAFEX_CIR3_OK;
  return 1;
}

WAFEX_CIR_INLINE int check_mem_ops_for_meta(uint8_t meta, const WafexColdIRMemOps *mem_ops,
                                             WafexColdIR2BResult *out_result) {
  const int needs_read = (meta & (uint8_t)WAFEX_CIR3_META_NEEDS_READ) != 0;
  const int needs_write = (meta & (uint8_t)WAFEX_CIR3_META_NEEDS_WRITE) != 0;
  const int multi_store = (meta & (uint8_t)WAFEX_CIR3_META_MULTI_STORE) != 0;
  if ((needs_read || needs_write) && !mem_ops) {
    return fail3(out_result, WAFEX_CIR3_ERR_NO_MEM_OPS);
  }
  if ((needs_read || multi_store) && (!mem_ops || !mem_ops->read)) {
    return fail3(out_result, WAFEX_CIR3_ERR_NO_MEM_OPS);
  }
  if (needs_write && (!mem_ops->probe_write || !mem_ops->write)) {
    return fail3(out_result, WAFEX_CIR3_ERR_NO_MEM_OPS);
  }
  return 1;
}

WAFEX_CIR_NOINLINE static uint32_t exec_cir3_record_slow(
    Cir3ShadowState *st,
    const uint8_t *rec,
    const WafexColdIRMemOps *mem_ops) {
  return exec_cir3_record(st, rec, mem_ops);
}

WAFEX_CIR_INLINE uint32_t exec_cir_records_fast(Cir3ShadowState *st,
                                                 const uint8_t *rec,
                                                 uint32_t count,
                                                 const WafexColdIRMemOps *mem_ops) {
  static const uint64_t kFastMasks[9] = {
      0ULL, 0xffULL, 0xffffULL, 0ULL, 0xffffffffULL, 0ULL, 0ULL, 0ULL,
      0xffffffffffffffffULL};
  uint64_t *const slots = st->slots;
  const uint8_t *const end = rec + (size_t)count * (size_t)WAFEX_CIR3_RECORD_BYTES;

  for (; rec != end; rec += WAFEX_CIR3_RECORD_BYTES) {
    const uint8_t op = rec[0];
    const uint8_t width = rec[1];
    switch (op) {
      case WAFEX_CIR3_OP_CONST:
        slots[rec[2]] = read_u64_le(rec + 8) & kFastMasks[width];
        break;
      case WAFEX_CIR3_OP_COPY:
        slots[rec[2]] = slots[rec[3]] & kFastMasks[width];
        break;
      case WAFEX_CIR3_OP_NOT:
        slots[rec[2]] = (~slots[rec[3]]) & kFastMasks[width];
        break;
      case WAFEX_CIR3_OP_ADD: {
        const uint8_t fm = rec[5];
        const uint64_t mask = kFastMasks[width];
        const uint64_t a = slots[rec[3]] & mask;
        const uint64_t b = ((fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) ? read_u64_le(rec + 8) : slots[rec[4]]) & mask;
        const uint64_t res = (a + b) & mask;
        if ((fm & ~0x01u) != 0u) {
          const uint32_t sbit = (uint32_t)width * 8u - 1u;
          if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_NZCV) {
            st->sf = (uint32_t)((res >> sbit) & 1u);
            st->zf = (res == 0u) ? 1u : 0u;
            st->cf = (res < a) ? 1u : 0u;
            st->of = (uint32_t)((((~(a ^ b)) & (a ^ res)) >> sbit) & 1u);
            st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
          }
          if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_PF) {
            const uint32_t old_pf = st->pf_raw;
            st->pf_raw = (uint32_t)(res & 0xffu);
            st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_PF;
            if (!(fm & (uint8_t)WAFEX_CIR3_FM_WRITE_AF) && ((old_pf ^ st->pf_raw) & 0x10u) != 0u) {
              st->af_raw = (st->af_raw ^ 0x10u) & 0x10u;
              st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_AF;
            }
          }
          if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_AF) {
            st->af_raw = (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_PF)
                             ? (uint32_t)((a ^ b) & 0x10u)
                             : (uint32_t)(((a ^ b ^ res) ^ st->pf_raw) & 0x10u);
            st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_AF;
          }
          if (fm & (uint8_t)WAFEX_CIR3_FM_DISCARD_DST) break;
        }
        slots[rec[2]] = res;
        break;
      }
      case WAFEX_CIR3_OP_SUB: {
        const uint8_t fm = rec[5];
        const uint64_t mask = kFastMasks[width];
        const uint64_t a = slots[rec[3]] & mask;
        const uint64_t b = ((fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) ? read_u64_le(rec + 8) : slots[rec[4]]) & mask;
        const uint64_t res = (a - b) & mask;
        if ((fm & ~0x01u) != 0u) {
          const uint32_t sbit = (uint32_t)width * 8u - 1u;
          if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_NZCV) {
            st->sf = (uint32_t)((res >> sbit) & 1u);
            st->zf = (res == 0u) ? 1u : 0u;
            st->cf = (a < b) ? 1u : 0u;
            st->of = (uint32_t)((((a ^ b) & (a ^ res)) >> sbit) & 1u);
            st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
          }
          if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_PF) {
            const uint32_t old_pf = st->pf_raw;
            st->pf_raw = (uint32_t)(res & 0xffu);
            st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_PF;
            if (!(fm & (uint8_t)WAFEX_CIR3_FM_WRITE_AF) && ((old_pf ^ st->pf_raw) & 0x10u) != 0u) {
              st->af_raw = (st->af_raw ^ 0x10u) & 0x10u;
              st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_AF;
            }
          }
          if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_AF) {
            st->af_raw = (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_PF)
                             ? (uint32_t)((a ^ b) & 0x10u)
                             : (uint32_t)(((a ^ b ^ res) ^ st->pf_raw) & 0x10u);
            st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_AF;
          }
          if (fm & (uint8_t)WAFEX_CIR3_FM_DISCARD_DST) break;
        }
        slots[rec[2]] = res;
        break;
      }
      case WAFEX_CIR3_OP_AND:
      case WAFEX_CIR3_OP_OR:
      case WAFEX_CIR3_OP_XOR: {
        const uint8_t fm = rec[5];
        const uint64_t mask = kFastMasks[width];
        const uint64_t a = slots[rec[3]] & mask;
        const uint64_t b = ((fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) ? read_u64_le(rec + 8) : slots[rec[4]]) & mask;
        const uint64_t res = (op == (uint8_t)WAFEX_CIR3_OP_AND) ? (a & b)
                           : (op == (uint8_t)WAFEX_CIR3_OP_OR)  ? (a | b) : (a ^ b);
        if ((fm & ~0x01u) != 0u) {
          if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_NZCV) {
            const uint32_t sbit = (uint32_t)width * 8u - 1u;
            st->sf = (uint32_t)((res >> sbit) & 1u);
            st->zf = (res == 0u) ? 1u : 0u;
            st->cf = 0u; st->of = 0u; st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_NZCV;
          }
          if (fm & (uint8_t)WAFEX_CIR3_FM_WRITE_PF) {
            st->pf_raw = (uint32_t)(res & 0xffu);
            st->dirty_flags |= (uint8_t)WAFEX_CIR_DF_PF;
          }
          if (fm & (uint8_t)WAFEX_CIR3_FM_DISCARD_DST) break;
        }
        slots[rec[2]] = res;
        break;
      }
      case WAFEX_CIR3_OP_LOAD: {
        const uint8_t fm = rec[5];
        const uint64_t ea = slots[rec[3]] + ((fm & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) ? read_u64_le(rec + 8) : 0u);
        uint64_t raw = 0u;
        if (st->pending_store_count == 0u) {
          if (!is_canonical_same_page_ea(ea, width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_EA;
          if (mem_ops->read(mem_ops->ctx, ea, width, &raw) != 0) return (uint32_t)WAFEX_CIR3_ERR_MEM_READ_FAULT;
        } else {
          const uint32_t err = shadow_load_with_forward(st, ea, width, mem_ops, &raw);
          if (err != (uint32_t)WAFEX_CIR3_OK) return err;
        }
        slots[rec[2]] = (fm & (uint8_t)WAFEX_CIR3_FM_SIGN_EXTEND)
                            ? sign_extend_val(raw, width)
                            : (raw & kFastMasks[width]);
        break;
      }
      case WAFEX_CIR3_OP_STORE: {
        const uint64_t ea = slots[rec[3]] + ((rec[5] & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) ? read_u64_le(rec + 8) : 0u);
        if (!is_canonical_same_page_ea(ea, width)) return (uint32_t)WAFEX_CIR3_ERR_BAD_EA;
        if (mem_ops->probe_write(mem_ops->ctx, ea, width) != 0) return (uint32_t)WAFEX_CIR3_ERR_MEM_PROBE_FAULT;
        const uint32_t cnt = st->pending_store_count;
        if (cnt >= (uint32_t)WAFEX_CIR3_MAX_STORES) return (uint32_t)WAFEX_CIR3_ERR_MULTI_STORE;
        if (cnt >= 1u && !mem_ops->read) return (uint32_t)WAFEX_CIR3_ERR_NO_MEM_OPS;
        st->store_ea[cnt] = ea;
        st->store_width[cnt] = width;
        st->store_val[cnt] = slots[rec[4]] & kFastMasks[width];
        st->pending_store_count = cnt + 1u;
        break;
      }
      default: {
        const uint32_t err = exec_cir3_record_slow(st, rec, mem_ops);
        if (err != (uint32_t)WAFEX_CIR3_OK) return err;
        break;
      }
    }
  }
  return (uint32_t)WAFEX_CIR3_OK;
}

static int exec_cir4_ondemand(uint8_t *frame, const uint8_t *buf, uint8_t meta,
                              uint32_t budget, const WafexColdIRMemOps *mem_ops,
                              WafexColdIR2BResult *out_result) {
  const uint64_t entry_rip = read_u64_le(buf + 8);
  if (entry_rip != read_u64_le(frame + SnapshotRip)) {
    return fail3(out_result, WAFEX_CIR3_ERR_ENTRY_RIP_MISMATCH);
  }
  if (!check_mem_ops_for_meta(meta, mem_ops, out_result)) return 0;

  const uint8_t block_count = buf[16];
  const uint8_t max_steps = buf[17];
  const uint8_t *const blk_base = buf + (size_t)WAFEX_CIR4_HEADER_BYTES;
  const uint8_t *const rec_base = blk_base + (size_t)block_count * (size_t)WAFEX_CIR4_BLOCK_BYTES;

  Cir3ShadowState st;
  init_shadow_state(&st, frame);
  uint32_t cur_blk = 0u;
  uint32_t accum_insns = 0u;
  uint32_t step = 0u;
  uint32_t exited = 0u;
  uint32_t exit_taken = 0u;
  uint64_t next_rip = 0u;

  while (step < (uint32_t)max_steps) {
    const uint8_t *bd = blk_base + (size_t)cur_blk * (size_t)WAFEX_CIR4_BLOCK_BYTES;
    const uint16_t rec_start = read_u16_le(bd + 0);
    const uint16_t rec_count = read_u16_le(bd + 2);
    const uint8_t term_kind = bd[4];
    const uint8_t cond_kind = bd[5];
    const uint8_t edge_flags = bd[6];
    const uint8_t guest_insns = bd[7];

    if ((uint32_t)guest_insns > budget - accum_insns) {
      return fail3(out_result, WAFEX_CIR3_ERR_INSUFFICIENT_BUDGET);
    }
    const int temp_pred = (edge_flags & (uint8_t)WAFEX_CIR4_EDGE_TEMP_PRED) != 0;
    const uint32_t exec_recs = temp_pred ? ((uint32_t)rec_count - 1u) : (uint32_t)rec_count;
    const uint8_t *rec = rec_base + (size_t)rec_start * (size_t)WAFEX_CIR3_RECORD_BYTES;
    if (exec_recs != 0u) {
      const uint32_t err = exec_cir_records_fast(&st, rec, exec_recs, mem_ops);
      if (err != (uint32_t)WAFEX_CIR3_OK) return fail3(out_result, err);
      rec += (size_t)exec_recs * (size_t)WAFEX_CIR3_RECORD_BYTES;
    }
    accum_insns += (uint32_t)guest_insns;
    ++step;

    if (term_kind == (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE) {
      const uint64_t ft_target = read_u64_le(bd + 8);
      if ((edge_flags & (uint8_t)WAFEX_CIR4_EDGE_FT_INTERNAL) != 0) {
        cur_blk = (uint32_t)ft_target;
        continue;
      }
      exit_taken = 0u; next_rip = ft_target; exited = 1u; break;
    } else if (term_kind == (uint8_t)WAFEX_CIR3_TERM_DIRECT_JMP) {
      const uint64_t tk_target = read_u64_le(bd + 16);
      if ((edge_flags & (uint8_t)WAFEX_CIR4_EDGE_TK_INTERNAL) != 0) {
        cur_blk = (uint32_t)tk_target;
        continue;
      }
      exit_taken = 1u; next_rip = tk_target; exited = 1u; break;
    } else if (term_kind == (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC) {
      const int needs_pf = (cond_kind & 0x0eu) == 0x0au;
      uint32_t t = 0u;
      if (temp_pred) {
        const uint8_t *pred = rec;
        const uint8_t pw = pred[1];
        const uint32_t sbit = (pw == 4u) ? 31u : 63u;
        const uint64_t mask = (pw == 4u) ? 0xffffffffULL : 0xffffffffffffffffULL;
        const uint64_t a = st.slots[pred[3]] & mask;
        const uint64_t b = (pred[5] & (uint8_t)WAFEX_CIR3_FM_IMM_MODE) != 0
            ? (read_u64_le(pred + 8) & mask)
            : (st.slots[pred[4]] & mask);
        uint64_t pv;
        uint32_t t_cf = 0u;
        uint32_t t_of = 0u;
        if (pred[0] == (uint8_t)WAFEX_CIR3_OP_SUB) {
          pv = (a - b) & mask;
          t_cf = (a < b) ? 1u : 0u;
          t_of = (uint32_t)((((a ^ b) & (a ^ pv)) >> sbit) & 1u);
        } else {
          pv = a & b;
        }
        const uint32_t t_sf = (uint32_t)((pv >> sbit) & 1u);
        const uint32_t t_zf = (pv == 0u) ? 1u : 0u;
        const uint32_t t_pf = needs_pf ? pf_from_raw((uint32_t)(pv & 0xffu)) : 0u;
        t = eval_jcc(cond_kind, t_sf, t_zf, t_cf, t_of, t_pf);
      } else {
        const uint32_t pf = needs_pf ? pf_from_raw(st.pf_raw) : 0u;
        t = eval_jcc(cond_kind, st.sf, st.zf, st.cf, st.of, pf);
      }
      if (t) {
        const uint64_t tk_target = read_u64_le(bd + 16);
        if ((edge_flags & (uint8_t)WAFEX_CIR4_EDGE_TK_INTERNAL) != 0) {
          cur_blk = (uint32_t)tk_target;
          continue;
        }
        exit_taken = 1u; next_rip = tk_target; exited = 1u; break;
      } else {
        const uint64_t ft_target = read_u64_le(bd + 8);
        if ((edge_flags & (uint8_t)WAFEX_CIR4_EDGE_FT_INTERNAL) != 0) {
          cur_blk = (uint32_t)ft_target;
          continue;
        }
        exit_taken = 0u; next_rip = ft_target; exited = 1u; break;
      }
    } else if (term_kind == (uint8_t)WAFEX_CIR3_TERM_CALL_REL) {
      const uint64_t ft_target = read_u64_le(bd + 8);
      const uint64_t tk_target = read_u64_le(bd + 16);
      const uint64_t push_ea = st.slots[WAFEX_CIR3_RSP_SLOT] - 8u;
      if (!is_canonical_same_page_ea(push_ea, 8u)) return fail3(out_result, WAFEX_CIR3_ERR_BAD_EA);
      if (mem_ops->probe_write(mem_ops->ctx, push_ea, 8u) != 0) {
        return fail3(out_result, WAFEX_CIR3_ERR_MEM_PROBE_FAULT);
      }
      if (st.pending_store_count >= (uint32_t)WAFEX_CIR3_MAX_STORES) {
        return fail3(out_result, WAFEX_CIR3_ERR_MULTI_STORE);
      }
      st.store_ea[st.pending_store_count] = push_ea;
      st.store_width[st.pending_store_count] = 8u;
      st.store_val[st.pending_store_count] = ft_target;
      st.pending_store_count += 1u;
      st.slots[WAFEX_CIR3_RSP_SLOT] = push_ea;
      exit_taken = 1u; next_rip = tk_target; exited = 1u; break;
    } else if (term_kind == (uint8_t)WAFEX_CIR3_TERM_RET) {
      const uint64_t pop_ea = st.slots[WAFEX_CIR3_RSP_SLOT];
      uint64_t ret_rip = 0u;
      const uint32_t err = shadow_load_with_forward(&st, pop_ea, 8u, mem_ops, &ret_rip);
      if (err != (uint32_t)WAFEX_CIR3_OK) return fail3(out_result, err);
      if (!is_canonical_rip(ret_rip)) return fail3(out_result, WAFEX_CIR3_ERR_BAD_RET_RIP);
      st.slots[WAFEX_CIR3_RSP_SLOT] = pop_ea + 8u;
      exit_taken = 1u; next_rip = ret_rip; exited = 1u; break;
    } else { // WAFEX_CIR3_TERM_INDIRECT_JMP
      const uint64_t target_rip = st.slots[cond_kind];
      if (!is_canonical_rip(target_rip)) return fail3(out_result, WAFEX_CIR3_ERR_BAD_RET_RIP);
      exit_taken = 1u; next_rip = target_rip; exited = 1u; break;
    }
  }

  if (!exited) return fail3(out_result, WAFEX_CIR3_ERR_STEP_LIMIT);
  if (accum_insns == 0u) return fail3(out_result, WAFEX_CIR3_ERR_BAD_GUEST_INSNS);
  if (st.caspair_armed != 0u) return fail3(out_result, WAFEX_CIR3_ERR_BAD_OPERAND);

  return commit_cir3_phase3(&st, frame, mem_ops, accum_insns, next_rip, exit_taken, out_result);
}

static int exec_cir3_validated(uint8_t *frame, const uint8_t *buf, uint8_t meta,
                               uint32_t budget, const WafexColdIRMemOps *mem_ops,
                               WafexColdIR2BResult *out_result) {
  const uint64_t entry_rip = read_u64_le(buf + 8);
  if (entry_rip != read_u64_le(frame + SnapshotRip)) {
    return fail3(out_result, WAFEX_CIR3_ERR_ENTRY_RIP_MISMATCH);
  }
  const uint16_t guest_insns = read_u16_le(buf + 34);
  if ((uint32_t)guest_insns > budget) {
    return fail3(out_result, WAFEX_CIR3_ERR_INSUFFICIENT_BUDGET);
  }
  if (!check_mem_ops_for_meta(meta, mem_ops, out_result)) return 0;

  const uint64_t fallthrough_rip = read_u64_le(buf + 16);
  const uint64_t taken_rip = read_u64_le(buf + 24);
  const uint8_t term_kind = buf[32];
  const uint8_t cond_kind = buf[33];
  const uint32_t rec_count = read_u32_le(buf + 36);

  Cir3ShadowState st;
  init_shadow_state(&st, frame);

  const uint8_t *erec = buf + (size_t)WAFEX_CIR3_HEADER_BYTES;
  if (rec_count != 0u) {
    const uint32_t err = exec_cir_records_fast(&st, erec, rec_count, mem_ops);
    if (err != (uint32_t)WAFEX_CIR3_OK) {
      return fail3(out_result, err);
    }
  }

  uint32_t taken = 0u;
  uint64_t next_rip = fallthrough_rip;
  if (term_kind == (uint8_t)WAFEX_CIR3_TERM_DIRECT_JMP) {
    taken = 1u;
    next_rip = taken_rip;
  } else if (term_kind == (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC) {
    const uint32_t pf = ((cond_kind & 0x0eu) == 0x0au) ? pf_from_raw(st.pf_raw) : 0u;
    taken = eval_jcc(cond_kind, st.sf, st.zf, st.cf, st.of, pf);
    next_rip = taken ? taken_rip : fallthrough_rip;
  } else if (term_kind == (uint8_t)WAFEX_CIR3_TERM_CALL_REL) {
    const uint64_t push_ea = st.slots[WAFEX_CIR3_RSP_SLOT] - 8u;
    if (!is_canonical_same_page_ea(push_ea, 8u)) {
      return fail3(out_result, WAFEX_CIR3_ERR_BAD_EA);
    }
    if (mem_ops->probe_write(mem_ops->ctx, push_ea, 8u) != 0) {
      return fail3(out_result, WAFEX_CIR3_ERR_MEM_PROBE_FAULT);
    }
    if (st.pending_store_count >= (uint32_t)WAFEX_CIR3_MAX_STORES) {
      return fail3(out_result, WAFEX_CIR3_ERR_MULTI_STORE);
    }
    st.store_ea[st.pending_store_count] = push_ea;
    st.store_width[st.pending_store_count] = 8u;
    st.store_val[st.pending_store_count] = fallthrough_rip;
    st.pending_store_count += 1u;
    st.slots[WAFEX_CIR3_RSP_SLOT] = push_ea;
    taken = 1u;
    next_rip = taken_rip;
  } else if (term_kind == (uint8_t)WAFEX_CIR3_TERM_RET) {
    const uint64_t pop_ea = st.slots[WAFEX_CIR3_RSP_SLOT];
    uint64_t ret_rip = 0u;
    const uint32_t err = shadow_load_with_forward(&st, pop_ea, 8u, mem_ops, &ret_rip);
    if (err != (uint32_t)WAFEX_CIR3_OK) {
      return fail3(out_result, err);
    }
    if (!is_canonical_rip(ret_rip)) {
      return fail3(out_result, WAFEX_CIR3_ERR_BAD_RET_RIP);
    }
    st.slots[WAFEX_CIR3_RSP_SLOT] = pop_ea + 8u;
    taken = 1u;
    next_rip = ret_rip;
  } else if (term_kind == (uint8_t)WAFEX_CIR3_TERM_INDIRECT_JMP) {
    const uint64_t target_rip = st.slots[cond_kind];
    if (!is_canonical_rip(target_rip)) {
      return fail3(out_result, WAFEX_CIR3_ERR_BAD_RET_RIP);
    }
    taken = 1u;
    next_rip = target_rip;
  }

  if (st.caspair_armed != 0u) return fail3(out_result, WAFEX_CIR3_ERR_BAD_OPERAND);

  return commit_cir3_phase3(&st, frame, mem_ops, (uint32_t)guest_insns, next_rip, taken, out_result);
}

int WafexColdIR2BValidateBlob(const uint8_t *buf, size_t buf_len,
                              uint8_t *out_meta_flags, uint32_t *out_status) {
  uint32_t st = (uint32_t)WAFEX_CIR3_OK;
  uint8_t meta = 0u;
  if (!buf) {
    if (out_status) *out_status = (uint32_t)WAFEX_CIR3_ERR_NULL_ARG;
    return 0;
  }
  const int ok = (buf_len >= 4u && read_u32_le(buf) == 0x34524943u /* "CIR4" */)
                     ? validate_cir4_blob(buf, buf_len, &meta, &st, NULL, NULL)
                     : validate_cir3_blob(buf, buf_len, &meta, &st);
  if (out_status) *out_status = st;
  if (ok && out_meta_flags) *out_meta_flags = meta;
  return ok;
}

int WafexColdIR2BExecuteValidated(uint8_t *frame, size_t frame_size,
                                  const uint8_t *buf, size_t buf_len,
                                  uint8_t meta_flags, uint32_t budget,
                                  const WafexColdIRMemOps *mem_ops,
                                  WafexColdIR2BResult *out_result) {
  (void)buf_len;
  if (!out_result) return 0;
  if (!frame || !buf) return fail3(out_result, WAFEX_CIR3_ERR_NULL_ARG);
  if (frame_size < (size_t)SnapshotFrameSize) {
    return fail3(out_result, WAFEX_CIR3_ERR_FRAME_TOO_SMALL);
  }
  if ((meta_flags & (uint8_t)WAFEX_CIR3_META_VALIDATED) == 0u) {
    return fail3(out_result, WAFEX_CIR3_ERR_BAD_MAGIC);
  }
  if (meta_flags & (uint8_t)WAFEX_CIR3_META_IS_CIR4) {
    return exec_cir4_ondemand(frame, buf, meta_flags, budget, mem_ops, out_result);
  }
  return exec_cir3_validated(frame, buf, meta_flags, budget, mem_ops, out_result);
}

int WafexColdIR2BExecute(uint8_t *frame, size_t frame_size,
                         const uint8_t *buf, size_t buf_len,
                         uint32_t budget, const WafexColdIRMemOps *mem_ops,
                         WafexColdIR2BResult *out_result) {
  if (!out_result) return 0;
  if (!frame || !buf) return fail3(out_result, WAFEX_CIR3_ERR_NULL_ARG);
  if (frame_size < (size_t)SnapshotFrameSize) {
    return fail3(out_result, WAFEX_CIR3_ERR_FRAME_TOO_SMALL);
  }
  uint8_t meta = 0u;
  uint32_t vst = (uint32_t)WAFEX_CIR3_OK;
  if (buf_len >= 4u && read_u32_le(buf) == 0x34524943u /* "CIR4" */) {
    if (!validate_cir4_blob(buf, buf_len, &meta, &vst, NULL, NULL)) {
      return fail3(out_result, vst);
    }
    return exec_cir4_ondemand(frame, buf, meta, budget, mem_ops, out_result);
  }
  if (!validate_cir3_blob(buf, buf_len, &meta, &vst)) {
    return fail3(out_result, vst);
  }
  return exec_cir3_validated(frame, buf, meta, budget, mem_ops, out_result);
}
