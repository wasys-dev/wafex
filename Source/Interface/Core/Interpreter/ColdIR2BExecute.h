// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Internal experimental CIR2b ("CIR3") cold-block IR interpreter contract
// (NOT a public ABI, default-OFF).
// Companions: CIR1 (ColdIRExecute.{h,c}) and CIR2a (ColdIR2Execute.{h,c})
// remain 100% intact and unmodified.
//
// Extends CIR2a with ExternalMM GPR LOAD/STORE (1/2/4/8 B, zero/sign-extended)
// plus PUSH/POP/CALL_REL/RET under a strict zero-partial-side-effect invariant:
// - Total guest stores per block <= WAFEX_CIR3_MAX_STORES (16, including
//   CallRel implicit 8-byte push).
// - Safe Phase 2 shadow store-to-load forwarding (incl. Ret pop): exact
//   (ea, width) match forwards the most recent pending store value; partial
//   overlap rejects fail-closed with WAFEX_CIR3_ERR_LOAD_AFTER_STORE; disjoint
//   addresses read through mem_ops->read.
// - All guest reads and write-permission probes (incl. SMC guards) complete in
//   Phase 2 BEFORE any deferred store or SnapshotFrame byte commits in Phase 3.
// - When > 1 store is pending, mem_ops->read is REQUIRED and all original bytes
//   are pre-read BEFORE store #0 executes; if read is NULL or any pre-read
//   fails, execution aborts with zero writes (safe retryable fallback). If a
//   Phase 3 write fails, prior stores are rolled back in reverse order; if any
//   undo write itself fails, WAFEX_CIR3_ERR_MEM_ROLLBACK_FAILED is returned
//   with non-zero committed_store so callers never silently retry.
// - Zero libc dependency; safe for freestanding wasm64/wasm32 and host C/C++.

enum WafexColdIR2BConstants {
  WAFEX_CIR3_HEADER_BYTES = 40u,
  WAFEX_CIR3_RECORD_BYTES = 16u,
  WAFEX_CIR3_MAX_GUEST_INSNS = 64u,
  WAFEX_CIR3_MAX_RECORDS = 128u,
  WAFEX_CIR3_MAX_STORES = 16u,
  WAFEX_CIR3_GPR_COUNT = 16u,
  WAFEX_CIR3_RSP_SLOT = 4u,
  WAFEX_CIR3_SLOT_COUNT = 64u,
  WAFEX_CIR3_NZCV_BYTE_OFFSET = 27u, // RFLAG_NZCV_3_LOC inside SnapshotFlags
  WAFEX_CIR4_HEADER_BYTES = 24u,
  WAFEX_CIR4_BLOCK_BYTES = 24u,
  WAFEX_CIR4_MAX_BLOCKS = 32u,
  WAFEX_CIR4_MAX_STEPS = 32u,
};

enum WafexColdIR4HeaderFlags {
  WAFEX_CIR4_HDR_FLAG_SAFE_PRED = 0x01u,
};

enum WafexColdIR4EdgeFlags {
  WAFEX_CIR4_EDGE_FT_INTERNAL = 0x01u,
  WAFEX_CIR4_EDGE_TK_INTERNAL = 0x02u,
  WAFEX_CIR4_EDGE_TEMP_PRED = 0x04u,
};

enum WafexColdIR2BTermKind {
  WAFEX_CIR3_TERM_STRAIGHTLINE = 0u,
  WAFEX_CIR3_TERM_DIRECT_JMP = 1u,
  WAFEX_CIR3_TERM_DIRECT_JCC = 2u,
  WAFEX_CIR3_TERM_CALL_REL = 3u,
  WAFEX_CIR3_TERM_RET = 4u,
  WAFEX_CIR3_TERM_INDIRECT_JMP = 5u,
};

enum WafexColdIR2BFlagsMode {
  WAFEX_CIR3_FM_IMM_MODE = 0x01u,
  WAFEX_CIR3_FM_WRITE_NZCV = 0x02u,
  WAFEX_CIR3_FM_WRITE_PF = 0x04u,
  WAFEX_CIR3_FM_WRITE_AF = 0x08u,
  WAFEX_CIR3_FM_DISCARD_DST = 0x10u,
  WAFEX_CIR3_FM_SIGN_EXTEND = 0x20u,
};

