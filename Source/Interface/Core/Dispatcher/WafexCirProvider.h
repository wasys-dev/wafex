// SPDX-License-Identifier: MIT
// TRANSPORT-ONLY FIXTURE — NOT a FEX IR interpreter, NOT for RC/perf!
// Per Codex 14:09 CST / H3 W334: WafexCirProviderEmitBlock() hand-decodes a
// minimal subset of x86 bytes before FEX and exists strictly as an offline
// wire-transport test fixture (default OFF). Do NOT expand this opcode list.
// The real FEX CIR3 export path is GenerateIR -> TryExportColdIR3Region
// (Source/Interface/Core/Interpreter/ColdIR2BExport.{h,cpp} + ColdIR3Bridge.{h,cpp},
// gated behind WAFEX_ENABLE_COLD_IR3=1, default 0).
//
// Zero libc, zero globals, safe for freestanding wasm64/wasm32 C/C++ and host tests.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef WAFEX_CIR_PROVIDER_HDR_BYTES
#define WAFEX_CIR_PROVIDER_HDR_BYTES 40u
#define WAFEX_CIR_PROVIDER_REC_BYTES 16u
#define WAFEX_CIR_PROVIDER_MAX_RECS 16u
#endif

static inline void wafex_cirp_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void wafex_cirp_wr64(uint8_t *p, uint64_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
    p[4] = (uint8_t)((v >> 32) & 0xffu);
    p[5] = (uint8_t)((v >> 40) & 0xffu);
    p[6] = (uint8_t)((v >> 48) & 0xffu);
    p[7] = (uint8_t)((v >> 56) & 0xffu);
}

