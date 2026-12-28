// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace FEXCore::IR {
class IRListView;
} // namespace FEXCore::IR

namespace Wafex::ColdIR {

// Internal experimental CIR2b ("CIR3") wire constants (handoffs/cold-ir/CIR2B_CONTRACT.md).
// Not a public ABI; little-endian byte stream, never memcpy'd from C++ structs.
inline constexpr uint8_t kCir3Magic[4] = {'C', 'I', 'R', '3'};
inline constexpr size_t kCir3HeaderBytes = 40u;
inline constexpr size_t kCir3RecordBytes = 16u;
inline constexpr uint16_t kCir3MinGuestInsns = 1u;
inline constexpr uint16_t kCir3MaxGuestInsns = 64u;
inline constexpr uint32_t kCir3MaxRecords = 128u;
inline constexpr uint32_t kCir3MaxStores = 16u;
inline constexpr uint8_t kCir3TempSlotBase = 16u;
inline constexpr uint8_t kCir3MaxTempSlot = 63u;
inline constexpr uint8_t kCir3VecSlots = 24u; // 0..15 architectural XMM, 16..23 internal temp scratch

// Backward-compatible "CIR4" multi-block container (fits CIR3_STRIDE = 2088 B,
// reuses exact 16 B CIR3 records; matches C1 W177@35c618b8).
inline constexpr uint8_t kCir4Magic[4] = {'C', 'I', 'R', '4'};
inline constexpr size_t kCir4HeaderBytes = 24u;
inline constexpr size_t kCir4BlockBytes = 24u;
inline constexpr uint8_t kCir4MaxBlocks = 16u;
inline constexpr uint8_t kCir4MaxSteps = 32u;
inline constexpr size_t kCir4MaxBytes = 2088u;
inline constexpr uint8_t kCir4EdgeFtInternal = 0x01u;
inline constexpr uint8_t kCir4EdgeTkInternal = 0x02u;
inline constexpr uint8_t kCir4EdgeTempPred = 0x04u;
inline constexpr uint8_t kCir4HdrFlagSafePred = 0x01u;

enum class Cir3TermKind : uint8_t {
  StraightLine = 0u,
  DirectJmp = 1u,
  DirectJcc = 2u,
  CallRel = 3u,
  Ret = 4u,
  IndirectJmp = 5u,
};

enum class Cir3Op : uint8_t {
  Const = 1u,
  Copy = 2u,
  Add = 3u,
  Sub = 4u,
  And = 5u,
  Or = 6u,
  Xor = 7u,
  Shl = 8u,
  Shr = 9u,
  Sar = 10u,
  Not = 11u,
  Load = 12u,
  Store = 13u,
  Select = 14u,
  Ctz = 15u,
  Clz = 16u,
  Bfe = 17u,
  Bfi = 18u,
  LoadNzcv = 19u,
  StorePf = 20u,
  StoreNzcv = 21u,
  Mul = 22u,
  Ror = 23u,
  Rev = 24u,
  StoreAf = 25u,
  ShiftNzcv = 26u,
  SelectCc = 27u,
  AdcSbb = 28u,
  BitTest = 29u,
  Mulh = 30u,
  BitCount = 31u,
  LoadCtxField = 32u,
  DivRem = 33u,
  StoreDf = 34u,
  RotateNzcv = 35u,
  CarryInvert = 37u,
  RmifNzcv = 38u,
  Extr = 39u,
  Bswap = 40u,
  VecLoad = 43u,
  VecStore = 44u,
  VecMov = 45u,
  VecXor = 46u,
  VecAnd = 47u,
  VecOr = 48u,
  VecFromGpr = 49u,
  VecToGpr = 50u,
  VecZipLo = 51u,
  VecZipHi = 52u,
  VecExtractElem = 53u,
  VecInsertElem = 54u,
  VecCmpEqB = 55u,
  VecPmovmskb = 56u,
  VecAddI = 57u,
  VecSubI = 58u,
  LoadScaled = 59u,
  StoreScaled = 60u,
  LoadTls = 61u,
  LoadPf = 62u,
  LoadAf = 63u,
  ShiftFlags = 64u,
  CondSubNZCV = 65u,
  CondAddNZCV = 66u,
  RotateFlags = 67u,
  AtomicRmw = 68u,
  Cas = 69u,
  VecAluExt = 70u,
  VecShiftI = 71u,
  VecExtr = 72u,
  VecBsl = 73u,
  VecElem = 74u,
  Crc32 = 75u,
  CasPair = 76u,
  CheckAlign = 77u,
};

inline constexpr uint8_t kCir3FlagImmMode = 0x01u;
inline constexpr uint8_t kCir3FlagWriteNZCV = 0x02u;
inline constexpr uint8_t kCir3FlagWritePF = 0x04u;
inline constexpr uint8_t kCir3FlagWriteAF = 0x08u;
inline constexpr uint8_t kCir3FlagDiscardDst = 0x10u;
inline constexpr uint8_t kCir3FlagSignExtend = 0x20u;

struct Cir3Record {
  uint8_t Op = 0;
  uint8_t Width = 0;     // 4|8 for ALU; 1|2|4|8 for LOAD/STORE
  uint8_t Dst = 0;       // 0 for STORE/DISCARD_DST
  uint8_t Src = 0;       // base for LOAD/STORE; 0 for Const
  uint8_t Src2 = 0;      // value reg for STORE; src2 for reg-reg ALU
  uint8_t FlagsMode = 0; // kCir3Flag* bitmask
  uint16_t Reserved = 0;
  uint64_t Imm = 0;
};

struct ColdIR2BExportInput {
  uint64_t EntryRIP = 0;
  uint32_t GuestCodeBytes = 0;
  uint32_t ExpectedGuestInsns = 0;
  bool CodePageWritable = false;
  bool HasTrapFlag = false;
  // Opt-in (H1 W341): reject cyclic CIR4 regions before emitting so loop-heavy
  // blocks go straight to JIT without paying duplicate Decode+IR+RA cost.
  bool SkipCyclic = false;
  // Optional exact per-block (EntryPC, NumInstructions) from FrontendDecoder::GetDecodedBlockInfo().
  // Used by CIR4 only when matched uniquely by EntryRIP + CodeBlock::GuestEntryOffset.
  std::vector<std::pair<uint64_t, uint32_t>> BlockGuestInsns {};
  // Optional CpuStateFrame::Pointers.NamedVectorConstants table for inline OP_LOADNAMEDVECTORCONSTANT.
  const void* NamedVectorConstants = nullptr;
  // Opt-in for callers whose external guest mapping is read-only. Any CIR
  // block that writes guest data memory is rejected before serialization.
  bool ReadOnlyMemory = false;
  // Caller must independently establish an x86-64 guest (not compat mode).
  // Disabled by default: IRListView does not encode the guest architecture.
  bool EnableX86_64RelocationProof = false;
};

struct ColdIR2BExportResult {
  bool Success = false;
  bool IsCyclic = false;
  uint64_t EntryRIP = 0;
  uint64_t FallthroughRIP = 0;
  uint64_t TakenRIP = 0;
  uint8_t TermKind = 0;
  uint8_t CondKind = 0;
  uint16_t GuestInsns = 0;
  uint32_t RecordCount = 0;
  // CIR3 only. Zero means unproven. Bits 0/1/2 authorize changing the
  // entry/fallthrough/taken header words at +8/+16/+24 respectively. A zero
  // word is never relocated. All other bits are reserved and must be zero.
  uint32_t RelocationMask {0};
  std::vector<uint8_t> Cir3Bytes;
  std::string RejectReason;
  std::string RejectOpName;
};

// Export a single-page, read-only CIR2b ("CIR3") region extending CIR2a with
// ExternalMM GPR LOAD/STORE (1/2/4/8 B, zero/sign-extended) + PUSH/POP/CALL_REL/RET.
// Strictly enforces <= kCir3MaxStores (16) total guest stores per block (incl.
// CALL_REL push); exact (ea, width) shadow store-to-load forwarding with
// fail-closed partial-overlap reject guarantees zero partial side effects on fallback.
[[nodiscard]] ColdIR2BExportResult ExportPostRAToCIR2B(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input);

} // namespace Wafex::ColdIR