enum WafexColdIR2BOp {
  WAFEX_CIR3_OP_CONST = 1u,
  WAFEX_CIR3_OP_COPY = 2u,
  WAFEX_CIR3_OP_ADD = 3u,
  WAFEX_CIR3_OP_SUB = 4u,
  WAFEX_CIR3_OP_AND = 5u,
  WAFEX_CIR3_OP_OR = 6u,
  WAFEX_CIR3_OP_XOR = 7u,
  WAFEX_CIR3_OP_SHL = 8u,
  WAFEX_CIR3_OP_SHR = 9u,
  WAFEX_CIR3_OP_SAR = 10u,
  WAFEX_CIR3_OP_NOT = 11u,
  WAFEX_CIR3_OP_LOAD = 12u,
  WAFEX_CIR3_OP_STORE = 13u,
  WAFEX_CIR3_OP_SELECT = 14u, // cmovcc/NZCVSelect: fm=(cond<<1)|imm_mode, src=true, src2/imm=false
  WAFEX_CIR3_OP_CTZ = 15u,    // FindLSB/tzcnt: width=1|2|4|8, fm=0, returns width*8 on 0
  WAFEX_CIR3_OP_CLZ = 16u,    // CountLeadingZeroes (fm=0) / FindMSB (fm=0x02): width=1|2|4|8
  WAFEX_CIR3_OP_BFE = 17u,    // Bitfield extract: fm=0x01 (u) | 0x21 (s), imm=bf_width|(lsb<<8)
  WAFEX_CIR3_OP_BFI = 18u,    // Bitfield insert: fm=0x01, src=dest_base, src2=insert, imm=bf_width|(lsb<<8)
  WAFEX_CIR3_OP_LOAD_NZCV = 19u, // Load FEX NZCV u32 word (bits 31..28 = N,Z,!C,V) into dst
  WAFEX_CIR3_OP_STORE_PF = 20u,  // Store low byte into pf_raw (fm=0 reg src, fm=0x01 imm)
  WAFEX_CIR3_OP_STORE_NZCV = 21u, // Store FEX NZCV u32 word (byte 3 = N,Z,!C,V,low) into shadow flags
  WAFEX_CIR3_OP_MUL = 22u,        // Mul: width=4|8, fm=0x00 mul / 0x01 umulh / 0x02 mulh, zero mem/flags
  WAFEX_CIR3_OP_ROR = 23u,        // Rotate right: width=4|8, fm=0x00 reg src2 / 0x01 imm, zero mem/flags
  WAFEX_CIR3_OP_REV = 24u,        // Byte-swap: width=2|4|8, fm=0x00, zero mem/flags
  WAFEX_CIR3_OP_STORE_AF = 25u,   // Store AF raw bit (val & 0x10) into shadow af_raw (fm=0 reg, 0x01 imm)
  WAFEX_CIR3_OP_SHIFT_NZCV = 26u, // x86 shift w/ flags: w=1|2|4|8, fm=(kind<<5)|DISCARD|PF|IMM
  WAFEX_CIR3_OP_SELECT_CC = 27u,  // cmovcc: w=1|2|4|8, fm=(cc<<4)|IMM, dst=cond?(src2|imm):src, zero flags
  WAFEX_CIR3_OP_ADC_SBB = 28u,    // ADC/SBB: w=1|2|4|8, fm=SBB(0x20)|DISCARD|AF|PF|NZCV|IMM, cin=cf
  WAFEX_CIR3_OP_BITTEST = 29u,    // BT/BTS/BTR/BTC: w=2|4|8, fm=(kind<<5)|DISCARD|IMM, cf=old bit
  WAFEX_CIR3_OP_MULH = 30u,       // UMULH/SMULH: w=4|8, fm=SIGNED(0x20)|IMM(0x01), zero flags
  WAFEX_CIR3_OP_BITCOUNT = 31u,   // POPCNT(0x00)/CTZ(0x20)/BSWAP(0x40): w=2|4|8, fm|0x04=POPCNT ZF
  WAFEX_CIR3_OP_LOAD_CTX_FIELD = 32u, // Read frame field: w=8, fm=0(DF 0|1)|1(FSBase)|2(GSBase), zero flags
  WAFEX_CIR3_OP_DIV_REM = 33u,    // UDIV/SDIV/UREM/SREM: w=4|8 (1|2|4|8 w/ HAS_UPPER=0x80,!SIGNED,rsv=up), fm=HAS_UPPER(0x80)|REM(0x40)|SIGNED(0x20)|IMM(0x01)
  WAFEX_CIR3_OP_STORE_DF = 34u,   // Set/clear DF (cld/std): w=1, fm=0x01 (IMM), imm=0|1, writes SnapshotFlags+10 (0x01|0xff)
  WAFEX_CIR3_OP_ROTATE_NZCV = 35u, // x86 ROL/ROR w/ CF+OF: w=1|2|4|8, fm=ROR(0x20)|DISCARD(0x10)|IMM(0x01)
  WAFEX_CIR3_OP_STACK_PUSH_POP = 36u, // PUSH/POP w/ Phase-2 rollback: w=2|4|8, fm=POP(0x20)|IMM(0x01, PUSH only), zero flags
  WAFEX_CIR3_OP_CARRY_INVERT = 37u, // Flip CF (FEX OP_CARRYINVERT: nzcv ^= 0x20000000): w=4, fm=0, PF/AF untouched
  WAFEX_CIR3_OP_RMIF_NZCV = 38u,  // FEX OP_RMIFNZCV: w=8, dst=0, src=val(or imm w/ fm&1), src2=rot(0..63), fm=(mask4<<4)|IMM
  WAFEX_CIR3_OP_EXTR = 39u,       // Funnel shift right (FEX OP_EXTR): w=4|8, fm=(lsb<<2)|0 (src=lo,src2=hi,imm=0) or fm=0 (imm=lsb)
  WAFEX_CIR3_OP_BSWAP = 40u,      // Alias for OP_REV=24u: byte-swap w=2|4|8, fm=0, zero flags
  WAFEX_CIR3_OP_BFE_W = 41u,      // Alias for OP_BFE=17u (w=4|8, fm=0x01 u | 0x21 s, imm=bf_width|(lsb<<8)); keeps OP_BFE=17u intact
  WAFEX_CIR3_OP_SET_SMALL_NZV = 42u, // FEX OP_SETSMALLNZV: w=1|2, fm=0, dst=src2=imm=0; preserves CF/PF/AF, sets N/Z/V from src
  WAFEX_CIR3_VEC_SLOTS = 24u,        // 0..15 architectural XMM, 16..23 internal temp scratch (never committed)
  WAFEX_CIR3_OP_VEC_LOAD = 43u,      // Load XMM/vec[dst 0..23]: w=1|2|4|8|16 (zext upper, cross-page OK), fm=0|1 (IMM offset), src=base, src2=0
  WAFEX_CIR3_OP_VEC_STORE = 44u,     // Store XMM/vec[src2 0..23]: w=1|2|4|8|16 (cross-page chunked, full Phase-2/3 rollback), fm=0|1, dst=0, src=base
  WAFEX_CIR3_OP_VEC_MOV = 45u,       // Copy vec[dst 0..23] = vec[src 0..23]: w=16, fm=0, src2=0, imm=0; zero flags, lazy load/dirty
  WAFEX_CIR3_OP_VEC_XOR = 46u,       // vec[dst 0..23] = vec[src] ^ vec[src2]: w=16, fm=0, imm=0; zero flags (src==src2 zeroes w/o load)
  WAFEX_CIR3_OP_VEC_AND = 47u,       // vec[dst 0..23] = vec[src] & vec[src2]: w=16, fm=0, imm=0; zero flags, lazy load/dirty
  WAFEX_CIR3_OP_VEC_OR = 48u,        // vec[dst 0..23] = vec[src] | vec[src2]: w=16, fm=0, imm=0; zero flags, lazy load/dirty
  WAFEX_CIR3_OP_VEC_FROM_GPR = 49u,  // vec[dst 0..23] = zext(slots[src]): w=4|8, fm=0, src2=0, imm=0; zero flags, lazy dirty
  WAFEX_CIR3_OP_VEC_TO_GPR = 50u,    // slots[dst] = zext(vec[src 0..23].lo): w=4|8, fm=0, src2=0, imm=0; zero flags, lazy load
  WAFEX_CIR3_OP_VEC_ZIP_LO = 51u,    // Interleave low 64b lanes of vec[src],vec[src2] by w=1|2|4|8B -> vec[dst 0..23]; zero flags
  WAFEX_CIR3_OP_VEC_ZIP_HI = 52u,    // Interleave high 64b lanes of vec[src],vec[src2] by w=1|2|4|8B -> vec[dst 0..23]; zero flags
  WAFEX_CIR3_OP_VEC_EXTRACT_ELEM = 53u, // slots[dst] = zext(vec[src 0..23][lane]): w=1|2|4|8, fm=0, src2=0, imm=lane (<16/w)
  WAFEX_CIR3_OP_VEC_INSERT_ELEM = 54u,  // vec[dst 0..23] = replace lane in vec[src 0..23] w/ slots[src2]: w=1|2|4|8, fm=0, imm=lane
  WAFEX_CIR3_OP_VEC_CMPEQ_B = 55u,      // Byte-wise pcmpeqb (0xff/0x00): w=16, fm=0, imm=0, dst,src,src2 in 0..23; zero flags
  WAFEX_CIR3_OP_VEC_PMOVMSKB = 56u,     // VSignBitMask r32/r64, vec[src 0..23]: w=4|8, fm=0..3 (lane=1<<fm B: pmovmskb/16/movmskps/movmskpd), zero flags
  WAFEX_CIR3_OP_VEC_ADD_I = 57u,        // Wrapping integer lane add (paddb/w/d/q): w=1|2|4|8, fm=0, imm=0, 0..23; zero flags
  WAFEX_CIR3_OP_VEC_SUB_I = 58u,        // Wrapping integer lane sub (psubb/w/d/q): w=1|2|4|8, fm=0, imm=0, 0..23; zero flags
  WAFEX_CIR3_OP_LOAD_SCALED = 59u,      // Scaled/dynamic load: w=1|2|4|8, dst=target, src=base, src2=idx, rsv=(w32<<2)|log2(scale), imm=disp
  WAFEX_CIR3_OP_STORE_SCALED = 60u,     // Scaled/dynamic store: w=1|2|4|8, dst=val, src=base, src2=idx, rsv=(w32<<2)|log2(scale), imm=disp
  WAFEX_CIR3_OP_LOAD_TLS = 61u,         // Read-only FS/GS TLS load: w=1|2|4|8, dst=target, src=src2=0, rsv=0(FS)|1(GS), imm=disp
  WAFEX_CIR3_OP_LOAD_PF = 62u,          // Load shadow pf_raw & 0xff into dst (w=1|4|8, fm=0, src=src2=imm=0)
  WAFEX_CIR3_OP_LOAD_AF = 63u,          // Load shadow af_raw & 0x10 into dst (w=1|4|8, fm=0, src=src2=imm=0)
  WAFEX_CIR3_OP_SHIFT_FLAGS = 64u,      // FEX OP_SHIFTFLAGS: w=1|2|4|8, dst=raw PF, src=orig src1, src2/imm=count, rsv=(res_slot<<8)|pf_slot, fm=(kind<<5)|INVERT_CF(0x02)|IMM(0x01)
  WAFEX_CIR3_OP_COND_SUB_NZCV = 65u,    // FEX OP_CONDSUBNZCV: w=1|2|4|8, dst=0, src=src1, src2/imm=src2, rsv=false_nzcv(0..15), fm=(cond<<4)|IMM(0x01)
  WAFEX_CIR3_OP_COND_ADD_NZCV = 66u,    // FEX OP_CONDADDNZCV: w=1|2|4|8, dst=0, src=src1, src2/imm=src2, rsv=false_nzcv(0..15), fm=(cond<<4)|IMM(0x01)
  WAFEX_CIR3_OP_ROTATE_FLAGS = 67u,     // FEX OP_ROTATEFLAGS: w=1|2|4|8, dst=0, src=result, src2/imm=count, fm=DIR_RIGHT(0x20)|IMM(0x01)
  WAFEX_CIR3_OP_ATOMIC_RMW = 68u,       // FEX OP_ATOMICSWAP/OP_ATOMICFETCH*: w=1|2|4|8, dst=old(zext), src=addr, src2/imm=val, fm=(kind<<4)|IMM(0x01), zero flags
  WAFEX_CIR3_OP_CAS = 69u,              // FEX OP_CAS: w=1|2|4|8, dst=old(zext), src=addr, src2/imm=desired, rsv=expected_slot(0..63), fm=IMM(0x01), zero flags
  WAFEX_CIR3_OP_VEC_ALU_EXT = 70u,      // fm: 0..91 prev, 92=PMULHRSW, 93=PHADDSW, 94=PHSUBSW (w=16); zero flags
  WAFEX_CIR3_OP_VEC_SHIFT_I = 71u,      // fm: 0..10 prev, 11=VAESKEYGENASSIST(w=16, src2=0, imm=RCON 0..255); zero flags
  WAFEX_CIR3_OP_VEC_EXTR = 72u,         // VExtr/PALIGNR: w=1|2|4|8, dst/src(upper)/src2(lower)<24, fm=0, imm=idx(<32 w=1, <16/w w>1); zero flags
  WAFEX_CIR3_OP_VEC_BSL = 73u,          // fm: 0=VBSL, 1..3=VSHA1C/P/M, 4..5=VSHA256H/H2, 6=WASMSHA256RNDS2, 7=VTBL2, 8=VTBX1, 9..10=VSDOT4/VUSDOT4; w=16, rsv=src3; zero flags
  WAFEX_CIR3_OP_VEC_ELEM = 74u,         // fm=0: VDUP_ELEM(src2=0,rsv=0,imm=src_idx); fm=1: VINS_ELEM(src=dst_vec,src2=src_vec,rsv=src_idx,imm=dst_idx); zero flags
  WAFEX_CIR3_OP_CRC32 = 75u,            // fm=0: CRC32C(w=1|2|4|8,dst,src,src2); fm=1: OP_RBIT(w=4|8,dst,src,src2=0); zero flags
  WAFEX_CIR3_OP_CAS_PAIR = 76u,         // FEX OP_CASPAIR: 2-rec protocol; fm=0 stage(dst=0,src=desLo,src2=desHi,rsv=0), fm=1 exec(dst=outLo,src=addr,src2=outHi,rsv=(expLo<<8)|expHi); zero flags
  WAFEX_CIR3_OP_CHECK_ALIGN = 77u,      // Read-only alignment check: w=4|8, fm=0, dst=src2=rsv=0, imm=align(pow2>=2); misaligned -> ERR_MEM_PROBE_FAULT
  WAFEX_CIR3_OP_SCALAR_FCMP = 78u,      // FEX OP_FCMP: w=4|8, dst=0, src=vec1(0..23), src2=vec2(0..23), fm=0, rsv=0, imm=0; writes NZCV only (N=lt,Z=eq,!C=!lt,V=unord)
  WAFEX_CIR3_OP_SCALAR_FALU_INSERT = 79u, // FEX OP_VF{ADD,SUB,MUL,DIV,MIN,MAX}SCALARINSERT: w=4|8, dst/src/src2=vec(0..23), fm=0(add)|1(sub)|2(mul)|3(div)|4(min)|5(max), rsv=0, imm=0; preserves upper XMM bytes
  WAFEX_CIR3_OP_AXFLAG = 80u,           // FEX OP_AXFLAG: w=4, dst=src=src2=fm=rsv=imm=0; converts FCMP NZCV (N'=0,Z'=Z|V,C'=C&~V,V'=0), PF/AF untouched
  WAFEX_CIR3_OP_SCALAR_FCONVERT_CMP = 81u, // fm=0: Float_ToGPR_ZS(dst=gpr,src=vec,rsv=srcW), fm=1: VFToF(dst/src/src2=vec,rsv=srcW), fm=2: VSToF(dst/src=vec,src2=gpr,rsv=srcW), fm=3: VFCMP(dst/src/src2=vec,rsv=pred 0..7), fm=4: VFSqrt(dst/src/src2=vec,rsv=0)
  WAFEX_CIR3_OP_PACKED_FALU_CMP = 82u,     // width=4|8 (4xf32|2xf64, rsv=1 -> 64b 2xf32|1xf64 w/ upper 64b=0), dst/src/src2=vec, imm=0; fm=0..3 ADD/SUB/MUL/DIV, 4..11 CMPEQ/NEQ/LT/LE/GT/ORD/UNO/GE, 12..13 MIN/MAX
};