static inline uint32_t wafex_cirp_rd32(const uint8_t *p) {
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void wafex_cirp_emit_rec(uint8_t *out, uint32_t *rec_count,
                                       uint8_t op, uint8_t width, uint8_t dst,
                                       uint8_t src, uint8_t src2, uint8_t fm,
                                       uint64_t imm) {
    uint8_t *r = out + WAFEX_CIR_PROVIDER_HDR_BYTES +
                 (size_t)(*rec_count) * WAFEX_CIR_PROVIDER_REC_BYTES;
    r[0] = op;
    r[1] = width;
    r[2] = dst;
    r[3] = src;
    r[4] = src2;
    r[5] = fm;
    r[6] = 0u;
    r[7] = 0u;
    wafex_cirp_wr64(r + 8u, imm);
    *rec_count += 1u;
}

/* Emits a real CIR3 wire blob for a fetched x86-64 slice at guest_pc.
 * Returns total CIR3 byte length (>= 40) on success, or 0 on fail-closed reject
 * (caller falls through to normal Wasm compilation). */
static inline uint32_t WafexCirProviderEmitBlock(uint64_t guest_pc,
                                                 const uint8_t *code,
                                                 uint32_t code_len,
                                                 uint32_t max_insns,
                                                 uint8_t *out_cir3,
                                                 uint32_t out_cap,
                                                 uint32_t *out_guest_insns,
                                                 uint32_t *out_guest_bytes) {
    if (!code || !out_cir3 || code_len == 0u || max_insns == 0u) return 0u;
    if (out_cap < WAFEX_CIR_PROVIDER_HDR_BYTES) return 0u;
    if (max_insns > 64u) max_insns = 64u;

    uint32_t off = 0u;
    uint32_t insns = 0u;
    uint32_t recs = 0u;
    uint8_t term = 0u;   /* STRAIGHTLINE */
    uint8_t cond = 0u;
    uint64_t ft_target = guest_pc;
    uint64_t tk_target = 0ULL;
    int ended = 0;

    while (off < code_len && insns < max_insns && !ended) {
        if (recs + 2u > WAFEX_CIR_PROVIDER_MAX_RECS) break;
        const size_t need_hdr = WAFEX_CIR_PROVIDER_HDR_BYTES +
                                (size_t)(recs + 2u) * WAFEX_CIR_PROVIDER_REC_BYTES;
        if (need_hdr > out_cap) break;

        const uint8_t b0 = code[off];
        /* 0x90: NOP */
        if (b0 == 0x90u) {
            off += 1u;
            insns += 1u;
            continue;
        }
        /* 0xc3: RET */
        if (b0 == 0xc3u) {
            off += 1u;
            insns += 1u;
            term = 4u; /* WAFEX_CIR3_TERM_RET */
            ft_target = 0ULL;
            tk_target = 0ULL;
            ended = 1;
            break;
        }
        /* 0xeb rel8: JMP rel8 */
        if (b0 == 0xebu) {
            if (off + 2u > code_len) return 0u;
            const int64_t rel = (int64_t)(int8_t)code[off + 1u];
            off += 2u;
            insns += 1u;
            term = 1u; /* WAFEX_CIR3_TERM_DIRECT_JMP */
            ft_target = guest_pc + off;
            tk_target = (uint64_t)((int64_t)(guest_pc + off) + rel);
            ended = 1;
            break;
        }
        /* 0xe9 rel32: JMP rel32 */
        if (b0 == 0xe9u) {
            if (off + 5u > code_len) return 0u;
            const int64_t rel = (int64_t)(int32_t)wafex_cirp_rd32(code + off + 1u);
            off += 5u;
            insns += 1u;
            term = 1u; /* WAFEX_CIR3_TERM_DIRECT_JMP */
            ft_target = guest_pc + off;
            tk_target = (uint64_t)((int64_t)(guest_pc + off) + rel);
            ended = 1;
            break;
        }
        /* 0xb8..0xbf imm32: MOV r32, imm32 (zero-extends to 64-bit, zero flags) */
        if (b0 >= 0xb8u && b0 <= 0xbfu) {
            if (off + 5u > code_len) return 0u;
            const uint8_t reg = (uint8_t)(b0 - 0xb8u);
            const uint32_t imm = wafex_cirp_rd32(code + off + 1u);
            wafex_cirp_emit_rec(out_cir3, &recs,
                                1u /* OP_CONST */, 8u, reg, 0u, 0u, 0x01u /* IMM */,
                                (uint64_t)imm);
            off += 5u;
            insns += 1u;
            continue;
        }
        /* 0x31 ModRM (mod=3, reg==rm): XOR r32, r32 (clears GPR, sets ZF=1/PF=1/CF=OF=SF=AF=0) */
        if (b0 == 0x31u) {
            if (off + 2u > code_len) return 0u;
            const uint8_t modrm = code[off + 1u];
            if ((modrm & 0xc0u) == 0xc0u) {
                const uint8_t r_reg = (uint8_t)((modrm >> 3) & 7u);
                const uint8_t r_rm = (uint8_t)(modrm & 7u);
                if (r_reg == r_rm) {
                    /* Match verified ColdIR2BExecute semantics:
                     *   SUB w=4, temp16 = 0 - 0 (writes NZCV: N=0,Z=1,!C=1,V=0, PF: 0->even)
                     *   STORE_AF 0 (clears AF)
                     *   CONST w=8, r_rm = 0 (zero-extends 64b) */
                    wafex_cirp_emit_rec(out_cir3, &recs,
                                        4u /* OP_SUB */, 4u, 16u, r_rm, r_rm,
                                        0x06u /* WRITE_NZCV | WRITE_PF */, 0ULL);
                    wafex_cirp_emit_rec(out_cir3, &recs,
                                        1u /* OP_CONST */, 8u, r_rm, 0u, 0u,
                                        0x01u /* IMM */, 0ULL);
                    off += 2u;
                    insns += 1u;
                    continue;
                }
            }
            return 0u;
        }
        /* 0x48 0x83 ModRM imm8: ADD/SUB r64, sext8(imm8) */
        if (b0 == 0x48u && off + 4u <= code_len && code[off + 1u] == 0x83u) {
            const uint8_t modrm = code[off + 2u];
            const uint8_t ext = (uint8_t)((modrm >> 3) & 7u);
            const uint8_t r_rm = (uint8_t)(modrm & 7u);
            if ((modrm & 0xc0u) == 0xc0u && (ext == 0u || ext == 5u)) {
                const uint64_t imm = (uint64_t)(int64_t)(int8_t)code[off + 3u];
                const uint8_t op = (ext == 0u) ? 3u /* OP_ADD */ : 4u /* OP_SUB */;
                wafex_cirp_emit_rec(out_cir3, &recs, op, 8u, r_rm, r_rm, 0u,
                                    0x0fu /* IMM | WRITE_NZCV | WRITE_PF | WRITE_AF */,
                                    imm);
                off += 4u;
                insns += 1u;
                continue;
            }
        }
        /* 0x48 0x89 ModRM (mod=3): MOV r64, r64 */
        if (b0 == 0x48u && off + 3u <= code_len && code[off + 1u] == 0x89u) {
            const uint8_t modrm = code[off + 2u];
            if ((modrm & 0xc0u) == 0xc0u) {
                const uint8_t r_reg = (uint8_t)((modrm >> 3) & 7u);
                const uint8_t r_rm = (uint8_t)(modrm & 7u);
                wafex_cirp_emit_rec(out_cir3, &recs,
                                    2u /* OP_COPY */, 8u, r_rm, r_reg, 0u, 0u, 0ULL);
                off += 3u;
                insns += 1u;
                continue;
            }
        }
        /* Unsupported opcode: stop before it if we already emitted >= 1 clean insn,
         * otherwise fail closed (return 0 -> Wasm fallback). */
        if (insns == 0u) return 0u;
        break;
    }

    if (insns == 0u || off == 0u) return 0u;
    if (!ended) {
        term = 0u; /* WAFEX_CIR3_TERM_STRAIGHTLINE */
        ft_target = guest_pc + off;
        tk_target = 0ULL;
    }

    const uint32_t total = WAFEX_CIR_PROVIDER_HDR_BYTES +
                           recs * WAFEX_CIR_PROVIDER_REC_BYTES;
    if (total > out_cap) return 0u;

    out_cir3[0] = 'C'; out_cir3[1] = 'I'; out_cir3[2] = 'R'; out_cir3[3] = '3';
    wafex_cirp_wr32(out_cir3 + 4u, total);
    wafex_cirp_wr64(out_cir3 + 8u, guest_pc);
    wafex_cirp_wr64(out_cir3 + 16u, ft_target);
    wafex_cirp_wr64(out_cir3 + 24u, tk_target);
    out_cir3[32] = term;
    out_cir3[33] = cond;
    out_cir3[34] = (uint8_t)insns;
    out_cir3[35] = 0u;
    wafex_cirp_wr32(out_cir3 + 36u, recs);

    if (out_guest_insns) *out_guest_insns = insns;
    if (out_guest_bytes) *out_guest_bytes = off;
    return total;
}

#ifdef __cplusplus
}
#endif