enum WafexColdIR2BStatus {
  WAFEX_CIR3_OK = 0,
  WAFEX_CIR3_ERR_NULL_ARG = 1,
  WAFEX_CIR3_ERR_FRAME_TOO_SMALL = 2,
  WAFEX_CIR3_ERR_BAD_MAGIC = 3,
  WAFEX_CIR3_ERR_BAD_LENGTH = 4,
  WAFEX_CIR3_ERR_BAD_RIP = 5,
  WAFEX_CIR3_ERR_BAD_TERM = 6,
  WAFEX_CIR3_ERR_BAD_COND = 7,
  WAFEX_CIR3_ERR_BAD_GUEST_INSNS = 8,
  WAFEX_CIR3_ERR_INSUFFICIENT_BUDGET = 9,
  WAFEX_CIR3_ERR_BAD_REC_COUNT = 10,
  WAFEX_CIR3_ERR_ENTRY_RIP_MISMATCH = 11,
  WAFEX_CIR3_ERR_BAD_OP = 12,
  WAFEX_CIR3_ERR_BAD_WIDTH = 13,
  WAFEX_CIR3_ERR_BAD_SLOT = 14,
  WAFEX_CIR3_ERR_BAD_FLAGS_MODE = 15,
  WAFEX_CIR3_ERR_BAD_RESERVED = 16,
  WAFEX_CIR3_ERR_BAD_OPERAND = 17,
  WAFEX_CIR3_ERR_UNDEF_TEMP = 18,
  WAFEX_CIR3_ERR_MULTI_STORE = 19,
  WAFEX_CIR3_ERR_LOAD_AFTER_STORE = 20,
  WAFEX_CIR3_ERR_NO_MEM_OPS = 21,
  WAFEX_CIR3_ERR_BAD_EA = 22,
  WAFEX_CIR3_ERR_MEM_READ_FAULT = 23,
  WAFEX_CIR3_ERR_MEM_PROBE_FAULT = 24,
  WAFEX_CIR3_ERR_MEM_WRITE_FAULT = 25,
  WAFEX_CIR3_ERR_BAD_RET_RIP = 26,
  WAFEX_CIR3_ERR_MEM_ROLLBACK_FAILED = 27,
  WAFEX_CIR3_ERR_BAD_BLOCK_COUNT = 28,
  WAFEX_CIR3_ERR_STEP_LIMIT = 29,
  WAFEX_CIR3_ERR_DIV_FAULT = 30,
};

typedef struct WafexColdIRMemOps {
  void *ctx;
  int (*read)(void *ctx, uint64_t addr, uint8_t width, uint64_t *out_val);
  int (*probe_write)(void *ctx, uint64_t addr, uint8_t width);
  int (*write)(void *ctx, uint64_t addr, uint8_t width, uint64_t val);
} WafexColdIRMemOps;

typedef struct WafexColdIR2BResult {
  uint32_t status;          // WafexColdIR2BStatus (0 == WAFEX_CIR3_OK)
  uint32_t completed_insns; // 0 on error; guest_insns in 1..64 on success
  uint64_t next_rip;        // 0 on error; committed next_rip on success
  uint32_t taken;           // 1 if JMP / taken Jcc / CallRel / Ret, else 0
  uint32_t committed_store; // number of stores committed in Phase 3 (0..WAFEX_CIR3_MAX_STORES)
} WafexColdIR2BResult;

enum WafexColdIR2BMetaFlags {
  WAFEX_CIR3_META_VALIDATED = 0x01u,
  WAFEX_CIR3_META_NEEDS_READ = 0x02u,
  WAFEX_CIR3_META_NEEDS_WRITE = 0x04u,
  WAFEX_CIR3_META_MULTI_STORE = 0x08u,
  WAFEX_CIR3_META_IS_CIR4 = 0x10u,
  WAFEX_CIR3_META_NO_FLAGS = 0x20u,
  WAFEX_CIR3_META_NO_VEC = 0x40u,
  WAFEX_CIR3_META_NO_STORES = 0x80u,
};

/* Validates an untrusted CIR3/CIR4 blob statically (zero frame/mem_ops access).
 * Returns 1 on success and writes WAFEX_CIR3_META_* bits into *out_meta_flags;
 * returns 0 on failure and writes WafexColdIR2BStatus into *out_status. */
int WafexColdIR2BValidateBlob(const uint8_t *buf, size_t buf_len,
                              uint8_t *out_meta_flags, uint32_t *out_status);

/* Fast execution path for IMMUTABLE blobs already accepted by
 * WafexColdIR2BValidateBlob() (e.g. WafexCirSidecar's validated pool).
 * Untrusted callers MUST use WafexColdIR2BExecute(). Still enforces frame size,
 * VALIDATED flag, entry RIP match, budget, mem_ops contracts, max_steps,
 * canonical/same-page EA, probe_write, store cap, forwarding, and rollback. */
int WafexColdIR2BExecuteValidated(uint8_t *frame, size_t frame_size,
                                  const uint8_t *buf, size_t buf_len,
                                  uint8_t meta_flags, uint32_t budget,
                                  const WafexColdIRMemOps *mem_ops,
                                  WafexColdIR2BResult *out_result);

int WafexColdIR2BExecute(uint8_t *frame, size_t frame_size,
                         const uint8_t *buf, size_t buf_len,
                         uint32_t budget, const WafexColdIRMemOps *mem_ops,
                         WafexColdIR2BResult *out_result);

#ifdef __cplusplus
}
#endif
