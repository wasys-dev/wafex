// SPDX-License-Identifier: MIT
#if defined(WAFEX_ENABLE_COLD_IR3) && WAFEX_ENABLE_COLD_IR3
#include <FEXCore/Core/CoreState.h>
#include <cstddef>
#include "ColdIR2BExport.h"

#include "Interface/Core/CPUBackend.h"
#include "Interface/IR/IR.h"
#include "Interface/IR/IntrusiveIRList.h"
#include "Interface/IR/RegisterAllocationData.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Wafex::ColdIR {
namespace {

constexpr uint32_t kGuestGPRCount = 16u;
constexpr uint32_t kGuestFixedGPRCount = 18u; // 0..15 GPRs, 16=PF temp, 17=AF temp
constexpr uint32_t kGuestRspSlot = 4u;
constexpr uint32_t kMaxAllocatedGPRCount = 31u;
constexpr uint8_t kCir3ScratchSlotA = 62u; // strictly above GPRFixed (0..17) & GPR (18..48)
constexpr uint8_t kCir3ScratchSlotB = 63u;
constexpr uint64_t kCarryInvertMask = 0x2000'0000ULL;

void AppendU8(std::vector<uint8_t>& Out, uint8_t V) { Out.push_back(V); }
void AppendU16LE(std::vector<uint8_t>& Out, uint16_t V) {
  Out.push_back(static_cast<uint8_t>(V & 0xffu));
  Out.push_back(static_cast<uint8_t>((V >> 8) & 0xffu));
}
void AppendU32LE(std::vector<uint8_t>& Out, uint32_t V) {
  for (int i = 0; i < 4; ++i) Out.push_back(static_cast<uint8_t>((V >> (i * 8)) & 0xffu));
}
void AppendU64LE(std::vector<uint8_t>& Out, uint64_t V) {
  for (int i = 0; i < 8; ++i) Out.push_back(static_cast<uint8_t>((V >> (i * 8)) & 0xffu));
}

[[nodiscard]] uint64_t WidthMask(uint8_t Width) noexcept {
  switch (Width) {
  case 1u: return 0xffULL;
  case 2u: return 0xffffULL;
  case 4u: return 0xffff'ffffULL;
  case 8u: return 0xffff'ffff'ffff'ffffULL;
  default: return 0ULL;
  }
}

[[nodiscard]] std::optional<uint8_t> AluSizeToWidth(FEXCore::IR::OpSize Size) noexcept {
  switch (Size) {
  case FEXCore::IR::OpSize::i32Bit: return uint8_t{4u};
  case FEXCore::IR::OpSize::i64Bit: return uint8_t{8u};
  default: return std::nullopt;
  }
}

[[nodiscard]] std::optional<uint8_t> MemSizeToWidth(FEXCore::IR::OpSize Size) noexcept {
  switch (Size) {
  case FEXCore::IR::OpSize::i8Bit:  return uint8_t{1u};
  case FEXCore::IR::OpSize::i16Bit: return uint8_t{2u};
  case FEXCore::IR::OpSize::i32Bit: return uint8_t{4u};
  case FEXCore::IR::OpSize::i64Bit: return uint8_t{8u};
  default: return std::nullopt;
  }
}

[[nodiscard]] std::optional<uint8_t> SlotForPhysReg(FEXCore::IR::PhysicalRegister PR) noexcept {
  const auto Cls = PR.AsRegClass();
  if (Cls == FEXCore::IR::RegClass::GPRFixed) {
    return (PR.Reg < kGuestFixedGPRCount) ? std::optional<uint8_t>(static_cast<uint8_t>(PR.Reg)) : std::nullopt;
  }
  if (Cls == FEXCore::IR::RegClass::GPR && PR.Reg < kMaxAllocatedGPRCount) {
    const uint32_t Slot = kCir3TempSlotBase + 2u + static_cast<uint32_t>(PR.Reg);
    if (Slot <= kCir3MaxTempSlot) return static_cast<uint8_t>(Slot);
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<uint8_t> FprSlotForPhysReg(FEXCore::IR::PhysicalRegister PR) noexcept {
  // C3 W240 / C1 W255@b77aabb: 0..15 = architectural FPRFixed (SnapshotXmm),
  // 16..23 = internal temp scratch vector slots (RegClass::FPR r=0..7, never committed to SnapshotXmm).
  if (PR.AsRegClass() == FEXCore::IR::RegClass::FPRFixed && PR.Reg < 16u) {
    return static_cast<uint8_t>(PR.Reg);
  }
  if (PR.AsRegClass() == FEXCore::IR::RegClass::FPR && PR.Reg < (kCir3VecSlots - 16u)) {
    return static_cast<uint8_t>(16u + PR.Reg);
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<uint8_t> FprSlotForReg(
    const FEXCore::IR::IRListView& IR,
    FEXCore::IR::OrderedNodeWrapper Value) noexcept {
  if (Value.IsInvalid()) return std::nullopt;
  const FEXCore::IR::PhysicalRegister PR =
      Value.IsImmediate() ? FEXCore::IR::PhysicalRegister(Value)
                          : FEXCore::IR::PhysicalRegister(IR.GetNode(Value));
  return FprSlotForPhysReg(PR);
}

[[nodiscard]] bool IsTempSlot(uint8_t Slot) noexcept {
  return Slot >= kCir3TempSlotBase && Slot <= kCir3MaxTempSlot;
}
[[nodiscard]] uint64_t TempBit(uint8_t Slot) noexcept {
  return 1ULL << (Slot - kCir3TempSlotBase);
}
[[nodiscard]] bool IsCanonicalRIP(uint64_t RIP) noexcept { return RIP < (1ULL << 47); }

ColdIR2BExportResult Reject(uint64_t EntryRIP, std::string Reason, std::string OpName = {}) {
  ColdIR2BExportResult R;
  R.Success = false;
  R.EntryRIP = EntryRIP;
  R.RejectReason = std::move(Reason);
  R.RejectOpName = std::move(OpName);
  return R;
}

[[nodiscard]] std::optional<uint8_t> MapCondClassToX86Jcc(FEXCore::IR::CondClass Cond) noexcept {
  switch (Cond) {
  case FEXCore::IR::CondClass::VS:  return uint8_t{0u};
  case FEXCore::IR::CondClass::VC:  return uint8_t{1u};
  case FEXCore::IR::CondClass::ULT: return uint8_t{2u};
  case FEXCore::IR::CondClass::UGE: return uint8_t{3u};
  case FEXCore::IR::CondClass::EQ:  return uint8_t{4u};
  case FEXCore::IR::CondClass::NEQ: return uint8_t{5u};
  case FEXCore::IR::CondClass::ULE: return uint8_t{6u};
  case FEXCore::IR::CondClass::UGT: return uint8_t{7u};
  case FEXCore::IR::CondClass::MI:  return uint8_t{8u};
  case FEXCore::IR::CondClass::PL:  return uint8_t{9u};
  case FEXCore::IR::CondClass::SLT: return uint8_t{12u};
  case FEXCore::IR::CondClass::SGE: return uint8_t{13u};
  case FEXCore::IR::CondClass::SLE: return uint8_t{14u};
  case FEXCore::IR::CondClass::SGT: return uint8_t{15u};
  // H1 W389: FEX Arm64 backend (JITClass.h:300) maps float conds onto plain NZCV conditions
  // FU->VS, FNU->VC, FLU->LT, FGE->GE, FLEU->LE, FGT->GT; C1 evaluates NZCV exactly.
  case FEXCore::IR::CondClass::FU:   return uint8_t{0u};
  case FEXCore::IR::CondClass::FNU:  return uint8_t{1u};
  case FEXCore::IR::CondClass::FLU:  return uint8_t{12u};
  case FEXCore::IR::CondClass::FGE:  return uint8_t{13u};
  case FEXCore::IR::CondClass::FLEU: return uint8_t{14u};
  case FEXCore::IR::CondClass::FGT:  return uint8_t{15u};
  default: return std::nullopt;
  }
}

[[nodiscard]] std::optional<uint64_t> TryResolveInlineConst(
    const FEXCore::IR::IRListView& IR,
    FEXCore::IR::OrderedNodeWrapper Value,
    uint64_t EntryRIP) noexcept {
  if (Value.IsInvalid() || Value.IsImmediate()) return std::nullopt;
  const auto* H = IR.GetOp<FEXCore::IR::IROp_Header>(Value);
  if (!H) return std::nullopt;
  const auto W = AluSizeToWidth(H->Size);
  const uint64_t Mask = W ? WidthMask(*W) : UINT64_MAX;
  if (H->Op == FEXCore::IR::IROps::OP_INLINECONSTANT) {
    return static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_InlineConstant>(Value)->Constant) & Mask;
  }
  if (H->Op == FEXCore::IR::IROps::OP_CONSTANT) {
    return static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_Constant>(Value)->Constant) & Mask;
  }
  if (H->Op == FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
    return (EntryRIP + static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_InlineEntrypointOffset>(Value)->Offset)) & Mask;
  }
  if (H->Op == FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET) {
    return (EntryRIP + static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_EntrypointOffset>(Value)->Offset)) & Mask;
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<uint8_t> TryResolveRegSlot(
    const FEXCore::IR::IRListView& IR,
    FEXCore::IR::OrderedNodeWrapper Value) noexcept {
  if (Value.IsInvalid()) return std::nullopt;
  if (!Value.IsImmediate()) {
    const auto* H = IR.GetOp<FEXCore::IR::IROp_Header>(Value);
    if (!H) return std::nullopt;
    if (H->Op == FEXCore::IR::IROps::OP_INLINECONSTANT ||
        H->Op == FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET ||
        H->Op == FEXCore::IR::IROps::OP_CONSTANT ||
        H->Op == FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET) {
      return std::nullopt;
    }
  }
  const FEXCore::IR::PhysicalRegister PR =
      Value.IsImmediate() ? FEXCore::IR::PhysicalRegister(Value)
                          : FEXCore::IR::PhysicalRegister(IR.GetNode(Value));
  return SlotForPhysReg(PR);
}

[[nodiscard]] std::optional<uint64_t> TryParseExitStubBlock(
    const FEXCore::IR::IRListView& IR,
    FEXCore::IR::Ref BlockNode,
    uint64_t EntryRIP,
    uint32_t& OutGuestOpcodes) noexcept {
  std::optional<uint64_t> ExitRIP;
  for (auto [CodeNode, IROp] : IR.GetCode(BlockNode)) {
    if (!IROp) return std::nullopt;
    if (IROp->Op == FEXCore::IR::IROps::OP_DUMMY ||
        IROp->Op == FEXCore::IR::IROps::OP_BEGINBLOCK ||
        IROp->Op == FEXCore::IR::IROps::OP_ENDBLOCK ||
        IROp->Op == FEXCore::IR::IROps::OP_CODEBLOCK ||
        IROp->Op == FEXCore::IR::IROps::OP_INLINECONSTANT ||
        IROp->Op == FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET) continue;
    if (IROp->Op == FEXCore::IR::IROps::OP_GUESTOPCODE) { ++OutGuestOpcodes; continue; }
    if (IROp->Op == FEXCore::IR::IROps::OP_EXITFUNCTION && !ExitRIP.has_value()) {
      const auto* E = IR.GetOp<FEXCore::IR::IROp_ExitFunction>(CodeNode);
      if (E->PatchSiteAddress != 0 || E->PatchSiteSize != 0 ||
          !E->CallReturnAddress.IsInvalid() || !E->CallReturnBlock.IsInvalid() ||
          E->Hint == FEXCore::IR::BranchHint::Return ||
          E->Hint == FEXCore::IR::BranchHint::Call) return std::nullopt;
      const auto T = TryResolveInlineConst(IR, E->NewRIP, EntryRIP);
      if (!T || !IsCanonicalRIP(*T)) return std::nullopt;
      ExitRIP = *T;
      continue;
    }
    return std::nullopt;
  }
  return ExitRIP;
}

struct AfHelperInfo { bool IsNot = false; uint8_t Slot = 0; uint8_t Src1 = 0; uint8_t Src2 = 0; };
struct BlockEntry { FEXCore::IR::Ref Node; uint32_t ID; uint32_t GuestEntryOffset; bool GuestBlockBoundary; };
struct PendingPushInfo { uint8_t ValSlot = 0; bool IsCallRetAddr = false; uint64_t RetAddr = 0; size_t RecIdx = 0; size_t SubRecIdx = 0; };
struct PendingPopInfo { uint8_t OutSlot = 0; size_t LoadRecIdx = 0; size_t AddRecIdx = 0; bool IsPopTwo = false; uint8_t PopTwoOut1 = 0; };

struct LoweredBlock {
  std::vector<Cir3Record> Records;
  uint8_t TermKind = 0u;
  uint8_t CondKind = 0u;
  uint8_t EdgeFlags = 0u;
  uint64_t FtTarget = 0u;
  uint64_t TkTarget = 0u;
  uint32_t GuestInsns = 0u;
  uint64_t LocalDefMask = 0u;
  uint64_t UpwardUseMask = 0u;
  uint32_t StoreCount = 0u;
  bool SawStore = false;
  bool HasLoadOrRet = false;
  bool HasCallStore = false;
  bool SawTerm = false;
};

} // namespace

ColdIR2BExportResult ExportPostRAToCIR2B(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input) {
  if (Input.CodePageWritable) return Reject(Input.EntryRIP, "writable_code_page");
  if (Input.HasTrapFlag) return Reject(Input.EntryRIP, "trap_flag_active");
  if (!IsCanonicalRIP(Input.EntryRIP)) return Reject(Input.EntryRIP, "non_canonical_entry_rip");
  if (Input.GuestCodeBytes > 0u) {
    if (Input.GuestCodeBytes > 4096u || Input.EntryRIP > UINT64_MAX - (Input.GuestCodeBytes - 1u)) {
      return Reject(Input.EntryRIP, "code_size_out_of_range");
    }
    if ((Input.EntryRIP & ~4095ULL) != ((Input.EntryRIP + Input.GuestCodeBytes - 1u) & ~4095ULL)) {
      return Reject(Input.EntryRIP, "cross_page_region");
    }
  }
  if (!IR.PostRA()) return Reject(Input.EntryRIP, "ir_not_post_ra");

  std::vector<BlockEntry> Blocks;
  for (auto [BN, BH] : IR.GetBlocks()) {
    const auto* CB = IR.GetOp<FEXCore::IR::IROp_CodeBlock>(BN);
    (void)BH;
    Blocks.push_back({BN, IR.GetID(BN).Value, CB ? CB->GuestEntryOffset : 0u, CB ? CB->GuestBlockBoundary : false});
  }
  if (Blocks.empty() || Blocks.size() > kCir4MaxBlocks) {
    return Reject(Input.EntryRIP, "unsupported_block_count");
  }
  auto FindBlock = [&](uint32_t ID) -> std::optional<FEXCore::IR::Ref> {
    for (const auto& B : Blocks) if (B.ID == ID) return B.Node;
    return std::nullopt;
  };
  auto FindBlockIdx = [&](uint32_t ID) -> std::optional<uint32_t> {
    for (size_t i = 0; i < Blocks.size(); ++i) if (Blocks[i].ID == ID) return static_cast<uint32_t>(i);
    return std::nullopt;
  };

  auto LowerBlock = [&](size_t BlockIdx, bool AllowMultiBlock, LoweredBlock& B) -> std::optional<ColdIR2BExportResult> {
  uint32_t& GuestInsns = B.GuestInsns;
  uint32_t& TotalStores = B.StoreCount;
  bool& SawStore = B.SawStore;
  uint64_t& DefinedTempMask = B.LocalDefMask;
  uint64_t& UpwardUseMask = B.UpwardUseMask;
  std::vector<Cir3Record>& Records = B.Records;
  Records.reserve(16u);
  auto UseTemp = [&](uint8_t Slot) -> bool {
    if (!IsTempSlot(Slot)) return true;
    if ((DefinedTempMask & TempBit(Slot)) != 0u) return true;
    if (AllowMultiBlock) { UpwardUseMask |= TempBit(Slot); return true; }
    return false;
  };
  uint8_t DefinedVecTempMask = 0u;
  auto UseVecTemp = [&](uint8_t Slot) -> bool {
    if (Slot < 16u) return true;
    if (Slot >= kCir3VecSlots) return false;
    return (DefinedVecTempMask & static_cast<uint8_t>(1u << (Slot - 16u))) != 0u;
  };
  auto DefVecTemp = [&](uint8_t Slot) noexcept {
    if (Slot >= 16u && Slot < kCir3VecSlots) {
      DefinedVecTempMask |= static_cast<uint8_t>(1u << (Slot - 16u));
    }
  };

  std::optional<size_t> LastFlagRecIdx;
  bool LastFlagWasAddOrAnd = false;
  bool LastFlagWasNarrowSubNZCV = false;
  bool LastFlagWasNarrowTestNZ = false;
  std::optional<size_t> LastPlainSubRecIdx;
  std::optional<uint8_t> LastPlainSubDstSlot;
  std::optional<uint8_t> LastFlagDstSlot;
  std::optional<AfHelperInfo> PendingAfHelper;
  std::optional<uint8_t> CarryInvertReg;
  std::optional<uint8_t> CarryInvertSlot;
  std::optional<uint8_t> CarryInvertXorSlot;
  bool CarryInvertFlipped = false;
  // H1 W372: FEX brackets OP_ADCWITHFLAGS with CarryInvert triplets
  // [LoadNzcv, Xor(0x20000000), StoreNzcv] (before: CFInverted -> false,
  // after: false -> CFInverted), whereas Cir3Op::AdcSbb=28u operates directly
  // on architectural x86 CF. Track pending exit invert so both are elided cleanly.
  bool PendingAdcExitCarryInvert = false;
  // H1 W379: OP_STORECONTEXT(State.rip, off=24, i64Bit) may only be elided when it
  // directly precedes a matching OP_EXITFUNCTION (where C1 TermKind commits State.rip).
  // Traps/syscalls/CPUID/unimpl OP_BREAK (OpcodeDispatcher.cpp:49,103,1596,5345-5618)
  // fail-closed reject with exact next-op attribution instead of dropping State.rip.
  struct PendingStoreRipInfo {
    std::optional<uint64_t> ConstRip;
    std::optional<uint8_t> RegSlot;
  };
  std::optional<PendingStoreRipInfo> PendingStoreRip;
  bool InShiftFlagPack = false;
  std::optional<uint8_t> ShiftDstSlot;
  uint8_t ShiftWidth = 0;
  std::array<bool, 64> SlotIsZero{};
  // Maps dst slot -> (src slot, width_bytes) when dst == Ashr(src, wbits-1) (cdq/cqo).
  std::array<std::pair<uint8_t, uint8_t>, 64> SlotSignExtSrc{};
  std::array<bool, 64> SlotHasSignExt{};
  // Tracks low sign-extend width (OP_SBFE lsb=0, Width=8 or 16) for x86 IDIV r/m8 detection.
  std::array<uint8_t, 64> SlotSbfeLowWidth{};

  // Track recent EntrypointOffset constant def so CALL rel32 folds cleanly.
  std::optional<std::pair<uint8_t, uint64_t>> LastEpOffsetDef;
  std::optional<PendingPushInfo> LastPush;
  std::optional<PendingPopInfo> LastPop;
  std::optional<size_t> LastLoadRecIdx;
  std::optional<uint8_t> LastLoadDstSlot;

  auto InvalidateWrittenSlot = [&](uint8_t WrittenDst) noexcept {
    if (WrittenDst < 64u) {
      SlotIsZero[WrittenDst] = false;
      SlotHasSignExt[WrittenDst] = false;
      SlotSbfeLowWidth[WrittenDst] = 0u;
      // Invalidate any derived sign-extension (e.g. cqo; mov rax, rbx; idiv rcx)
      // whose source slot was just overwritten.
      for (size_t s = 0; s < 64u; ++s) {
        if (SlotHasSignExt[s] && SlotSignExtSrc[s].first == WrittenDst) {
          SlotHasSignExt[s] = false;
        }
      }
    }
    if (LastEpOffsetDef && LastEpOffsetDef->first == WrittenDst) {
      LastEpOffsetDef.reset();
    }
    if (LastFlagDstSlot && *LastFlagDstSlot == WrittenDst) {
      LastFlagDstSlot.reset();
    }
    if (LastPlainSubDstSlot && *LastPlainSubDstSlot == WrittenDst) {
      LastPlainSubDstSlot.reset();
    }
    if (ShiftDstSlot && *ShiftDstSlot == WrittenDst) {
      ShiftDstSlot.reset();
      ShiftWidth = 0u;
    }
  };

  auto Emit = [&](Cir3Op Op, uint8_t Width, uint8_t Dst, uint8_t Src, uint8_t Src2,
                  uint8_t FlagsMode, uint64_t Imm, uint16_t Reserved = 0u) -> std::string {
    if (Op == Cir3Op::Load || Op == Cir3Op::Store || Op == Cir3Op::Ctz ||
        Op == Cir3Op::Clz || Op == Cir3Op::Bfe || Op == Cir3Op::Bfi ||
        Op == Cir3Op::Add || Op == Cir3Op::Sub ||
        Op == Cir3Op::And || Op == Cir3Op::Or || Op == Cir3Op::Xor ||
        Op == Cir3Op::ShiftNzcv || Op == Cir3Op::RotateNzcv || Op == Cir3Op::ShiftFlags || Op == Cir3Op::RotateFlags || Op == Cir3Op::SelectCc ||
        Op == Cir3Op::AdcSbb) {
      if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_mem_width";
    } else if (Op == Cir3Op::LoadNzcv || Op == Cir3Op::StoreNzcv || Op == Cir3Op::CarryInvert) {
      if (Width != 4u) return "invalid_nzcv_width";
    } else if (Op == Cir3Op::StorePf || Op == Cir3Op::StoreAf || Op == Cir3Op::LoadPf || Op == Cir3Op::LoadAf) {
      if (Width != 1u && Width != 4u && Width != 8u) return "invalid_store_pf_af_width";
    } else if (Op == Cir3Op::Rev || Op == Cir3Op::Bswap || Op == Cir3Op::BitTest || Op == Cir3Op::BitCount) {
      if (Width != 2u && Width != 4u && Width != 8u) return "invalid_rev_bt_bc_width";
    } else if (Op == Cir3Op::Extr) {
      if (Width != 4u && Width != 8u) return "invalid_extr_width";
    } else if (Op == Cir3Op::VecLoad || Op == Cir3Op::VecStore) {
      if (Width != 1u && Width != 2u && Width != 4u && Width != 8u && Width != 16u) return "invalid_vec_width";
    } else if (Op == Cir3Op::VecMov || Op == Cir3Op::VecXor ||
               Op == Cir3Op::VecAnd || Op == Cir3Op::VecOr) {
      if (Width != 16u) return "invalid_vec_width";
    } else if (Op == Cir3Op::VecFromGpr || Op == Cir3Op::VecToGpr) {
      if (Width != 4u && Width != 8u) return "invalid_vec_gpr_width";
    } else if (Op == Cir3Op::VecZipLo || Op == Cir3Op::VecZipHi) {
      if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_vec_zip_width";
    } else if (Op == Cir3Op::VecExtractElem || Op == Cir3Op::VecInsertElem) {
      if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_vec_elem_width";
    } else if (Op == Cir3Op::VecCmpEqB) {
      if (Width != 16u) return "invalid_vec_width";
    } else if (Op == Cir3Op::VecPmovmskb) {
      if (Width != 4u && Width != 8u) return "invalid_vec_pmovmskb_width";
    } else if (Op == Cir3Op::VecAddI || Op == Cir3Op::VecSubI || Op == Cir3Op::VecExtr || Op == Cir3Op::VecElem || Op == Cir3Op::Crc32) {
      if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_vec_arith_width";
    } else if (Op == Cir3Op::VecShiftI) {
      if (FlagsMode == 11u) {
        if (Width != 16u) return "invalid_vec_width";
      } else if (FlagsMode <= 2u || FlagsMode == 7u || FlagsMode == 8u) {
        if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_vec_arith_width";
      } else if (FlagsMode >= 3u && FlagsMode <= 6u) {
        if (Width != 1u && Width != 2u && Width != 4u) return "invalid_vec_arith_width";
      } else if (FlagsMode == 9u || FlagsMode == 10u) {
        if (Width != 2u && Width != 4u && Width != 8u) return "invalid_vec_arith_width";
      } else {
        return "invalid_vec_shift_i";
      }
    } else if (Op == Cir3Op::VecBsl) {
      if (Width != 16u) return "invalid_vec_width";
    } else if (Op == Cir3Op::VecAluExt) {
      if (FlagsMode == 90u || FlagsMode == 91u) {
        if (Width != 8u) return "invalid_vec_arith_width";
      } else if (FlagsMode == 0u || FlagsMode == 11u || FlagsMode == 12u || FlagsMode == 27u || FlagsMode == 28u || (FlagsMode >= 60u && FlagsMode <= 69u) || (FlagsMode >= 87u && FlagsMode <= 89u) || (FlagsMode >= 92u && FlagsMode <= 94u)) {
        if (Width != 16u) return "invalid_vec_width";
      } else if (FlagsMode == 86u) {
        if (Width != 4u) return "invalid_vec_arith_width";
      } else if (FlagsMode >= 70u && FlagsMode <= 85u) {
        if (Width != 4u && Width != 8u && Width != 16u) return "invalid_vec_width";
      } else if (FlagsMode >= 32u && FlagsMode <= 36u) {
        if (Width != 1u && Width != 2u && Width != 4u) return "invalid_vec_arith_width";
      } else if (FlagsMode == 37u || FlagsMode == 38u || FlagsMode == 59u) {
        if (Width != 1u && Width != 2u) return "invalid_vec_arith_width";
      } else if (FlagsMode == 39u) {
        if (Width != 1u && Width != 2u && Width != 4u) return "invalid_vec_arith_width";
      } else if (FlagsMode >= 40u && FlagsMode <= 51u) {
        if (Width != 2u && Width != 4u && Width != 8u) return "invalid_vec_arith_width";
      } else if (FlagsMode == 52u) {
        if (Width != 8u) return "invalid_vec_arith_width";
      } else if (FlagsMode == 57u) {
        if (Width != 1u) return "invalid_vec_arith_width";
      } else if (FlagsMode <= 58u) {
        if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_vec_arith_width";
      } else {
        return "invalid_vec_alu_ext";
      }
    } else if (Op == Cir3Op::LoadTls) {
      if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_load_tls_width";
    } else if (Op == Cir3Op::LoadCtxField) {
      if (Width != 2u && Width != 4u && Width != 8u) return "invalid_load_ctx_field_width";
    } else if (Op == Cir3Op::RmifNzcv) {
      if (Width != 8u) return "invalid_rmif_width";
    } else if (Op == Cir3Op::StoreDf) {
      if (Width != 1u) return "invalid_store_df_width";
    } else if (Op == Cir3Op::DivRem) {
      if ((FlagsMode & 0x80u) != 0u) {
        if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_div_rem_width";
      } else if (Width != 4u && Width != 8u) {
        return "invalid_width";
      }
    } else if (Width != 4u && Width != 8u) {
      return "invalid_width";
    }
    if (Dst > kCir3MaxTempSlot || Src > kCir3MaxTempSlot || Src2 > kCir3MaxTempSlot) return "slot_oob";
    // Any emitted record breaks load-to-SBFE adjacency so a later OP_SBFE cannot
    // retroactively fold onto an earlier Load across intervening instructions.
    LastLoadRecIdx.reset();
    LastLoadDstSlot.reset();
    if (Op == Cir3Op::Load) {
      // C1 W180 enables safe Phase 2 shadow store-to-load forwarding (exact (ea, width)
      // forwards pending store value; partial overlap rejects fail-closed at runtime).
      if (AllowMultiBlock) B.HasLoadOrRet = true;
      if (Src2 != 0u || (FlagsMode & ~static_cast<uint8_t>(kCir3FlagImmMode | kCir3FlagSignExtend)) != 0u) return "invalid_load";
      if (Width == 8u && (FlagsMode & kCir3FlagSignExtend) != 0u) return "sext_on_64b_load";
      if (!UseTemp(Src)) return "undef_temp_base";
      if ((FlagsMode & kCir3FlagImmMode) == 0u && Imm != 0u) return "load_reg_nonzero_imm";
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::Ctz) {
      if (Src2 != 0u || FlagsMode != 0u || Imm != 0u) return "invalid_ctz";
      if (!UseTemp(Src)) return "undef_temp_src";
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::Clz) {
      // Exact C1 W188 spec: fm=0x00 (CountLeadingZeroes, width*8 on 0) | 0x02 (FindMSB, 0 on 0).
      if (Src2 != 0u || (FlagsMode != 0u && FlagsMode != 0x02u) || Imm != 0u) return "invalid_clz";
      if (!UseTemp(Src)) return "undef_temp_src";
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::Bfe) {
      // Exact C1 W188 spec: fm=0x01 (unsigned BFE) | 0x21 (signed SBFE), imm=bf_width|(lsb<<8).
      if (Src2 != 0u ||
          (FlagsMode != kCir3FlagImmMode &&
           FlagsMode != static_cast<uint8_t>(kCir3FlagImmMode | kCir3FlagSignExtend))) {
        return "invalid_bfe";
      }
      if ((Imm >> 16) != 0u) return "invalid_bfe_imm";
      const uint32_t BfWidth = static_cast<uint32_t>(Imm & 0xffu);
      const uint32_t Lsb = static_cast<uint32_t>((Imm >> 8) & 0xffu);
      if (BfWidth + Lsb > static_cast<uint32_t>(Width) * 8u) return "invalid_bfe_range";
      if (!UseTemp(Src)) return "undef_temp_src";
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::Bfi) {
      // Exact C1 W189 spec: fm=0x01, src=dest_base, src2=insert, imm=bf_width|(lsb<<8).
      if (FlagsMode != kCir3FlagImmMode) return "invalid_bfi";
      if ((Imm >> 16) != 0u) return "invalid_bfi_imm";
      const uint32_t BfWidth = static_cast<uint32_t>(Imm & 0xffu);
      const uint32_t Lsb = static_cast<uint32_t>((Imm >> 8) & 0xffu);
      if (BfWidth + Lsb > static_cast<uint32_t>(Width) * 8u) return "invalid_bfi_range";
      if (!UseTemp(Src)) return "undef_temp_src";
      if (!UseTemp(Src2)) return "undef_temp_src2";
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::DivRem) {
      // C1 W217 / H3 W427 / H3 W428 spec: width=4|8 (or 1|2|4|8 w/ HAS_UPPER=0x80),
      // fm=HAS_UPPER(0x80)|REM(0x40)|SIGNED(0x20)|IMM(0x01), rsv=upper_slot (0..63) iff HAS_UPPER.
      const bool HasUpper = (FlagsMode & 0x80u) != 0u;
      if ((FlagsMode & 0x1eu) != 0u) return "invalid_div_rem";
      if (HasUpper) {
        if (Reserved > kCir3MaxTempSlot) return "invalid_div_rem_upper_slot";
        if (!UseTemp(static_cast<uint8_t>(Reserved))) return "undef_temp_upper";
      } else if (Reserved != 0u) {
        return "invalid_div_rem_reserved";
      }
      const bool ImmMode = (FlagsMode & kCir3FlagImmMode) != 0u;
      if (ImmMode && Src2 != 0u) return "invalid_div_rem_imm";
      if (!UseTemp(Src)) return "undef_temp_src";
      if (!ImmMode && !UseTemp(Src2)) return "undef_temp_src2";
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::CheckAlign) {
      // H3 W427 spec: width=4|8, fm=0, dst=src2=rsv=0, imm=align (power-of-two >= 2).
      if (FlagsMode != 0u || Dst != 0u || Src2 != 0u || Reserved != 0u ||
          Imm < 2ULL || (Imm & (Imm - 1ULL)) != 0ULL) {
        return "invalid_check_align";
      }
      if (!UseTemp(Src)) return "undef_temp_src";
    } else if (Op == Cir3Op::StoreDf) {
      // Exact C1 W218 spec: width=1, fm=0x01 (IMM), dst=src=src2=0, imm in {0,1}.
      if (FlagsMode != kCir3FlagImmMode || Dst != 0u || Src != 0u || Src2 != 0u || Imm > 1u) {
        return "invalid_store_df";
      }
    } else if (Op == Cir3Op::LoadNzcv) {
      // Exact C1 W190 spec: width=4, fm=0, src=0, src2=0, imm=0; writes FEX RFLAG_NZCV_LOC u32.
      if (FlagsMode != 0u || Src != 0u || Src2 != 0u || Imm != 0u) return "invalid_load_nzcv";
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::LoadPf || Op == Cir3Op::LoadAf) {
      // Load shadow pf_raw & 0xff or af_raw & 0x10 (w=1|4|8, fm=0, src=src2=imm=0).
      if (FlagsMode != 0u || Src != 0u || Src2 != 0u || Imm != 0u) return "invalid_load_pf_af";
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::StorePf || Op == Cir3Op::StoreAf) {
      // Exact C1 W190 (StorePf=20u) / C1 W201 (StoreAf=25u) spec: width=1|4|8, dst=0, src2=0, fm=0x00 (reg src) | 0x01 (imm).
      if (FlagsMode != 0u && FlagsMode != kCir3FlagImmMode) return "invalid_store_pf_af";
      if (Dst != 0u || Src2 != 0u) return "invalid_store_pf_af";
      if (FlagsMode == kCir3FlagImmMode) {
        if (Src != 0u) return "invalid_store_pf_af_imm";
        Imm &= (Op == Cir3Op::StoreAf) ? 0x10u : 0xffu;
      } else {
        if (Imm != 0u) return "invalid_store_pf_af_reg_imm";
        if (!UseTemp(Src)) return "undef_temp_src";
      }
    } else if (Op == Cir3Op::StoreNzcv) {
      // Exact C1 W192 spec: width=4, dst=0, src2=0, fm=0x00 (reg src) | 0x01 (imm, u32).
      if (FlagsMode != 0u && FlagsMode != kCir3FlagImmMode) return "invalid_store_nzcv";
      if (Dst != 0u || Src2 != 0u) return "invalid_store_nzcv";
      if (FlagsMode == kCir3FlagImmMode) {
        if (Src != 0u || (Imm >> 32) != 0u) return "invalid_store_nzcv_imm";
      } else {
        if (Imm != 0u) return "invalid_store_nzcv_reg_imm";
        if (!UseTemp(Src)) return "undef_temp_src";
      }
    } else if (Op == Cir3Op::Mul) {
      // Exact C1 W198 spec: width=4|8, fm=0x00 mul | 0x01 umulh | 0x02 mulh, reg-reg, imm=0.
      if (FlagsMode > 0x02u || Imm != 0u) return "invalid_mul";
      if (!UseTemp(Src)) return "undef_temp_src";
      if (!UseTemp(Src2)) return "undef_temp_src2";
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::Ror) {
      // Exact C1 W199 spec: width=4|8, fm=0x00 (reg src2) | 0x01 (imm), zero mem/flags.
      if (FlagsMode != 0u && FlagsMode != kCir3FlagImmMode) return "invalid_ror";
      if (!UseTemp(Src)) return "undef_temp_src";
      if (FlagsMode == kCir3FlagImmMode) {
        if (Src2 != 0u) return "imm_mode_nonzero_src2";
        Imm &= WidthMask(Width);
      } else {
        if (Imm != 0u) return "reg_mode_nonzero_imm";
        if (!UseTemp(Src2)) return "undef_temp_src2";
      }
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::Rev || Op == Cir3Op::Bswap) {
      // Exact C1 W199/W229 spec: width=2|4|8, fm=0x00, src2=0, imm=0, zero mem/flags.
      if (FlagsMode != 0u || Src2 != 0u || Imm != 0u) return "invalid_rev";
      if (!UseTemp(Src)) return "undef_temp_src";
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::Extr) {
      // Exact C1 W228@272f47a3 spec: w=4|8, fm=(lsb<<2), lsb < wbits, src=lo, src2=hi, imm=0.
      const uint32_t WBits = static_cast<uint32_t>(Width) * 8u;
      const uint32_t Lsb = static_cast<uint32_t>(FlagsMode >> 2);
      if ((FlagsMode & 0x03u) != 0u || Lsb >= WBits || Imm != 0u) return "invalid_extr";
      if (!UseTemp(Src) || !UseTemp(Src2)) return "undef_temp_src";
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::RotateNzcv) {
      // Exact C1 W220@861e57c spec: width=1|2|4|8, fm=ROR(0x20)|DISCARD(0x10)|IMM(0x01).
      if ((FlagsMode & 0xceu) != 0u) return "invalid_rotate_nzcv";
      const bool ImmMode = (FlagsMode & kCir3FlagImmMode) != 0u;
      const bool Discard = (FlagsMode & kCir3FlagDiscardDst) != 0u;
      if (Discard && Dst != 0u) return "invalid_rotate_nzcv_dst";
      if (ImmMode && Src2 != 0u) return "invalid_rotate_nzcv_imm";
      if (!UseTemp(Src)) return "undef_temp_src";
      if (!ImmMode && !UseTemp(Src2)) return "undef_temp_src2";
      if (!Discard && IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::RotateFlags) {
      // Exact H3 W409 spec: width=1|2|4|8, dst=0, fm=ROR(0x20)|IMM(0x01), src=result, src2/imm=shift.
      if (Dst != 0u || (FlagsMode & ~static_cast<uint8_t>(0x20u | kCir3FlagImmMode)) != 0u) {
        return "invalid_rotate_flags";
      }
      const bool ImmMode = (FlagsMode & kCir3FlagImmMode) != 0u;
      if (ImmMode && Src2 != 0u) return "invalid_rotate_flags_imm";
      if (!ImmMode && Imm != 0u) return "invalid_rotate_flags_reg_imm";
      if (!UseTemp(Src)) return "undef_temp_src";
      if (!ImmMode && !UseTemp(Src2)) return "undef_temp_src2";
    } else if (Op == Cir3Op::RmifNzcv) {
      // Exact C1 W225 spec: w=8, dst=0, src=val(or imm w/ fm&1), src2=rot(0..63), fm=(mask4<<4)|IMM.
      if (Dst != 0u || (FlagsMode & 0x0eu) != 0u || Src2 > 63u) {
        return "invalid_rmif_nzcv";
      }
      const bool ImmMode = (FlagsMode & kCir3FlagImmMode) != 0u;
      if (ImmMode) {
        if (Src != 0u) return "invalid_rmif_nzcv_imm";
      } else {
        if (Imm != 0u) return "invalid_rmif_nzcv_reg_imm";
        if (!UseTemp(Src)) return "undef_temp_src";
      }
    } else if (Op == Cir3Op::LoadTls) {
      if (Src != 0u || Src2 != 0u) return "invalid_load_tls";
      if ((FlagsMode & ~0x21u) != 0u || ((FlagsMode & kCir3FlagSignExtend) != 0u && Width == 8u)) {
        return "invalid_load_tls_flags";
      }
      if ((FlagsMode & kCir3FlagImmMode) == 0u && Imm != 0u) return "invalid_load_tls_imm";
    } else if (Op == Cir3Op::LoadCtxField) {
      // Exact C1 W255@b77aabb spec: fm 0..2 w=8, fm 3 (MXCSR) w=4|8, fm 4..5 (FCW/FTW) w=2|4|8.
      if (Src != 0u || Src2 != 0u || Imm != 0u) return "invalid_load_ctx_field";
      if (FlagsMode <= 2u) {
        if (Width != 8u) return "invalid_load_ctx_field_width";
      } else if (FlagsMode == 3u) {
        if (Width != 4u && Width != 8u) return "invalid_load_ctx_field_width";
      } else if (FlagsMode == 4u || FlagsMode == 5u) {
        if (Width != 2u && Width != 4u && Width != 8u) return "invalid_load_ctx_field_width";
      } else {
        return "invalid_load_ctx_field";
      }
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::VecLoad) {
      // Exact C1 W245/W255@b77aabb spec: w=8|16, dst=vec(0..23), src=base_gpr, src2=0, fm=0|1.
      if ((FlagsMode & ~kCir3FlagImmMode) != 0u || Dst >= kCir3VecSlots || Src2 != 0u) return "invalid_vec_load";
      if ((FlagsMode & kCir3FlagImmMode) == 0u && Imm != 0u) return "load_reg_nonzero_imm";
      if (!UseTemp(Src)) return "undef_temp_base";
      DefVecTemp(Dst);
    } else if (Op == Cir3Op::VecStore) {
      // Exact C1 W245/W255@b77aabb spec: w=8|16, dst=0, src=base_gpr, src2=vec(0..23), fm=0|1.
      const uint32_t NParts = (Width == 16u) ? 2u : 1u;
      if (TotalStores + NParts > kCir3MaxStores) return "multiple_stores_unsupported";
      if ((FlagsMode & ~kCir3FlagImmMode) != 0u || Dst != 0u || Src2 >= kCir3VecSlots) return "invalid_vec_store";
      if ((FlagsMode & kCir3FlagImmMode) == 0u && Imm != 0u) return "store_reg_nonzero_imm";
      if (!UseTemp(Src)) return "undef_temp_base";
      if (!UseVecTemp(Src2)) return "undef_temp_vec";
      TotalStores += NParts;
      SawStore = true;
    } else if (Op == Cir3Op::VecMov) {
      // Exact C1 W249/W255@b77aabb spec: w=16, fm=0, dst<24, src<24, src2=0, imm=0, zero flags.
      if (FlagsMode != 0u || Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 != 0u || Imm != 0u) return "invalid_vec_mov";
      if (!UseVecTemp(Src)) return "undef_temp_vec";
      DefVecTemp(Dst);
    } else if (Op == Cir3Op::VecXor || Op == Cir3Op::VecAnd || Op == Cir3Op::VecOr) {
      // Exact C1 W249/W255@b77aabb spec: w=16, fm=0, dst<24, src<24, src2<24, imm=0, zero flags.
      if (FlagsMode != 0u || Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots || Imm != 0u) return "invalid_vec_alu";
      if (!(Op == Cir3Op::VecXor && Src == Src2)) {
        if (!UseVecTemp(Src) || !UseVecTemp(Src2)) return "undef_temp_vec";
      }
      DefVecTemp(Dst);
    } else if (Op == Cir3Op::VecFromGpr) {
      // Exact C1 W250/W255@b77aabb spec: w=4|8, fm=0, dst<24, src=gpr/temp, src2=0, imm=0, zero flags.
      if (FlagsMode != 0u || Dst >= kCir3VecSlots || Src2 != 0u || Imm != 0u) return "invalid_vec_from_gpr";
      if (!UseTemp(Src)) return "undef_temp_src";
      DefVecTemp(Dst);
    } else if (Op == Cir3Op::VecToGpr) {
      // Exact C1 W250/W255@b77aabb spec: w=4|8, fm=0, dst=gpr/temp, src<24, src2=0, imm=0, zero flags.
      if (FlagsMode != 0u || Src >= kCir3VecSlots || Src2 != 0u || Imm != 0u) return "invalid_vec_to_gpr";
      if (!UseVecTemp(Src)) return "undef_temp_vec";
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::VecZipLo || Op == Cir3Op::VecZipHi) {
      // Exact C1 W252/W255@b77aabb spec: w=1|2|4|8, fm=0, dst/src/src2<24, imm=0, zero flags.
      if (FlagsMode != 0u || Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots || Imm != 0u) return "invalid_vec_zip";
      if (!UseVecTemp(Src) || !UseVecTemp(Src2)) return "undef_temp_vec";
      DefVecTemp(Dst);
    } else if (Op == Cir3Op::VecExtractElem) {
      // Exact C1 W256@4d9f06eb spec: w=1|2|4|8, fm=0, src<24, src2=0, imm=lane (<16/w), zero flags.
      if (FlagsMode != 0u || Src >= kCir3VecSlots || Src2 != 0u || Imm >= (16u / Width)) return "invalid_vec_extract_elem";
      if (!UseVecTemp(Src)) return "undef_temp_vec";
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::VecInsertElem) {
      // Exact C1 W256@4d9f06eb spec: w=1|2|4|8, fm=0, dst/src<24, src2=gpr/temp, imm=lane (<16/w), zero flags.
      if (FlagsMode != 0u || Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Imm >= (16u / Width)) return "invalid_vec_insert_elem";
      if (!UseVecTemp(Src)) return "undef_temp_vec";
      if (!UseTemp(Src2)) return "undef_temp_src";
      DefVecTemp(Dst);
    } else if (Op == Cir3Op::VecCmpEqB) {
      // Exact ColdIR2BExecute.c VEC_CMPEQ_B=55u spec: w=16, fm=0, dst/src/src2<24, imm=0, zero flags.
      if (FlagsMode != 0u || Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots || Imm != 0u) return "invalid_vec_cmpeq_b";
      if (!UseVecTemp(Src) || !UseVecTemp(Src2)) return "undef_temp_vec";
      DefVecTemp(Dst);
    } else if (Op == Cir3Op::VecPmovmskb) {
      // Exact ColdIR2BExecute.c VEC_PMOVMSKB=56u spec: w=4|8, fm=0..3 (lane=1<<fm B), src<24, src2=0, imm=0, zero flags.
      if (FlagsMode > 3u || Src >= kCir3VecSlots || Src2 != 0u || Imm != 0u) return "invalid_vec_pmovmskb";
      if (!UseVecTemp(Src)) return "undef_temp_vec";
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::VecAddI || Op == Cir3Op::VecSubI) {
      // Exact ColdIR2BExecute.c VEC_ADD_I=57u/VEC_SUB_I=58u spec: w=1|2|4|8, fm=0, dst/src/src2<24, imm=0, zero flags.
      if (FlagsMode != 0u || Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots || Imm != 0u) return "invalid_vec_arith";
      if (!UseVecTemp(Src) || !UseVecTemp(Src2)) return "undef_temp_vec";
      DefVecTemp(Dst);
    } else if (Op == Cir3Op::VecAluExt) {
      if (Dst >= kCir3VecSlots || FlagsMode > 94u) return "invalid_vec_alu_ext";
      if (FlagsMode == 90u || FlagsMode == 91u) {
        if (Src != 0u || Src2 != 0u) return "invalid_vec_alu_ext";
        if (FlagsMode == 91u && !UseVecTemp(Dst)) return "undef_temp_vec";
        DefVecTemp(Dst);
      } else if (Imm != 0u) {
        return "invalid_vec_alu_ext";
      } else if (FlagsMode <= 4u || FlagsMode == 7u || FlagsMode == 8u || FlagsMode == 11u || (FlagsMode >= 15u && FlagsMode <= 37u) || (FlagsMode >= 44u && FlagsMode <= 49u) || (FlagsMode >= 51u && FlagsMode <= 53u) || FlagsMode == 58u || (FlagsMode >= 60u && FlagsMode <= 63u) || (FlagsMode >= 65u && FlagsMode <= 68u) || (FlagsMode >= 70u && FlagsMode <= 85u) || FlagsMode >= 87u) {
        if (Src >= kCir3VecSlots || Src2 >= kCir3VecSlots) return "invalid_vec_alu_ext";
        if (!UseVecTemp(Src) || !UseVecTemp(Src2)) return "undef_temp_vec";
      } else if (FlagsMode == 5u || FlagsMode == 9u || FlagsMode == 10u || (FlagsMode >= 12u && FlagsMode <= 14u) || (FlagsMode >= 38u && FlagsMode <= 43u) || FlagsMode == 50u || (FlagsMode >= 54u && FlagsMode <= 57u) || FlagsMode == 59u || FlagsMode == 64u || FlagsMode == 86u) {
        if (Src >= kCir3VecSlots || Src2 != 0u) return "invalid_vec_alu_ext";
        if (!UseVecTemp(Src)) return "undef_temp_vec";
      } else if (FlagsMode == 69u) {
        if (!UseTemp(Src) || !UseTemp(Src2)) return "undef_temp_src";
      } else {
        if (Src2 != 0u) return "invalid_vec_alu_ext";
        if (!UseTemp(Src)) return "undef_temp_src";
      }
      DefVecTemp(Dst);
    } else if (Op == Cir3Op::VecBsl) {
      if (FlagsMode > 10u || Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots ||
          Reserved >= kCir3VecSlots || Imm != 0u) return "invalid_vec_bsl";
      if (!UseVecTemp(Src) || !UseVecTemp(Src2) || !UseVecTemp(static_cast<uint8_t>(Reserved))) return "undef_temp_vec";
      DefVecTemp(Dst);
    } else if (Op == Cir3Op::VecElem) {
      const uint64_t NLanes = static_cast<uint64_t>(16u / Width);
      if (FlagsMode > 1u || Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Imm >= NLanes) return "invalid_vec_elem";
      if (!UseVecTemp(Src)) return "undef_temp_vec";
      if (FlagsMode == 0u) {
        if (Src2 != 0u || Reserved != 0u) return "invalid_vec_elem";
      } else {
        if (Src2 >= kCir3VecSlots || static_cast<uint64_t>(Reserved) >= NLanes) return "invalid_vec_elem";
        if (!UseVecTemp(Src2)) return "undef_temp_vec";
      }
      DefVecTemp(Dst);
    } else if (Op == Cir3Op::VecShiftI) {
      if (FlagsMode > 11u || Dst >= kCir3VecSlots || Src >= kCir3VecSlots) return "invalid_vec_shift_i";
      if (FlagsMode == 11u) {
        if (Src2 != 0u || Imm > 255u || !UseVecTemp(Src)) return "invalid_vec_shift_i";
      } else if (FlagsMode <= 2u) {
        if (Src2 != 0u || Imm > 255u) return "invalid_vec_shift_i";
        if (!UseVecTemp(Src)) return "undef_temp_vec";
      } else if (FlagsMode >= 3u && FlagsMode <= 6u) {
        const uint64_t SWBits = static_cast<uint64_t>(Width) * 16u;
        if (Imm > SWBits || (FlagsMode >= 4u && Imm == 0u)) return "invalid_vec_shift_i";
        if (FlagsMode == 4u || FlagsMode == 6u) {
          if (Src2 >= kCir3VecSlots) return "invalid_vec_shift_i";
          if (!UseVecTemp(Src) || !UseVecTemp(Src2)) return "undef_temp_vec";
        } else {
          if (Src2 != 0u) return "invalid_vec_shift_i";
          if (!UseVecTemp(Src)) return "undef_temp_vec";
        }
      } else if (FlagsMode == 7u || FlagsMode == 8u) {
        const uint64_t WBits = static_cast<uint64_t>(Width) * 8u;
        if (Src2 != 0u || !UseVecTemp(Src)) return "invalid_vec_shift_i";
        if (FlagsMode == 7u && (Imm == 0u || Imm > WBits)) return "invalid_vec_shift_i";
        if (FlagsMode == 8u && Imm >= WBits) return "invalid_vec_shift_i";
      } else {
        const uint64_t SWBits = static_cast<uint64_t>(Width) * 4u;
        if (Src2 != 0u || Imm >= SWBits) return "invalid_vec_shift_i";
        if (!UseVecTemp(Src)) return "undef_temp_vec";
      }
      DefVecTemp(Dst);
    } else if (Op == Cir3Op::Crc32) {
      if (Imm != 0u) return "invalid_crc32";
      if (FlagsMode == 0u) {
        if (!UseTemp(Src) || !UseTemp(Src2)) return "undef_temp_src";
      } else if (FlagsMode == 1u) {
        if ((Width != 4u && Width != 8u) || Src2 != 0u) return "invalid_rbit";
        if (!UseTemp(Src)) return "undef_temp_src";
      } else {
        return "invalid_crc32";
      }
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::VecExtr) {
      const uint64_t MaxIdx = (Width == 1u) ? 32u : static_cast<uint64_t>(16u / Width);
      if (FlagsMode != 0u || Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots || Imm >= MaxIdx) return "invalid_vec_extr";
      if (!UseVecTemp(Src) || !UseVecTemp(Src2)) return "undef_temp_vec";
      DefVecTemp(Dst);
    } else if (Op == Cir3Op::CarryInvert) {
      // Exact C1 W224 spec: nzcv ^= 0x20000000, w=4, fm=0, dst=src=src2=imm=0, PF/AF untouched.
      if (FlagsMode != 0u || Dst != 0u || Src != 0u || Src2 != 0u || Imm != 0u) {
        return "invalid_carry_invert";
      }
    } else if (Op == Cir3Op::ShiftNzcv) {
      // Exact locked C1 W203 / H1 W361 wire contract (#4741): width=1|2|4|8,
      // fm bit0=IMM_MODE(0x01), bit2=WRITE_PF(0x04), bit4=DISCARD_DST(0x10),
      // bits6..5=kind (0x00=SHL, 0x20=LSHR, 0x40=ASHR; 0x60 rejected), bits1,3,7=0.
      if ((FlagsMode & 0x8au) != 0u || (FlagsMode & 0x60u) == 0x60u) return "invalid_shift_nzcv";
      const bool DiscardDst = (FlagsMode & kCir3FlagDiscardDst) != 0u;
      if (DiscardDst && Dst != 0u) return "discard_dst_nonzero_dst";
      if (!UseTemp(Src)) return "undef_temp_src";
      if ((FlagsMode & kCir3FlagImmMode) != 0u) {
        if (Src2 != 0u) return "imm_mode_nonzero_src2";
        Imm &= (Width == 8u) ? 63u : 31u;
      } else {
        if (Imm != 0u) return "reg_mode_nonzero_imm";
        if (!UseTemp(Src2)) return "undef_temp_src2";
      }
      if (!DiscardDst && IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::Store) {
      if (TotalStores >= kCir3MaxStores) return "multiple_stores_unsupported";
      if (Dst != 0u || (FlagsMode & ~kCir3FlagImmMode) != 0u) return "invalid_store";
      if (!UseTemp(Src)) return "undef_temp_base";
      if (!UseTemp(Src2)) return "undef_temp_val";
      if ((FlagsMode & kCir3FlagImmMode) == 0u && Imm != 0u) return "store_reg_nonzero_imm";
      ++TotalStores;
      SawStore = true;
    } else if (Op == Cir3Op::BitCount) {
      // Exact C1 W211 / H1 W370 spec (#4813): width=2|4|8,
      // fm bits6..5: 0x00=POPCNT, 0x20=CTZ (0->wbits), 0x40=BSWAP (0x60 rejected);
      // bit2 (0x04)=WRITE_ZF_ONLY (POPCNT only), bits0,1,3,4,7=0, src2=0, imm=0.
      if ((FlagsMode & 0x9bu) != 0u || (FlagsMode & 0x60u) == 0x60u) return "invalid_bitcount";
      if ((FlagsMode & 0x04u) != 0u && (FlagsMode & 0x60u) != 0x00u) return "bitcount_zf_non_popcnt";
      if (Src2 != 0u || Imm != 0u) return "invalid_bitcount_operand";
      if (!UseTemp(Src)) return "undef_temp_src";
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::Mulh) {
      // Exact C1 W210 / H1 W368 spec (#4801): width=4|8,
      // fm: 0x01=IMM_MODE, 0x20=SIGNED (0=UMULH, 1=SMULH), bits1..4,6..7=0, zero flags modified.
      if ((FlagsMode & 0xdeu) != 0u) return "invalid_mulh";
      if (!UseTemp(Src)) return "undef_temp_src";
      if ((FlagsMode & kCir3FlagImmMode) != 0u) {
        if (Src2 != 0u) return "imm_mode_nonzero_src2";
        Imm &= WidthMask(Width);
      } else {
        if (Imm != 0u) return "reg_mode_nonzero_imm";
        if (!UseTemp(Src2)) return "undef_temp_src2";
      }
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::BitTest) {
      // Exact C1 W207 / H1 W365 spec (#4782): width=2|4|8,
      // fm: 0x01=IMM_MODE, 0x10=DISCARD_DST (BT w/ dst=0),
      //     bits6..5=kind (0=BT,1=BTS,2=BTR,3=BTC), bits1,2,3,7=0.
      if ((FlagsMode & 0x8eu) != 0u) return "invalid_bittest";
      const bool DiscardDst = (FlagsMode & kCir3FlagDiscardDst) != 0u;
      if (DiscardDst && Dst != 0u) return "discard_dst_nonzero_dst";
      if (!UseTemp(Src)) return "undef_temp_src";
      if ((FlagsMode & kCir3FlagImmMode) != 0u) {
        if (Src2 != 0u) return "imm_mode_nonzero_src2";
        Imm &= static_cast<uint64_t>(Width) * 8u - 1u;
      } else {
        if (Imm != 0u) return "reg_mode_nonzero_imm";
        if (!UseTemp(Src2)) return "undef_temp_src2";
      }
      if (!DiscardDst && IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::AdcSbb) {
      // Exact C1 W206 / H1 W364 spec (#4782): width=1|2|4|8,
      // fm: 0x01=IMM_MODE, 0x02=WRITE_NZCV, 0x04=WRITE_PF, 0x08=WRITE_AF,
      //     0x10=DISCARD_DST, 0x20=SUB_BORROW (0=ADC, 1=SBB), bits7..6=0.
      if ((FlagsMode & 0xc0u) != 0u) return "invalid_adc_sbb";
      const bool DiscardDst = (FlagsMode & kCir3FlagDiscardDst) != 0u;
      if (DiscardDst && Dst != 0u) return "discard_dst_nonzero_dst";
      if (!UseTemp(Src)) return "undef_temp_src";
      if ((FlagsMode & kCir3FlagImmMode) != 0u) {
        if (Src2 != 0u) return "imm_mode_nonzero_src2";
        Imm &= WidthMask(Width);
      } else {
        if (Imm != 0u) return "reg_mode_nonzero_imm";
        if (!UseTemp(Src2)) return "undef_temp_src2";
      }
      if (!DiscardDst && IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::SelectCc) {
      // Exact C1 W204 / H1 W362 spec (#4752): width=1|2|4|8, fm=(cc<<4)|imm_mode (bits1..3=0),
      // src=false_val, src2/imm=true_val, zero flags modified.
      if ((FlagsMode & 0x0eu) != 0u) return "invalid_select_cc";
      const bool ImmMode = (FlagsMode & kCir3FlagImmMode) != 0u;
      if (!UseTemp(Src)) return "undef_temp_src";
      if (ImmMode) {
        if (Src2 != 0u) return "imm_mode_nonzero_src2";
        Imm &= WidthMask(Width);
      } else {
        if (Imm != 0u) return "reg_mode_nonzero_imm";
        if (!UseTemp(Src2)) return "undef_temp_src2";
      }
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else if (Op == Cir3Op::Select) {
      // Exact C1 W179 spec: src=true_val, src2=false_val (or 0 in imm_mode),
      // fm=(cond<<1)|imm_mode (cond 0..15, bits 5..7 == 0).
      if ((FlagsMode & 0xe0u) != 0u) return "invalid_select";
      const bool ImmMode = (FlagsMode & kCir3FlagImmMode) != 0u;
      if (!UseTemp(Src)) return "undef_temp_src";
      if (ImmMode) {
        if (Src2 != 0u) return "imm_mode_nonzero_src2";
        Imm &= WidthMask(Width);
      } else {
        if (Imm != 0u) return "reg_mode_nonzero_imm";
        if (!UseTemp(Src2)) return "undef_temp_src2";
      }
      if (IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    } else {
      if ((FlagsMode & 0xe0u) != 0u) return "invalid_flags_mode";
      const bool ImmMode = (FlagsMode & kCir3FlagImmMode) != 0u;
      const bool Discard = (FlagsMode & kCir3FlagDiscardDst) != 0u;
      if (Discard && Dst != 0u) return "discard_nonzero_dst";
      if (Op == Cir3Op::Const) {
        if (Src != 0u || Src2 != 0u || FlagsMode != kCir3FlagImmMode) return "invalid_const";
        Imm &= WidthMask(Width);
      } else if (Op == Cir3Op::Copy || Op == Cir3Op::Not) {
        if (Src2 != 0u || FlagsMode != 0u || Imm != 0u) return "invalid_unary";
        if (!UseTemp(Src)) return "undef_temp_src";
      } else {
        if (IsTempSlot(Src) && (DefinedTempMask & TempBit(Src)) == 0u) return "undef_temp_src";
        if (ImmMode) {
          if (Src2 != 0u) return "imm_mode_nonzero_src2";
          Imm &= WidthMask(Width);
        } else {
          if (Imm != 0u) return "reg_mode_nonzero_imm";
          if (!UseTemp(Src2)) return "undef_temp_src2";
        }
      }
      if (!Discard && IsTempSlot(Dst)) DefinedTempMask |= TempBit(Dst);
    }
    // H1 W373: if a lazily deferred PendingAfHelper has a source slot about to be
    // overwritten by Dst (e.g., sbb8/sbb16 BFI into rax before OP_STOREAF), flush
    // the helper Xor/Not BEFORE this record clobbers its input.
    if (PendingAfHelper &&
        Op != Cir3Op::CheckAlign &&
        Op != Cir3Op::Store && Op != Cir3Op::StoreNzcv &&
        Op != Cir3Op::StorePf && Op != Cir3Op::StoreAf &&
        (FlagsMode & kCir3FlagDiscardDst) == 0u &&
        (Dst == PendingAfHelper->Src1 ||
         (!PendingAfHelper->IsNot && Dst == PendingAfHelper->Src2))) {
      if (Records.size() + 1u >= kCir3MaxRecords) return "record_count_overflow";
      const auto H = *PendingAfHelper;
      PendingAfHelper.reset();
      if (H.IsNot) {
        Records.push_back(Cir3Record{static_cast<uint8_t>(Cir3Op::Not), 4u, H.Slot, H.Src1, 0u, 0u, 0u, 0u});
      } else {
        Records.push_back(Cir3Record{static_cast<uint8_t>(Cir3Op::Xor), 4u, H.Slot, H.Src1, H.Src2, 0u, 0u, 0u});
      }
      if (IsTempSlot(H.Slot)) DefinedTempMask |= TempBit(H.Slot);
      InvalidateWrittenSlot(H.Slot);
    }
    if (Records.size() >= kCir3MaxRecords) return "record_count_overflow";
    Records.push_back(Cir3Record{static_cast<uint8_t>(Op), Width, Dst, Src, Src2, FlagsMode, Reserved, Imm});
    const bool IsPureSideEffect =
        Op == Cir3Op::Store || Op == Cir3Op::StoreScaled || Op == Cir3Op::VecStore ||
        Op == Cir3Op::StoreNzcv || Op == Cir3Op::StorePf || Op == Cir3Op::StoreAf ||
        Op == Cir3Op::StoreDf || Op == Cir3Op::CheckAlign || (FlagsMode & kCir3FlagDiscardDst) != 0u;
    if (!IsPureSideEffect) {
      InvalidateWrittenSlot(Dst);
    }
    return {};
  };

  auto EmitBinaryAlu = [&](const FEXCore::IR::IRListView& View, FEXCore::IR::Ref CN,
                           const FEXCore::IR::IROp_Header* OpH, Cir3Op Op,
                           FEXCore::IR::OrderedNodeWrapper S1, FEXCore::IR::OrderedNodeWrapper S2,
                           uint8_t BaseFlags, bool SetsFlag) -> std::string {
    const bool AllowNarrow =
        (Op == Cir3Op::Add || Op == Cir3Op::Sub || Op == Cir3Op::And ||
         Op == Cir3Op::Or || Op == Cir3Op::Xor || Op == Cir3Op::AdcSbb);
    const auto W = AllowNarrow ? MemSizeToWidth(OpH->Size) : AluSizeToWidth(OpH->Size);
    const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
    auto Src1 = TryResolveRegSlot(View, S1);
    // H1 W376: handle commuted inline constant on LHS (e.g. fs:[0x28] -> Add(0x28, fs_base)).
    if (!Src1 && (Op == Cir3Op::Add || Op == Cir3Op::And || Op == Cir3Op::Or || Op == Cir3Op::Xor)) {
      if (const auto C1 = TryResolveInlineConst(View, S1, Input.EntryRIP)) {
        if (const auto R2 = TryResolveRegSlot(View, S2)) {
          Src1 = R2;
          std::swap(S1, S2);
        }
      }
    }
    // H1 W390: handle inline constant on LHS of Sub (e.g. NEG -> Sub(0, x)) via ScratchA.
    if (!Src1 && Op == Cir3Op::Sub && W) {
      if (const auto C1 = TryResolveInlineConst(View, S1, Input.EntryRIP)) {
        const uint8_t CW = (*W < 4u) ? 4u : *W;
        if (auto E = Emit(Cir3Op::Const, CW, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C1) & WidthMask(*W)); !E.empty()) return E;
        Src1 = kCir3ScratchSlotA;
      }
    }
    if (!W || !Dst || !Src1) return "unsupported_alu_operand";
    if (const auto C2 = TryResolveInlineConst(View, S2, Input.EntryRIP)) {
      if (auto E = Emit(Op, *W, *Dst, *Src1, 0u, static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode), (*C2) & WidthMask(*W)); !E.empty()) return E;
    } else {
      const auto Src2 = TryResolveRegSlot(View, S2);
      if (!Src2) return "unsupported_alu_src2";
      if (auto E = Emit(Op, *W, *Dst, *Src1, *Src2, BaseFlags, 0u); !E.empty()) return E;
    }
    if (SetsFlag) {
      LastFlagRecIdx = Records.size() - 1u;
      LastFlagDstSlot = *Dst;
      LastFlagWasAddOrAnd = false;
      LastFlagWasNarrowSubNZCV = false;
      LastFlagWasNarrowTestNZ = false;
      LastPlainSubRecIdx.reset();
      LastPlainSubDstSlot.reset();
      if (Op == Cir3Op::Add || Op == Cir3Op::And) {
        if (auto E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); !E.empty()) return E;
      }
    }
    return {};
  };

  bool SawTerm = false;
  uint8_t TermKind = static_cast<uint8_t>(Cir3TermKind::StraightLine);
  uint8_t CondKind = 0u;
  uint64_t FallthroughRIP = 0u;
  uint64_t TakenRIP = 0u;

  // H1 W375: snapshot current block ops so immediate shifts can look ahead for a
  // real shift-flag-pack ending in OP_STORENZCV (vs dead-flag / helper shifts).
  using BlockOpEntry = decltype(*IR.GetCode(Blocks[BlockIdx].Node).begin());
  std::vector<BlockOpEntry> BlockOps;
  for (auto Entry : IR.GetCode(Blocks[BlockIdx].Node)) BlockOps.push_back(Entry);
  auto IsShiftFlagPackAhead = [&](size_t FromIdx) -> bool {
    for (size_t k = FromIdx + 1u; k < BlockOps.size(); ++k) {
      auto [NextCN, NextOp] = BlockOps[k]; (void)NextCN;
      if (!NextOp) return false;
      switch (NextOp->Op) {
      case FEXCore::IR::IROps::OP_INLINECONSTANT:
      case FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET:
      case FEXCore::IR::IROps::OP_SUBNZCV:
      case FEXCore::IR::IROps::OP_XOR:
      case FEXCore::IR::IROps::OP_BFE:
      case FEXCore::IR::IROps::OP_LOADNZCV:
      case FEXCore::IR::IROps::OP_BFI:
      case FEXCore::IR::IROps::OP_INVALIDATEFLAGS:
        continue;
      case FEXCore::IR::IROps::OP_STORENZCV:
        return true;
      default:
        return false;
      }
    }
    return false;
  };

  for (size_t OpIdx = 0u; OpIdx < BlockOps.size(); ++OpIdx) {
    auto [CN, IROp] = BlockOps[OpIdx];
    if (!IROp) return Reject(Input.EntryRIP, "null_ir_op");
    if (SawTerm) {
      if (IROp->Op != FEXCore::IR::IROps::OP_ENDBLOCK && IROp->Op != FEXCore::IR::IROps::OP_DUMMY) {
        return Reject(Input.EntryRIP, "op_after_terminator", std::string(FEXCore::IR::GetName(IROp->Op)));
      }
      continue;
    }
    if (PendingStoreRip &&
        IROp->Op != FEXCore::IR::IROps::OP_EXITFUNCTION &&
        IROp->Op != FEXCore::IR::IROps::OP_INLINECONSTANT &&
        IROp->Op != FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET &&
        IROp->Op != FEXCore::IR::IROps::OP_INVALIDATEFLAGS &&
        IROp->Op != FEXCore::IR::IROps::OP_DUMMY &&
        IROp->Op != FEXCore::IR::IROps::OP_ENDBLOCK) {
      return Reject(Input.EntryRIP, "store_rip_before_non_exit",
                    std::string(FEXCore::IR::GetName(IROp->Op)));
    }
    if (InShiftFlagPack) {
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_INLINECONSTANT:
      case FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET:
      case FEXCore::IR::IROps::OP_SUBNZCV:
      case FEXCore::IR::IROps::OP_XOR:
      case FEXCore::IR::IROps::OP_BFE:
      case FEXCore::IR::IROps::OP_LOADNZCV:
      case FEXCore::IR::IROps::OP_BFI:
      case FEXCore::IR::IROps::OP_INVALIDATEFLAGS: continue;
      case FEXCore::IR::IROps::OP_STORENZCV: InShiftFlagPack = false; continue;
      default: return Reject(Input.EntryRIP, "unexpected_op_in_shift_flag_pack", std::string(FEXCore::IR::GetName(IROp->Op)));
      }
    }
    if (CarryInvertReg.has_value()) {
      if (IROp->Op == FEXCore::IR::IROps::OP_INLINECONSTANT) continue;
      if (!CarryInvertFlipped && IROp->Op == FEXCore::IR::IROps::OP_XOR) {
        const auto* X = IR.GetOp<FEXCore::IR::IROp_Xor>(CN);
        const auto C2 = TryResolveInlineConst(IR, X->Src2, Input.EntryRIP);
        const auto XSrc1 = TryResolveRegSlot(IR, X->Src1);
        const auto XDst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
        if (C2 && *C2 == kCarryInvertMask &&
            XSrc1 && CarryInvertSlot && *XSrc1 == *CarryInvertSlot && XDst) {
          CarryInvertFlipped = true;
          CarryInvertXorSlot = *XDst;
          continue;
        }
      }
      if (CarryInvertFlipped && IROp->Op == FEXCore::IR::IROps::OP_STORENZCV) {
        const auto ValSlot = TryResolveRegSlot(IR, IR.GetOp<FEXCore::IR::IROp_StoreNZCV>(CN)->Value);
        if (ValSlot && CarryInvertXorSlot && *ValSlot == *CarryInvertXorSlot) {
          CarryInvertReg.reset();
          CarryInvertSlot.reset();
          CarryInvertXorSlot.reset();
          CarryInvertFlipped = false;
          continue;
        }
      }
      // Peephole did not complete: materialize exact LoadNZCV (and optional carry-invert XOR)
      // per C1 W190 instead of rejecting incomplete_carry_invert, then fall through.
      if (!CarryInvertSlot.has_value()) {
        return Reject(Input.EntryRIP, "incomplete_carry_invert", std::string(FEXCore::IR::GetName(IROp->Op)));
      }
      if (auto E = Emit(Cir3Op::LoadNzcv, 4u, *CarryInvertSlot, 0u, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "LoadNZCV");
      }
      if (CarryInvertFlipped) {
        if (!CarryInvertXorSlot.has_value()) {
          return Reject(Input.EntryRIP, "incomplete_carry_invert", std::string(FEXCore::IR::GetName(IROp->Op)));
        }
        if (auto E = Emit(Cir3Op::Xor, 4u, *CarryInvertXorSlot, *CarryInvertSlot, 0u,
                          kCir3FlagImmMode, kCarryInvertMask); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "LoadNZCV");
        }
      }
      CarryInvertReg.reset();
      CarryInvertSlot.reset();
      CarryInvertXorSlot.reset();
      CarryInvertFlipped = false;
    }

    switch (IROp->Op) {
    case FEXCore::IR::IROps::OP_DUMMY:
    case FEXCore::IR::IROps::OP_BEGINBLOCK:
    case FEXCore::IR::IROps::OP_ENDBLOCK:
    case FEXCore::IR::IROps::OP_CODEBLOCK:
    case FEXCore::IR::IROps::OP_INLINECONSTANT:
    case FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET:
    case FEXCore::IR::IROps::OP_INVALIDATEFLAGS:
    case FEXCore::IR::IROps::OP_PREFETCH:
      break;

    case FEXCore::IR::IROps::OP_GUESTOPCODE:
      if (++GuestInsns > kCir3MaxGuestInsns) return Reject(Input.EntryRIP, "guest_insn_count_overflow", "GuestOpcode");
      break;

    case FEXCore::IR::IROps::OP_CONSTANT: {
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!W || !Dst) return Reject(Input.EntryRIP, "unsupported_constant", "Constant");
      const uint64_t Imm = static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_Constant>(CN)->Constant) & WidthMask(*W);
      if (auto E = Emit(Cir3Op::Const, *W, *Dst, 0u, 0u, kCir3FlagImmMode, Imm); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Constant");
      }
      if (*Dst < 64u && Imm == 0u) SlotIsZero[*Dst] = true;
      break;
    }

    case FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET: {
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!W || !Dst) return Reject(Input.EntryRIP, "unsupported_entrypoint_offset", "EntrypointOffset");
      const uint64_t Imm = (Input.EntryRIP + static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_EntrypointOffset>(CN)->Offset)) & WidthMask(*W);
      if (auto E = Emit(Cir3Op::Const, *W, *Dst, 0u, 0u, kCir3FlagImmMode, Imm); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "EntrypointOffset");
      }
      LastEpOffsetDef = {*Dst, Imm};
      break;
    }

    case FEXCore::IR::IROps::OP_LOADMEM:
    case FEXCore::IR::IROps::OP_LOADMEMTSO:
    case FEXCore::IR::IROps::OP_WASMLOADMEM:
    case FEXCore::IR::IROps::OP_WASMLOADMEMTSO: {
      const bool IsTso = (IROp->Op == FEXCore::IR::IROps::OP_WASMLOADMEMTSO ||
                          IROp->Op == FEXCore::IR::IROps::OP_LOADMEMTSO);
      const bool IsGeneric = (IROp->Op == FEXCore::IR::IROps::OP_LOADMEM ||
                              IROp->Op == FEXCore::IR::IROps::OP_LOADMEMTSO);
      const char* OpName = IsGeneric ? (IsTso ? "LoadMemTSO" : "LoadMem")
                                     : (IsTso ? "WasmLoadMemTSO" : "WasmLoadMem");
      FEXCore::IR::RegClass LoadClass {};
      FEXCore::IR::OrderedNodeWrapper LoadAddr {}, LoadOffset {};
      FEXCore::IR::MemOffsetType LoadOffsetType = FEXCore::IR::MemOffsetType::SXTX;
      uint8_t LoadOffsetScale = 0u;
      if (IROp->Op == FEXCore::IR::IROps::OP_LOADMEMTSO) {
        const auto* L = IR.GetOp<FEXCore::IR::IROp_LoadMemTSO>(CN);
        LoadClass = L->Class; LoadAddr = L->Addr; LoadOffset = L->Offset;
        LoadOffsetType = L->OffsetType; LoadOffsetScale = L->OffsetScale;
      } else if (IROp->Op == FEXCore::IR::IROps::OP_LOADMEM) {
        const auto* L = IR.GetOp<FEXCore::IR::IROp_LoadMem>(CN);
        LoadClass = L->Class; LoadAddr = L->Addr; LoadOffset = L->Offset;
        LoadOffsetType = L->OffsetType; LoadOffsetScale = L->OffsetScale;
      } else if (IsTso) {
        const auto* L = IR.GetOp<FEXCore::IR::IROp_WasmLoadMemTSO>(CN);
        LoadClass = L->Class; LoadAddr = L->Addr; LoadOffset = L->Offset; LoadOffsetScale = L->OffsetScale;
      } else {
        const auto* L = IR.GetOp<FEXCore::IR::IROp_WasmLoadMem>(CN);
        LoadClass = L->Class; LoadAddr = L->Addr; LoadOffset = L->Offset; LoadOffsetScale = L->OffsetScale;
      }
      if (!LoadOffset.IsInvalid() && LoadOffsetType != FEXCore::IR::MemOffsetType::SXTX) {
        return Reject(Input.EntryRIP, "unsupported_mem_offset_type", OpName);
      }
      if (LoadClass == FEXCore::IR::RegClass::FPR) {
        // H1 W399 + H3 W419: lower 1/2/4/8/16B FPR loads (incl. scaled/dynamic offsets) via VecLoad(43u).
        const uint8_t VW = (IROp->Size == FEXCore::IR::OpSize::i128Bit) ? uint8_t{16u}
                         : (IROp->Size == FEXCore::IR::OpSize::i64Bit)  ? uint8_t{8u}
                         : (IROp->Size == FEXCore::IR::OpSize::i32Bit)  ? uint8_t{4u}
                         : (IROp->Size == FEXCore::IR::OpSize::i16Bit)  ? uint8_t{2u}
                         : (IROp->Size == FEXCore::IR::OpSize::i8Bit)   ? uint8_t{1u} : uint8_t{0u};
        const auto XmmDst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
        const auto Base = TryResolveRegSlot(IR, LoadAddr);
        if (VW == 0u || !XmmDst || !Base) return Reject(Input.EntryRIP, "non_gpr_mem_load", OpName);
        if (!LoadOffset.IsInvalid()) {
          uint64_t ScaleLog2 = 0u;
          if (LoadOffsetScale == 1u) ScaleLog2 = 0u;
          else if (LoadOffsetScale == 2u) ScaleLog2 = 1u;
          else if (LoadOffsetScale == 4u) ScaleLog2 = 2u;
          else if (LoadOffsetScale == 8u) ScaleLog2 = 3u;
          else return Reject(Input.EntryRIP, "scaled_mem_offset_unsupported", OpName);
          const auto OffC = TryResolveInlineConst(IR, LoadOffset, Input.EntryRIP);
          if (OffC) {
            if (auto E = Emit(Cir3Op::VecLoad, VW, *XmmDst, *Base, 0u, kCir3FlagImmMode, (*OffC) << ScaleLog2); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), OpName);
            }
          } else {
            const auto Idx = TryResolveRegSlot(IR, LoadOffset);
            if (!Idx) return Reject(Input.EntryRIP, "dynamic_mem_offset_unsupported", OpName);
            uint8_t OffSlot = *Idx;
            if (ScaleLog2 != 0u) {
              if (auto E = Emit(Cir3Op::Shl, 8u, kCir3ScratchSlotB, *Idx, 0u, kCir3FlagImmMode, ScaleLog2); !E.empty()) {
                return Reject(Input.EntryRIP, std::move(E), OpName);
              }
              OffSlot = kCir3ScratchSlotB;
            }
            if (auto E = Emit(Cir3Op::Add, 8u, kCir3ScratchSlotA, *Base, OffSlot, 0u, 0u); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), OpName);
            }
            if (auto E = Emit(Cir3Op::VecLoad, VW, *XmmDst, kCir3ScratchSlotA, 0u, 0u, 0u); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), OpName);
            }
          }
        } else {
          if (auto E = Emit(Cir3Op::VecLoad, VW, *XmmDst, *Base, 0u, 0u, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), OpName);
          }
        }
        break;
      }
      if (LoadClass != FEXCore::IR::RegClass::GPR) {
        return Reject(Input.EntryRIP, "non_gpr_mem_load", OpName);
      }
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Base = TryResolveRegSlot(IR, LoadAddr);
      if (!W || !Dst || !Base) return Reject(Input.EntryRIP, "unsupported_load_operand", OpName);
      auto TryEmitTlsLoad = [&](uint8_t BaseSlot, uint64_t Disp) -> bool {
        const size_t Rn = Records.size();
        uint16_t SegSel = 0xffffu;
        uint64_t EffDisp = Disp;
        if (Rn >= 1u &&
            Records[Rn - 1u].Op == static_cast<uint8_t>(Cir3Op::LoadCtxField) &&
            Records[Rn - 1u].Width == 8u &&
            Records[Rn - 1u].Dst == BaseSlot &&
            (Records[Rn - 1u].FlagsMode == 1u || Records[Rn - 1u].FlagsMode == 2u)) {
          SegSel = static_cast<uint16_t>(Records[Rn - 1u].FlagsMode - 1u);
        } else if (Rn >= 2u && Disp == 0u &&
                   Records[Rn - 2u].Op == static_cast<uint8_t>(Cir3Op::LoadCtxField) &&
                   Records[Rn - 2u].Width == 8u &&
                   (Records[Rn - 2u].FlagsMode == 1u || Records[Rn - 2u].FlagsMode == 2u) &&
                   Records[Rn - 1u].Op == static_cast<uint8_t>(Cir3Op::Add) &&
                   Records[Rn - 1u].Width == 8u &&
                   Records[Rn - 1u].FlagsMode == kCir3FlagImmMode &&
                   Records[Rn - 1u].Src == Records[Rn - 2u].Dst &&
                   Records[Rn - 1u].Dst == BaseSlot) {
          SegSel = static_cast<uint16_t>(Records[Rn - 2u].FlagsMode - 1u);
          EffDisp = Records[Rn - 1u].Imm;
        }
        if (SegSel == 0xffffu || Rn >= kCir3MaxRecords) return false;
        if (AllowMultiBlock) B.HasLoadOrRet = true;
        Cir3Record Rec;
        Rec.Op = static_cast<uint8_t>(Cir3Op::LoadTls);
        Rec.Width = *W;
        Rec.Dst = *Dst;
        Rec.Src = 0u;
        Rec.Src2 = 0u;
        Rec.FlagsMode = (EffDisp != 0u) ? kCir3FlagImmMode : 0u;
        Rec.Reserved = SegSel;
        Rec.Imm = EffDisp;
        Records.push_back(Rec);
        if (IsTempSlot(*Dst)) DefinedTempMask |= TempBit(*Dst);
        InvalidateWrittenSlot(*Dst);
        return true;
      };
      if (!LoadOffset.IsInvalid()) {
        uint16_t ScaleLog2 = 0u;
        if (LoadOffsetScale == 1u) ScaleLog2 = 0u;
        else if (LoadOffsetScale == 2u) ScaleLog2 = 1u;
        else if (LoadOffsetScale == 4u) ScaleLog2 = 2u;
        else if (LoadOffsetScale == 8u) ScaleLog2 = 3u;
        else return Reject(Input.EntryRIP, "scaled_mem_offset_unsupported", OpName);
        const auto OffC = TryResolveInlineConst(IR, LoadOffset, Input.EntryRIP);
        if (OffC) {
          if (!TryEmitTlsLoad(*Base, (*OffC) << ScaleLog2)) {
            if (auto E = Emit(Cir3Op::Load, *W, *Dst, *Base, 0u, kCir3FlagImmMode, (*OffC) << ScaleLog2); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), OpName);
            }
          }
        } else {
          const auto Idx = TryResolveRegSlot(IR, LoadOffset);
          if (!Idx) return Reject(Input.EntryRIP, "dynamic_mem_offset_unsupported", OpName);
          if (!UseTemp(*Base)) return Reject(Input.EntryRIP, "undef_temp_base", OpName);
          if (!UseTemp(*Idx)) return Reject(Input.EntryRIP, "undef_temp_src2", OpName);
          if (Records.size() >= kCir3MaxRecords) return Reject(Input.EntryRIP, "record_count_overflow", OpName);
          if (AllowMultiBlock) B.HasLoadOrRet = true;
          Cir3Record Rec;
          Rec.Op = static_cast<uint8_t>(Cir3Op::LoadScaled);
          Rec.Width = *W;
          Rec.Dst = *Dst;
          Rec.Src = *Base;
          Rec.Src2 = *Idx;
          Rec.FlagsMode = 0u;
          Rec.Reserved = ScaleLog2;
          Rec.Imm = 0u;
          Records.push_back(Rec);
          if (IsTempSlot(*Dst)) DefinedTempMask |= TempBit(*Dst);
          InvalidateWrittenSlot(*Dst);
        }
      } else {
        if (!TryEmitTlsLoad(*Base, 0u)) {
          if (auto E = Emit(Cir3Op::Load, *W, *Dst, *Base, 0u, 0u, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), OpName);
          }
        }
      }
      LastLoadRecIdx = Records.size() - 1u;
      LastLoadDstSlot = *Dst;
      break;
    }

    case FEXCore::IR::IROps::OP_STOREMEM:
    case FEXCore::IR::IROps::OP_STOREMEMTSO: {
      FEXCore::IR::RegClass SClass = FEXCore::IR::RegClass::Invalid;
      FEXCore::IR::OrderedNodeWrapper SAddr, SValue, SOffset;
      uint8_t SOffsetScale = 0u;
      const char* SName = (IROp->Op == FEXCore::IR::IROps::OP_STOREMEM) ? "StoreMem" : "StoreMemTSO";
      if (IROp->Op == FEXCore::IR::IROps::OP_STOREMEM) {
        const auto* S = IR.GetOp<FEXCore::IR::IROp_StoreMem>(CN);
        SClass = S->Class; SAddr = S->Addr; SValue = S->Value; SOffset = S->Offset; SOffsetScale = S->OffsetScale;
      } else {
        const auto* S = IR.GetOp<FEXCore::IR::IROp_StoreMemTSO>(CN);
        SClass = S->Class; SAddr = S->Addr; SValue = S->Value; SOffset = S->Offset; SOffsetScale = S->OffsetScale;
      }
      if (SClass == FEXCore::IR::RegClass::FPR) {
        // H1 W399 + H3 W419: lower 1/2/4/8/16B FPR stores (incl. scaled/dynamic offsets) via VecStore(44u).
        const uint8_t VW = (IROp->Size == FEXCore::IR::OpSize::i128Bit) ? uint8_t{16u}
                         : (IROp->Size == FEXCore::IR::OpSize::i64Bit)  ? uint8_t{8u}
                         : (IROp->Size == FEXCore::IR::OpSize::i32Bit)  ? uint8_t{4u}
                         : (IROp->Size == FEXCore::IR::OpSize::i16Bit)  ? uint8_t{2u}
                         : (IROp->Size == FEXCore::IR::OpSize::i8Bit)   ? uint8_t{1u} : uint8_t{0u};
        const auto XmmSrc = FprSlotForReg(IR, SValue);
        const auto Base = TryResolveRegSlot(IR, SAddr);
        if (VW == 0u || !XmmSrc || !Base) return Reject(Input.EntryRIP, "non_gpr_mem_store", SName);
        if (!SOffset.IsInvalid()) {
          uint64_t ScaleLog2 = 0u;
          if (SOffsetScale == 1u) ScaleLog2 = 0u;
          else if (SOffsetScale == 2u) ScaleLog2 = 1u;
          else if (SOffsetScale == 4u) ScaleLog2 = 2u;
          else if (SOffsetScale == 8u) ScaleLog2 = 3u;
          else return Reject(Input.EntryRIP, "scaled_mem_offset_unsupported", SName);
          const auto OffC = TryResolveInlineConst(IR, SOffset, Input.EntryRIP);
          if (OffC) {
            if (auto E = Emit(Cir3Op::VecStore, VW, 0u, *Base, *XmmSrc, kCir3FlagImmMode, (*OffC) << ScaleLog2); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), SName);
            }
          } else {
            const auto Idx = TryResolveRegSlot(IR, SOffset);
            if (!Idx) return Reject(Input.EntryRIP, "dynamic_mem_offset_unsupported", SName);
            uint8_t OffSlot = *Idx;
            if (ScaleLog2 != 0u) {
              if (auto E = Emit(Cir3Op::Shl, 8u, kCir3ScratchSlotB, *Idx, 0u, kCir3FlagImmMode, ScaleLog2); !E.empty()) {
                return Reject(Input.EntryRIP, std::move(E), SName);
              }
              OffSlot = kCir3ScratchSlotB;
            }
            if (auto E = Emit(Cir3Op::Add, 8u, kCir3ScratchSlotA, *Base, OffSlot, 0u, 0u); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), SName);
            }
            if (auto E = Emit(Cir3Op::VecStore, VW, 0u, kCir3ScratchSlotA, *XmmSrc, 0u, 0u); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), SName);
            }
          }
        } else {
          if (auto E = Emit(Cir3Op::VecStore, VW, 0u, *Base, *XmmSrc, 0u, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), SName);
          }
        }
        break;
      }
      if (SClass != FEXCore::IR::RegClass::GPR) {
        return Reject(Input.EntryRIP, "non_gpr_mem_store", SName);
      }
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Base = TryResolveRegSlot(IR, SAddr);
      if (!W || !Base) return Reject(Input.EntryRIP, "unsupported_store_operand", SName);
      std::optional<uint8_t> Val = TryResolveRegSlot(IR, SValue);
      if (!Val) {
        const auto ImmVal = TryResolveInlineConst(IR, SValue, Input.EntryRIP);
        if (!ImmVal) return Reject(Input.EntryRIP, "unsupported_store_operand", SName);
        const uint8_t CW = (*W == 8u) ? uint8_t{8u} : uint8_t{4u};
        if (auto E = Emit(Cir3Op::Const, CW, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, (*ImmVal) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), SName);
        }
        Val = kCir3ScratchSlotB;
      }
      if (!SOffset.IsInvalid()) {
        uint16_t ScaleLog2 = 0u;
        if (SOffsetScale == 1u) ScaleLog2 = 0u;
        else if (SOffsetScale == 2u) ScaleLog2 = 1u;
        else if (SOffsetScale == 4u) ScaleLog2 = 2u;
        else if (SOffsetScale == 8u) ScaleLog2 = 3u;
        else return Reject(Input.EntryRIP, "scaled_mem_offset_unsupported", SName);
        const auto OffC = TryResolveInlineConst(IR, SOffset, Input.EntryRIP);
        if (OffC) {
          if (auto E = Emit(Cir3Op::Store, *W, 0u, *Base, *Val, kCir3FlagImmMode, (*OffC) << ScaleLog2); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), SName);
          }
        } else {
          const auto Idx = TryResolveRegSlot(IR, SOffset);
          if (!Idx) return Reject(Input.EntryRIP, "dynamic_mem_offset_unsupported", SName);
          if (!UseTemp(*Base)) return Reject(Input.EntryRIP, "undef_temp_base", SName);
          if (!UseTemp(*Idx)) return Reject(Input.EntryRIP, "undef_temp_src2", SName);
          if (!UseTemp(*Val)) return Reject(Input.EntryRIP, "undef_temp_src", SName);
          if (TotalStores >= kCir3MaxStores) return Reject(Input.EntryRIP, "multiple_stores_unsupported", SName);
          if (Records.size() >= kCir3MaxRecords) return Reject(Input.EntryRIP, "record_count_overflow", SName);
          Cir3Record Rec;
          Rec.Op = static_cast<uint8_t>(Cir3Op::StoreScaled);
          Rec.Width = *W;
          Rec.Dst = *Val;
          Rec.Src = *Base;
          Rec.Src2 = *Idx;
          Rec.FlagsMode = 0u;
          Rec.Reserved = ScaleLog2;
          Rec.Imm = 0u;
          Records.push_back(Rec);
          SawStore = true;
          ++TotalStores;
        }
      } else {
        if (auto E = Emit(Cir3Op::Store, *W, 0u, *Base, *Val, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), SName);
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_LOADMEMPAIR: {
      // H1 W395: lower GPR OP_LOADMEMPAIR(Class, Size=4|8, Addr, i32 Offset) -> two Cir3Op::Load
      // records (zero new wire ops). Sign-extend schema u32 Offset as int32_t per MemoryPairOps.cpp:144,
      // and snapshot Base into kCir3ScratchSlotA when Dst1 == Base so the second load sees original Base.
      const auto* P = IR.GetOp<FEXCore::IR::IROp_LoadMemPair>(CN);
      if (P->Class == FEXCore::IR::RegClass::FPR) {
        // H1 W399 / C1 W245@b68f1782: lower 8/16B FPRFixed LoadMemPair via two VecLoad=43u.
        const uint8_t VW = (IROp->Size == FEXCore::IR::OpSize::i128Bit) ? uint8_t{16u}
                         : (IROp->Size == FEXCore::IR::OpSize::i64Bit)  ? uint8_t{8u} : uint8_t{0u};
        const auto Xmm1 = FprSlotForReg(IR, P->OutValue1);
        const auto Xmm2 = FprSlotForReg(IR, P->OutValue2);
        const auto Base = TryResolveRegSlot(IR, P->Addr);
        if (VW == 0u || !Xmm1 || !Xmm2 || !Base) {
          return Reject(Input.EntryRIP, "non_gpr_mem_load", "LoadMemPair");
        }
        const int64_t SignedOff = static_cast<int64_t>(static_cast<int32_t>(P->Offset));
        const uint64_t Off1 = static_cast<uint64_t>(SignedOff);
        const uint64_t Off2 = static_cast<uint64_t>(SignedOff + static_cast<int64_t>(VW));
        if (auto E = Emit(Cir3Op::VecLoad, VW, *Xmm1, *Base, 0u, kCir3FlagImmMode, Off1); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "LoadMemPair");
        }
        if (auto E = Emit(Cir3Op::VecLoad, VW, *Xmm2, *Base, 0u, kCir3FlagImmMode, Off2); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "LoadMemPair");
        }
        break;
      }
      if (P->Class != FEXCore::IR::RegClass::GPR) {
        return Reject(Input.EntryRIP, "non_gpr_mem_load", "LoadMemPair");
      }
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst1 = TryResolveRegSlot(IR, P->OutValue1);
      const auto Dst2 = TryResolveRegSlot(IR, P->OutValue2);
      const auto Base = TryResolveRegSlot(IR, P->Addr);
      if (!W || !Dst1 || !Dst2 || !Base) {
        return Reject(Input.EntryRIP, "unsupported_load_operand", "LoadMemPair");
      }
      uint8_t BaseReg = *Base;
      if (*Dst1 == BaseReg) {
        if (auto E = Emit(Cir3Op::Copy, 8u, kCir3ScratchSlotA, BaseReg, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "LoadMemPair");
        }
        BaseReg = kCir3ScratchSlotA;
      }
      const int64_t SignedOff = static_cast<int64_t>(static_cast<int32_t>(P->Offset));
      const uint64_t Off1 = static_cast<uint64_t>(SignedOff);
      const uint64_t Off2 = static_cast<uint64_t>(SignedOff + static_cast<int64_t>(*W));
      if (auto E = Emit(Cir3Op::Load, *W, *Dst1, BaseReg, 0u, kCir3FlagImmMode, Off1); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "LoadMemPair");
      }
      if (auto E = Emit(Cir3Op::Load, *W, *Dst2, BaseReg, 0u, kCir3FlagImmMode, Off2); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "LoadMemPair");
      }
      LastLoadRecIdx = Records.size() - 1u;
      LastLoadDstSlot = *Dst2;
      break;
    }

    case FEXCore::IR::IROps::OP_STOREMEMPAIR: {
      // H1 W395: lower GPR OP_STOREMEMPAIR(Class, Size=4|8, Value1, Value2, Addr, i32 Offset) ->
      // two Cir3Op::Store records (zero new wire ops, kCir3MaxStores=16 enforced inside Emit).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_StoreMemPair>(CN);
      if (P->Class == FEXCore::IR::RegClass::FPR) {
        // H1 W399 / C1 W245@b68f1782: lower 8/16B FPRFixed StoreMemPair via two VecStore=44u.
        const uint8_t VW = (IROp->Size == FEXCore::IR::OpSize::i128Bit) ? uint8_t{16u}
                         : (IROp->Size == FEXCore::IR::OpSize::i64Bit)  ? uint8_t{8u} : uint8_t{0u};
        const auto Xmm1 = FprSlotForReg(IR, P->Value1);
        const auto Xmm2 = FprSlotForReg(IR, P->Value2);
        const auto Base = TryResolveRegSlot(IR, P->Addr);
        if (VW == 0u || !Xmm1 || !Xmm2 || !Base) {
          return Reject(Input.EntryRIP, "non_gpr_mem_store", "StoreMemPair");
        }
        const int64_t SignedOff = static_cast<int64_t>(static_cast<int32_t>(P->Offset));
        const uint64_t Off1 = static_cast<uint64_t>(SignedOff);
        const uint64_t Off2 = static_cast<uint64_t>(SignedOff + static_cast<int64_t>(VW));
        if (auto E = Emit(Cir3Op::VecStore, VW, 0u, *Base, *Xmm1, kCir3FlagImmMode, Off1); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "StoreMemPair");
        }
        if (auto E = Emit(Cir3Op::VecStore, VW, 0u, *Base, *Xmm2, kCir3FlagImmMode, Off2); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "StoreMemPair");
        }
        break;
      }
      if (P->Class != FEXCore::IR::RegClass::GPR) {
        return Reject(Input.EntryRIP, "non_gpr_mem_store", "StoreMemPair");
      }
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Base = TryResolveRegSlot(IR, P->Addr);
      if (!W || !Base) {
        return Reject(Input.EntryRIP, "unsupported_store_operand", "StoreMemPair");
      }
      const uint8_t CW = (*W == 8u) ? uint8_t{8u} : uint8_t{4u};
      std::optional<uint8_t> Val1 = TryResolveRegSlot(IR, P->Value1);
      if (!Val1) {
        const auto Imm1 = TryResolveInlineConst(IR, P->Value1, Input.EntryRIP);
        if (!Imm1) return Reject(Input.EntryRIP, "unsupported_store_operand", "StoreMemPair");
        if (auto E = Emit(Cir3Op::Const, CW, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*Imm1) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "StoreMemPair");
        }
        Val1 = kCir3ScratchSlotA;
      }
      std::optional<uint8_t> Val2 = TryResolveRegSlot(IR, P->Value2);
      if (!Val2) {
        const auto Imm2 = TryResolveInlineConst(IR, P->Value2, Input.EntryRIP);
        if (!Imm2) return Reject(Input.EntryRIP, "unsupported_store_operand", "StoreMemPair");
        if (auto E = Emit(Cir3Op::Const, CW, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, (*Imm2) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "StoreMemPair");
        }
        Val2 = kCir3ScratchSlotB;
      }
      const int64_t SignedOff = static_cast<int64_t>(static_cast<int32_t>(P->Offset));
      const uint64_t Off1 = static_cast<uint64_t>(SignedOff);
      const uint64_t Off2 = static_cast<uint64_t>(SignedOff + static_cast<int64_t>(*W));
      if (auto E = Emit(Cir3Op::Store, *W, 0u, *Base, *Val1, kCir3FlagImmMode, Off1); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "StoreMemPair");
      }
      if (auto E = Emit(Cir3Op::Store, *W, 0u, *Base, *Val2, kCir3FlagImmMode, Off2); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "StoreMemPair");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_PUSH: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Push>(CN);
      if (P->ValueSize != FEXCore::IR::OpSize::i64Bit || IROp->Size != FEXCore::IR::OpSize::i64Bit) {
        return Reject(Input.EntryRIP, "unsupported_push_width", "Push");
      }
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Addr = TryResolveRegSlot(IR, P->Addr);
      if (!Dst || !Addr) {
        return Reject(Input.EntryRIP, "unsupported_push_shape", "Push");
      }
      // H1 W382: support inline-const Push values (push imm) and temp/non-rsp Dst/Addr shapes.
      std::optional<uint8_t> Val = TryResolveRegSlot(IR, P->Value);
      bool ValIsConst = false;
      if (!Val) {
        const auto CVal = TryResolveInlineConst(IR, P->Value, Input.EntryRIP);
        if (!CVal) return Reject(Input.EntryRIP, "unsupported_push_shape", "Push");
        if (auto E = Emit(Cir3Op::Const, 8u, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, *CVal); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Push");
        }
        Val = kCir3ScratchSlotA;
        ValIsConst = true;
      }
      // Emit STORE [addr - 8], val followed by dst = addr - 8 (keeps old addr for `push rsp`!).
      const size_t StoreIdx = Records.size();
      if (auto E = Emit(Cir3Op::Store, 8u, 0u, *Addr, *Val, kCir3FlagImmMode, static_cast<uint64_t>(-8LL)); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Push");
      }
      const size_t SubIdx = Records.size();
      if (auto E = Emit(Cir3Op::Sub, 8u, *Dst, *Addr, 0u, kCir3FlagImmMode, 8ULL); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Push");
      }
      if (!ValIsConst && *Dst == kGuestRspSlot && *Addr == kGuestRspSlot) {
        const bool IsRetAddr = LastEpOffsetDef.has_value() && LastEpOffsetDef->first == *Val;
        LastPush = PendingPushInfo{*Val, IsRetAddr, IsRetAddr ? LastEpOffsetDef->second : 0u, StoreIdx, SubIdx};
      } else {
        LastPush.reset();
      }
      break;
    }

    case FEXCore::IR::IROps::OP_PUSHTWO: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_PushTwo>(CN);
      if (P->ValueSize != FEXCore::IR::OpSize::i64Bit) {
        return Reject(Input.EntryRIP, "unsupported_pushtwo_width", "PushTwo");
      }
      // PushTwo is fused post-RA and has no destination; Addr is modified in place.
      const auto Addr = TryResolveRegSlot(IR, P->Addr);
      const auto V1 = TryResolveRegSlot(IR, P->Value1);
      const auto V2 = TryResolveRegSlot(IR, P->Value2);
      if (!Addr || !V1 || !V2 || *Addr != kGuestRspSlot) {
        return Reject(Input.EntryRIP, "unsupported_pushtwo_shape", "PushTwo");
      }
      // Match stp pre [rsp, -16], V1, V2: [old_rsp - 8] = V2, [old_rsp - 16] = V1, rsp = old_rsp - 16.
      if (auto E = Emit(Cir3Op::Store, 8u, 0u, *Addr, *V2, kCir3FlagImmMode, static_cast<uint64_t>(-8LL)); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "PushTwo");
      }
      if (auto E = Emit(Cir3Op::Store, 8u, 0u, *Addr, *V1, kCir3FlagImmMode, static_cast<uint64_t>(-16LL)); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "PushTwo");
      }
      if (auto E = Emit(Cir3Op::Sub, 8u, kGuestRspSlot, *Addr, 0u, kCir3FlagImmMode, 16ULL); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "PushTwo");
      }
      LastPush.reset();
      break;
    }

    case FEXCore::IR::IROps::OP_POP: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Pop>(CN);
      if (P->Size != FEXCore::IR::OpSize::i64Bit) {
        return Reject(Input.EntryRIP, "unsupported_pop_width", "Pop");
      }
      const auto Addr = TryResolveRegSlot(IR, P->InoutAddr);
      const auto Out = TryResolveRegSlot(IR, P->OutValue);
      if (!Addr || !Out || *Addr != kGuestRspSlot) {
        return Reject(Input.EntryRIP, "unsupported_pop_shape", "Pop");
      }
      const size_t LoadIdx = Records.size();
      if (auto E = Emit(Cir3Op::Load, 8u, *Out, *Addr, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Pop");
      }
      const size_t AddIdx = Records.size();
      if (*Out != kGuestRspSlot) {
        if (auto E = Emit(Cir3Op::Add, 8u, kGuestRspSlot, *Addr, 0u, kCir3FlagImmMode, 8ULL); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Pop");
        }
        LastPop = PendingPopInfo{*Out, LoadIdx, AddIdx};
      } else {
        LastPop.reset();
      }
      break;
    }

    case FEXCore::IR::IROps::OP_POPTWO: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_PopTwo>(CN);
      const uint8_t PW = (P->Size == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u}
                       : (P->Size == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : uint8_t{0u};
      if (PW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_poptwo_width", "PopTwo");
      }
      const auto Addr = TryResolveRegSlot(IR, P->InoutAddr);
      const auto Out1 = TryResolveRegSlot(IR, P->OutValue1);
      const auto Out2 = TryResolveRegSlot(IR, P->OutValue2);
      if (!Addr || !Out1 || !Out2 || *Addr != kGuestRspSlot || *Out1 == kGuestRspSlot || *Out2 == kGuestRspSlot) {
        return Reject(Input.EntryRIP, "unsupported_poptwo_shape", "PopTwo");
      }
      // Match MemoryOps.cpp:1621 DEF_OP(PopTwo) ldp post Out1, Out2, [rsp, +2*PW].
      // Emit both loads even when Out1 == Out2 so a fault on [old_rsp] still fires.
      const size_t LoadIdx = Records.size();
      if (auto E = Emit(Cir3Op::Load, PW, *Out1, *Addr, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "PopTwo");
      }
      if (auto E = Emit(Cir3Op::Load, PW, *Out2, *Addr, 0u, kCir3FlagImmMode, static_cast<uint64_t>(PW)); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "PopTwo");
      }
      const size_t AddIdx = Records.size();
      if (auto E = Emit(Cir3Op::Add, 8u, kGuestRspSlot, *Addr, 0u, kCir3FlagImmMode, static_cast<uint64_t>(PW) * 2u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "PopTwo");
      }
      if (PW == 8u && *Out1 != *Out2) {
        LastPop = PendingPopInfo{*Out2, LoadIdx, AddIdx, true, *Out1};
      } else {
        LastPop.reset();
      }
      break;
    }

    case FEXCore::IR::IROps::OP_SBFE: {
      const auto* Sb = IR.GetOp<FEXCore::IR::IROp_Sbfe>(CN);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = TryResolveRegSlot(IR, Sb->Src);
      if (IROp->Size == FEXCore::IR::OpSize::i64Bit && Sb->lsb == 0u &&
          (Sb->Width == 8u || Sb->Width == 16u || Sb->Width == 32u) &&
          Dst && Src && LastLoadRecIdx.has_value() && LastLoadDstSlot.has_value() &&
          *LastLoadRecIdx + 1u == Records.size() &&
          *Src == *LastLoadDstSlot &&
          (Records[*LastLoadRecIdx].Op == static_cast<uint8_t>(Cir3Op::Load) ||
           Records[*LastLoadRecIdx].Op == static_cast<uint8_t>(Cir3Op::LoadScaled) ||
           Records[*LastLoadRecIdx].Op == static_cast<uint8_t>(Cir3Op::LoadTls)) &&
          (Records[*LastLoadRecIdx].FlagsMode & kCir3FlagSignExtend) == 0u &&
          Records[*LastLoadRecIdx].Width * 8u == Sb->Width) {
        // Fold sign-extension directly onto the preceding LOAD record.
        auto& LRec = Records[*LastLoadRecIdx];
        LRec.FlagsMode |= kCir3FlagSignExtend;
        LRec.Dst = *Dst;
        if (IsTempSlot(*Dst)) DefinedTempMask |= TempBit(*Dst);
        InvalidateWrittenSlot(*Dst);
        if (*Dst < 64u) {
          SlotSbfeLowWidth[*Dst] = (Sb->Width == 8u || Sb->Width == 16u) ? static_cast<uint8_t>(Sb->Width) : 0u;
        }
        LastLoadRecIdx.reset(); LastLoadDstSlot.reset();
        break;
      }
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W || !Dst || !Src) return Reject(Input.EntryRIP, "unsupported_sbfe", "Sbfe");
      if (static_cast<uint32_t>(Sb->Width) + static_cast<uint32_t>(Sb->lsb) > static_cast<uint32_t>(*W) * 8u) {
        return Reject(Input.EntryRIP, "unsupported_sbfe_range", "Sbfe");
      }
      const uint64_t Imm = static_cast<uint64_t>(Sb->Width) | (static_cast<uint64_t>(Sb->lsb) << 8);
      if (auto E = Emit(Cir3Op::Bfe, *W, *Dst, *Src, 0u,
                        static_cast<uint8_t>(kCir3FlagImmMode | kCir3FlagSignExtend), Imm); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Sbfe");
      }
      // H1 W380: FEX CQOOp/CDQOp (OpcodeDispatcher.cpp:1280-1285) emits
      // OP_SBFE(Width=1, lsb=wbits-1, Src=rax) for both 32-bit cdq and 64-bit cqo.
      if (Sb->Width == 1u && Sb->lsb == static_cast<uint32_t>(*W) * 8u - 1u &&
          *Dst < 64u && *Src != *Dst) {
        SlotHasSignExt[*Dst] = true;
        SlotSignExtSrc[*Dst] = {*Src, *W};
      }
      if (Sb->lsb == 0u && (Sb->Width == 8u || Sb->Width == 16u) && *Dst < 64u) {
        SlotSbfeLowWidth[*Dst] = static_cast<uint8_t>(Sb->Width);
      }
      if (LastLoadDstSlot.has_value() && (*Dst == *LastLoadDstSlot || *Src == *LastLoadDstSlot)) {
        LastLoadRecIdx.reset(); LastLoadDstSlot.reset();
      }
      break;
    }

    case FEXCore::IR::IROps::OP_BFE: {
      const auto* Bfe = IR.GetOp<FEXCore::IR::IROp_Bfe>(CN);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = TryResolveRegSlot(IR, Bfe->Src);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "unsupported_bfe_operand", "Bfe");
      if (IROp->Size == FEXCore::IR::OpSize::i64Bit && Bfe->lsb == 0u && Bfe->Width == 32u) {
        if (auto E = Emit(Cir3Op::Copy, 4u, *Dst, *Src, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Bfe");
        }
        break;
      }
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_bfe", "Bfe");
      if (static_cast<uint32_t>(Bfe->Width) + static_cast<uint32_t>(Bfe->lsb) > static_cast<uint32_t>(*W) * 8u) {
        return Reject(Input.EntryRIP, "unsupported_bfe_range", "Bfe");
      }
      const uint64_t Imm = static_cast<uint64_t>(Bfe->Width) | (static_cast<uint64_t>(Bfe->lsb) << 8);
      if (auto E = Emit(Cir3Op::Bfe, *W, *Dst, *Src, 0u, kCir3FlagImmMode, Imm); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Bfe");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_BFI: {
      const auto* Bfi = IR.GetOp<FEXCore::IR::IROp_Bfi>(CN);
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto SrcDst = TryResolveRegSlot(IR, Bfi->Dest);
      const auto Src = TryResolveRegSlot(IR, Bfi->Src);
      if (!W || !Dst || !SrcDst || !Src) return Reject(Input.EntryRIP, "unsupported_bfi_operand", "Bfi");
      const uint32_t MaxBits = static_cast<uint32_t>(*W) * 8u;
      if (static_cast<uint32_t>(Bfi->Width) + static_cast<uint32_t>(Bfi->lsb) > MaxBits) {
        return Reject(Input.EntryRIP, "unsupported_bfi_range", "Bfi");
      }
      const uint64_t Imm = static_cast<uint64_t>(Bfi->Width) | (static_cast<uint64_t>(Bfi->lsb) << 8);
      if (auto E = Emit(Cir3Op::Bfi, *W, *Dst, *SrcDst, *Src, kCir3FlagImmMode, Imm); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Bfi");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_BFXIL: {
      // H3 W407: exact match to ALUOps.cpp:1969-2030 using existing Cir3Op::Bfe + Bfi
      // (zero new wire opcodes; zero flags clobbered; w=1|2|4|8).
      const auto* Bfxil = IR.GetOp<FEXCore::IR::IROp_Bfxil>(CN);
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!W || !Dst) return Reject(Input.EntryRIP, "unsupported_bfxil_operand", "Bfxil");
      const uint32_t MaxBits = static_cast<uint32_t>(*W) * 8u;
      if (static_cast<uint32_t>(Bfxil->Width) + static_cast<uint32_t>(Bfxil->lsb) > MaxBits) {
        return Reject(Input.EntryRIP, "unsupported_bfxil_range", "Bfxil");
      }
      const uint8_t CW = (*W < 4u) ? uint8_t{4u} : *W;
      auto DestSlot = TryResolveRegSlot(IR, Bfxil->Dest);
      if (!DestSlot) {
        const auto CD = TryResolveInlineConst(IR, Bfxil->Dest, Input.EntryRIP);
        if (!CD) return Reject(Input.EntryRIP, "unsupported_bfxil_dest", "Bfxil");
        if (auto E = Emit(Cir3Op::Const, CW, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, (*CD) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Bfxil");
        }
        DestSlot = kCir3ScratchSlotB;
      }
      if (Bfxil->Width == 0u) {
        if (auto E = Emit(Cir3Op::Bfi, *W, *Dst, *DestSlot, *DestSlot, kCir3FlagImmMode, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Bfxil");
        }
        break;
      }
      auto SrcSlot = TryResolveRegSlot(IR, Bfxil->Src);
      if (!SrcSlot) {
        const auto CS = TryResolveInlineConst(IR, Bfxil->Src, Input.EntryRIP);
        if (!CS) return Reject(Input.EntryRIP, "unsupported_bfxil_src", "Bfxil");
        if (auto E = Emit(Cir3Op::Const, CW, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*CS) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Bfxil");
        }
        SrcSlot = kCir3ScratchSlotA;
      }
      if (Bfxil->Width == MaxBits && Bfxil->lsb == 0u) {
        if (auto E = Emit(Cir3Op::Bfi, *W, *Dst, *DestSlot, *SrcSlot, kCir3FlagImmMode, Bfxil->Width); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Bfxil");
        }
        break;
      }
      const uint64_t ExtImm = static_cast<uint64_t>(Bfxil->Width) | (static_cast<uint64_t>(Bfxil->lsb) << 8);
      if (auto E = Emit(Cir3Op::Bfe, *W, kCir3ScratchSlotA, *SrcSlot, 0u, kCir3FlagImmMode, ExtImm); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Bfxil");
      }
      if (auto E = Emit(Cir3Op::Bfi, *W, *Dst, *DestSlot, kCir3ScratchSlotA, kCir3FlagImmMode, Bfxil->Width); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Bfxil");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_NZCVSELECT: {
      const auto* Sel = IR.GetOp<FEXCore::IR::IROp_NZCVSelect>(CN);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Jcc = MapCondClassToX86Jcc(Sel->Cond);
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) {
        // H1 W362 / C1 W204 (#4752): narrow width=1|2 NZCVSelect uses SelectCc=27u
        // (src=false_val, src2/imm=true_val, fm=(cc<<4)|imm_mode).
        uint8_t NW = 0u;
        if (IROp->Size == FEXCore::IR::OpSize::i8Bit) NW = 1u;
        else if (IROp->Size == FEXCore::IR::OpSize::i16Bit) NW = 2u;
        if (NW == 0u || !Dst || !Jcc) return Reject(Input.EntryRIP, "unsupported_nzcvselect", "NZCVSelect");
        std::optional<uint8_t> FalseSlot = TryResolveRegSlot(IR, Sel->FalseVal);
        if (!FalseSlot) {
          const auto C = TryResolveInlineConst(IR, Sel->FalseVal, Input.EntryRIP);
          if (!C || !Emit(Cir3Op::Const, 4u, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask(NW)).empty()) {
            return Reject(Input.EntryRIP, "unsupported_nzcvselect_operand", "NZCVSelect");
          }
          FalseSlot = kCir3ScratchSlotB;
        }
        if (const auto TrueImm = TryResolveInlineConst(IR, Sel->TrueVal, Input.EntryRIP)) {
          const uint8_t Fm = static_cast<uint8_t>(((*Jcc) << 4) | kCir3FlagImmMode);
          if (auto E = Emit(Cir3Op::SelectCc, NW, *Dst, *FalseSlot, 0u, Fm, (*TrueImm) & WidthMask(NW)); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "NZCVSelect");
          }
        } else {
          const auto TrueSlot = TryResolveRegSlot(IR, Sel->TrueVal);
          if (!TrueSlot) return Reject(Input.EntryRIP, "unsupported_nzcvselect_operand", "NZCVSelect");
          const uint8_t Fm = static_cast<uint8_t>((*Jcc) << 4);
          if (auto E = Emit(Cir3Op::SelectCc, NW, *Dst, *FalseSlot, *TrueSlot, Fm, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "NZCVSelect");
          }
        }
        break;
      }
      if (!Dst || !Jcc) return Reject(Input.EntryRIP, "unsupported_nzcvselect", "NZCVSelect");
      std::optional<uint8_t> TrueSlot = TryResolveRegSlot(IR, Sel->TrueVal);
      if (!TrueSlot) {
        const auto C = TryResolveInlineConst(IR, Sel->TrueVal, Input.EntryRIP);
        if (!C || !Emit(Cir3Op::Const, *W, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask(*W)).empty()) {
          return Reject(Input.EntryRIP, "unsupported_nzcvselect_operand", "NZCVSelect");
        }
        TrueSlot = kCir3ScratchSlotB;
      }
      if (const auto FalseImm = TryResolveInlineConst(IR, Sel->FalseVal, Input.EntryRIP)) {
        const uint8_t Fm = static_cast<uint8_t>(((*Jcc) << 1) | kCir3FlagImmMode);
        if (auto E = Emit(Cir3Op::Select, *W, *Dst, *TrueSlot, 0u, Fm, (*FalseImm) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "NZCVSelect");
        }
      } else {
        const auto FalseSlot = TryResolveRegSlot(IR, Sel->FalseVal);
        if (!FalseSlot) return Reject(Input.EntryRIP, "unsupported_nzcvselect_operand", "NZCVSelect");
        const uint8_t Fm = static_cast<uint8_t>((*Jcc) << 1);
        if (auto E = Emit(Cir3Op::Select, *W, *Dst, *TrueSlot, *FalseSlot, Fm, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "NZCVSelect");
        }
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      LastFlagWasAddOrAnd = false;
      LastFlagWasNarrowSubNZCV = false;
      LastFlagWasNarrowTestNZ = false;
      break;
    }

    case FEXCore::IR::IROps::OP_NZCVSELECTINCREMENT: {
      // Exact IR.json spec: Dest = Cond ? TrueVal : (FalseVal + 1), ResultSize=32|64.
      const auto* Sel = IR.GetOp<FEXCore::IR::IROp_NZCVSelectIncrement>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Jcc = MapCondClassToX86Jcc(Sel->Cond);
      if (!W || !Dst || !Jcc) return Reject(Input.EntryRIP, "unsupported_nzcvselectinc", "NZCVSelectIncrement");
      std::optional<uint8_t> TrueSlot = TryResolveRegSlot(IR, Sel->TrueVal);
      if (!TrueSlot) {
        const auto C = TryResolveInlineConst(IR, Sel->TrueVal, Input.EntryRIP);
        if (!C || !Emit(Cir3Op::Const, *W, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask(*W)).empty()) {
          return Reject(Input.EntryRIP, "unsupported_nzcvselectinc_operand", "NZCVSelectIncrement");
        }
        TrueSlot = kCir3ScratchSlotA;
      }
      if (const auto FalseImm = TryResolveInlineConst(IR, Sel->FalseVal, Input.EntryRIP)) {
        const uint8_t Fm = static_cast<uint8_t>(((*Jcc) << 1) | kCir3FlagImmMode);
        if (auto E = Emit(Cir3Op::Select, *W, *Dst, *TrueSlot, 0u, Fm, ((*FalseImm) + 1ULL) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "NZCVSelectIncrement");
        }
      } else {
        const auto FalseSlot = TryResolveRegSlot(IR, Sel->FalseVal);
        if (!FalseSlot) return Reject(Input.EntryRIP, "unsupported_nzcvselectinc_operand", "NZCVSelectIncrement");
        if (auto E = Emit(Cir3Op::Add, *W, kCir3ScratchSlotB, *FalseSlot, 0u, kCir3FlagImmMode, 1ULL); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "NZCVSelectIncrement");
        }
        const uint8_t Fm = static_cast<uint8_t>((*Jcc) << 1);
        if (auto E = Emit(Cir3Op::Select, *W, *Dst, *TrueSlot, kCir3ScratchSlotB, Fm, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "NZCVSelectIncrement");
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_SELECT: {
      // Exact IR.json spec: Dest = Cmp1 <Cond> Cmp2 ? TrueVal : FalseVal (ImplicitFlagClobber=true).
      const auto* Sel = IR.GetOp<FEXCore::IR::IROp_Select>(CN);
      const auto W = MemSizeToWidth(IROp->Size);
      const auto CW = MemSizeToWidth(Sel->CompareSize);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Jcc = MapCondClassToX86Jcc(Sel->Cond);
      if (!W || !CW || !Dst || !Jcc) return Reject(Input.EntryRIP, "unsupported_select", "Select");
      const uint8_t ConstCW = (*CW < 4u) ? uint8_t{4u} : *CW;
      const uint8_t ConstW = (*W < 4u) ? uint8_t{4u} : *W;
      std::optional<uint8_t> Cmp1 = TryResolveRegSlot(IR, Sel->Cmp1);
      if (!Cmp1) {
        const auto C = TryResolveInlineConst(IR, Sel->Cmp1, Input.EntryRIP);
        if (!C || !Emit(Cir3Op::Const, ConstCW, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask(*CW)).empty()) {
          return Reject(Input.EntryRIP, "unsupported_select_cmp", "Select");
        }
        Cmp1 = kCir3ScratchSlotA;
      }
      const uint8_t SubFlags = static_cast<uint8_t>(kCir3FlagWriteNZCV | kCir3FlagDiscardDst);
      if (const auto Cmp2Imm = TryResolveInlineConst(IR, Sel->Cmp2, Input.EntryRIP)) {
        if (auto E = Emit(Cir3Op::Sub, *CW, 0u, *Cmp1, 0u, static_cast<uint8_t>(SubFlags | kCir3FlagImmMode), (*Cmp2Imm) & WidthMask(*CW)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Select");
        }
      } else {
        const auto Cmp2 = TryResolveRegSlot(IR, Sel->Cmp2);
        if (!Cmp2) return Reject(Input.EntryRIP, "unsupported_select_cmp", "Select");
        if (auto E = Emit(Cir3Op::Sub, *CW, 0u, *Cmp1, *Cmp2, SubFlags, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Select");
        }
      }
      if (*W < 4u) {
        // Narrow SelectCc=27u uses src=false_val, src2/imm=true_val, fm=(cc<<4)|imm_mode.
        std::optional<uint8_t> FalseSlot = TryResolveRegSlot(IR, Sel->FalseVal);
        if (!FalseSlot) {
          const auto C = TryResolveInlineConst(IR, Sel->FalseVal, Input.EntryRIP);
          if (!C || !Emit(Cir3Op::Const, ConstW, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask(*W)).empty()) {
            return Reject(Input.EntryRIP, "unsupported_select_operand", "Select");
          }
          FalseSlot = kCir3ScratchSlotB;
        }
        if (const auto TrueImm = TryResolveInlineConst(IR, Sel->TrueVal, Input.EntryRIP)) {
          const uint8_t Fm = static_cast<uint8_t>(((*Jcc) << 4) | kCir3FlagImmMode);
          if (auto E = Emit(Cir3Op::SelectCc, *W, *Dst, *FalseSlot, 0u, Fm, (*TrueImm) & WidthMask(*W)); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "Select");
          }
        } else {
          const auto TrueSlot = TryResolveRegSlot(IR, Sel->TrueVal);
          if (!TrueSlot) return Reject(Input.EntryRIP, "unsupported_select_operand", "Select");
          const uint8_t Fm = static_cast<uint8_t>((*Jcc) << 4);
          if (auto E = Emit(Cir3Op::SelectCc, *W, *Dst, *FalseSlot, *TrueSlot, Fm, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "Select");
          }
        }
      } else {
        std::optional<uint8_t> TrueSlot = TryResolveRegSlot(IR, Sel->TrueVal);
        if (!TrueSlot) {
          const auto C = TryResolveInlineConst(IR, Sel->TrueVal, Input.EntryRIP);
          if (!C || !Emit(Cir3Op::Const, ConstW, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask(*W)).empty()) {
            return Reject(Input.EntryRIP, "unsupported_select_operand", "Select");
          }
          TrueSlot = kCir3ScratchSlotB;
        }
        if (const auto FalseImm = TryResolveInlineConst(IR, Sel->FalseVal, Input.EntryRIP)) {
          const uint8_t Fm = static_cast<uint8_t>(((*Jcc) << 1) | kCir3FlagImmMode);
          if (auto E = Emit(Cir3Op::Select, *W, *Dst, *TrueSlot, 0u, Fm, (*FalseImm) & WidthMask(*W)); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "Select");
          }
        } else {
          const auto FalseSlot = TryResolveRegSlot(IR, Sel->FalseVal);
          if (!FalseSlot) return Reject(Input.EntryRIP, "unsupported_select_operand", "Select");
          const uint8_t Fm = static_cast<uint8_t>((*Jcc) << 1);
          if (auto E = Emit(Cir3Op::Select, *W, *Dst, *TrueSlot, *FalseSlot, Fm, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "Select");
          }
        }
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      LastFlagWasAddOrAnd = false;
      LastFlagWasNarrowSubNZCV = false;
      LastFlagWasNarrowTestNZ = false;
      break;
    }

    case FEXCore::IR::IROps::OP_LOADREGISTER: {
      const auto* Load = IR.GetOp<FEXCore::IR::IROp_LoadRegister>(CN);
      if (Load->Class == FEXCore::IR::RegClass::FPR) {
        // H1 W403: strict FPRFixed 128-bit register load -> elide self-copy or emit VecMov=45u.
        const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
        if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !Dst || Load->Reg >= 16u) {
          return Reject(Input.EntryRIP, "unsupported_loadreg", "LoadRegister");
        }
        const uint8_t Src = static_cast<uint8_t>(Load->Reg);
        if (*Dst != Src) {
          if (auto E = Emit(Cir3Op::VecMov, 16u, *Dst, Src, 0u, 0u, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "LoadRegister");
          }
        }
        break;
      }
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!W || !Dst || Load->Class != FEXCore::IR::RegClass::GPR || Load->Reg >= kGuestGPRCount) {
        return Reject(Input.EntryRIP, "unsupported_loadreg", "LoadRegister");
      }
      const uint8_t Src = static_cast<uint8_t>(Load->Reg);
      if (!(*W == 8u && *Dst == Src)) {
        if (auto E = Emit(Cir3Op::Copy, *W, *Dst, Src, 0u, 0u, 0u); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "LoadRegister");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_STOREREGISTER: {
      const FEXCore::IR::PhysicalRegister DPR(CN);
      const auto* St = IR.GetOp<FEXCore::IR::IROp_StoreRegister>(CN);
      if (DPR.AsRegClass() == FEXCore::IR::RegClass::FPRFixed) {
        // H1 W403: strict FPRFixed 128-bit register writeback -> elide self-copy or emit VecMov=45u.
        const auto Src = FprSlotForReg(IR, St->Value);
        if (IROp->Size != FEXCore::IR::OpSize::i128Bit || DPR.Reg >= 16u || !Src) {
          return Reject(Input.EntryRIP, "unsupported_storereg", "StoreRegister");
        }
        if (static_cast<uint8_t>(DPR.Reg) != *Src) {
          if (auto E = Emit(Cir3Op::VecMov, 16u, static_cast<uint8_t>(DPR.Reg), *Src, 0u, 0u, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "StoreRegister");
          }
        }
        break;
      }
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W || DPR.AsRegClass() != FEXCore::IR::RegClass::GPRFixed || DPR.Reg >= kGuestGPRCount) {
        return Reject(Input.EntryRIP, "unsupported_storereg", "StoreRegister");
      }
      if (const auto C = TryResolveInlineConst(IR, St->Value, Input.EntryRIP)) {
        if (auto E = Emit(Cir3Op::Const, *W, static_cast<uint8_t>(DPR.Reg), 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "StoreRegister");
        }
      } else {
        const auto Src = TryResolveRegSlot(IR, St->Value);
        if (!Src) return Reject(Input.EntryRIP, "unsupported_storereg_src", "StoreRegister");
        const uint8_t EffW = (ShiftDstSlot && *ShiftDstSlot == *Src && ShiftWidth != 0u) ? ShiftWidth : *W;
        if (!(EffW == 8u && DPR.Reg == *Src)) {
          if (auto E = Emit(Cir3Op::Copy, EffW, static_cast<uint8_t>(DPR.Reg), *Src, 0u, 0u, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "StoreRegister");
          }
        }
        ShiftDstSlot.reset(); ShiftWidth = 0u;
      }
      break;
    }

    case FEXCore::IR::IROps::OP_COPY: {
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!W || !Dst) return Reject(Input.EntryRIP, "unsupported_copy", "Copy");
      const auto Src = TryResolveRegSlot(IR, IR.GetOp<FEXCore::IR::IROp_Copy>(CN)->Source);
      if (!Src) return Reject(Input.EntryRIP, "unsupported_copy_src", "Copy");
      const bool SrcZero = (*Src < 64u) && SlotIsZero[*Src];
      const bool SrcSext = (*Src < 64u) && SlotHasSignExt[*Src] &&
                           SlotSignExtSrc[*Src].second == *W;
      const auto SrcSextInfo = SrcSext ? SlotSignExtSrc[*Src] : std::pair<uint8_t, uint8_t>{};
      const uint8_t SrcSbfeLowW = (*Src < 64u && *W >= 4u) ? SlotSbfeLowWidth[*Src] : 0u;
      if (!(*W == 8u && *Dst == *Src)) {
        if (auto E = Emit(Cir3Op::Copy, *W, *Dst, *Src, 0u, 0u, 0u); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "Copy");
      }
      if (*Dst < 64u) {
        SlotIsZero[*Dst] = SrcZero;
        SlotHasSignExt[*Dst] = SrcSext;
        if (SrcSext) SlotSignExtSrc[*Dst] = SrcSextInfo;
        SlotSbfeLowWidth[*Dst] = SrcSbfeLowW;
      }
      break;
    }

    case FEXCore::IR::IROps::OP_ADD:
      if (auto E = EmitBinaryAlu(IR, CN, IROp, Cir3Op::Add, IR.GetOp<FEXCore::IR::IROp_Add>(CN)->Src1, IR.GetOp<FEXCore::IR::IROp_Add>(CN)->Src2, 0u, false); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "Add");
      break;
    case FEXCore::IR::IROps::OP_ADDSHIFT: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_AddShift>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = TryResolveRegSlot(IR, P->Src1);
      const auto Src2 = TryResolveRegSlot(IR, P->Src2);
      if (!W || !Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "unsupported_alu_operand", "AddShift");
      const uint8_t MaxBits = static_cast<uint8_t>((*W) * 8u);
      if (P->ShiftAmount >= MaxBits) return Reject(Input.EntryRIP, "unsupported_shift_amount", "AddShift");
      uint8_t AddRhs = *Src2;
      if (P->ShiftAmount != 0u) {
        Cir3Op ShOp = Cir3Op::Shl;
        switch (P->Shift) {
        case FEXCore::IR::ShiftType::LSL: ShOp = Cir3Op::Shl; break;
        case FEXCore::IR::ShiftType::LSR: ShOp = Cir3Op::Shr; break;
        case FEXCore::IR::ShiftType::ASR: ShOp = Cir3Op::Sar; break;
        default: return Reject(Input.EntryRIP, "unsupported_shift_type", "AddShift");
        }
        if (auto E = Emit(ShOp, *W, kCir3ScratchSlotB, *Src2, 0u, kCir3FlagImmMode, P->ShiftAmount); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "AddShift");
        }
        AddRhs = kCir3ScratchSlotB;
      }
      if (auto E = Emit(Cir3Op::Add, *W, *Dst, *Src1, AddRhs, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "AddShift");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_SUBSHIFT: {
      // H3 W358: exact mirror of OP_ADDSHIFT (zero new wire opcodes; uses scratch slot B).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_SubShift>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = TryResolveRegSlot(IR, P->Src1);
      const auto Src2 = TryResolveRegSlot(IR, P->Src2);
      if (!W || !Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "unsupported_alu_operand", "SubShift");
      const uint8_t MaxBits = static_cast<uint8_t>((*W) * 8u);
      if (P->ShiftAmount >= MaxBits) return Reject(Input.EntryRIP, "unsupported_shift_amount", "SubShift");
      uint8_t SubRhs = *Src2;
      if (P->ShiftAmount != 0u) {
        Cir3Op ShOp = Cir3Op::Shl;
        switch (P->Shift) {
        case FEXCore::IR::ShiftType::LSL: ShOp = Cir3Op::Shl; break;
        case FEXCore::IR::ShiftType::LSR: ShOp = Cir3Op::Shr; break;
        case FEXCore::IR::ShiftType::ASR: ShOp = Cir3Op::Sar; break;
        default: return Reject(Input.EntryRIP, "unsupported_shift_type", "SubShift");
        }
        if (auto E = Emit(ShOp, *W, kCir3ScratchSlotB, *Src2, 0u, kCir3FlagImmMode, P->ShiftAmount); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "SubShift");
        }
        SubRhs = kCir3ScratchSlotB;
      }
      if (auto E = Emit(Cir3Op::Sub, *W, *Dst, *Src1, SubRhs, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "SubShift");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_NEG: {
      // H3 W358: lower unconditional & conditional FEX OP_NEG (neg/cneg) via Const(0)+Sub[+Select].
      // Zero new wire opcodes; zero flags clobbered; exact w32 zero-ext / w64 two's-complement wrap.
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Neg>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = TryResolveRegSlot(IR, P->Src);
      if (!W || !Dst || !Src || *Src == kCir3ScratchSlotA) {
        return Reject(Input.EntryRIP, "unsupported_neg_operand", "Neg");
      }
      if (P->Cond == FEXCore::IR::CondClass::AL) {
        if (auto E = Emit(Cir3Op::Const, *W, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Neg");
        }
        if (auto E = Emit(Cir3Op::Sub, *W, *Dst, kCir3ScratchSlotA, *Src, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Neg");
        }
      } else {
        const auto Cc = MapCondClassToX86Jcc(P->Cond);
        if (!Cc) return Reject(Input.EntryRIP, "unsupported_neg_cond", "Neg");
        if (auto E = Emit(Cir3Op::Const, *W, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Neg");
        }
        if (auto E = Emit(Cir3Op::Sub, *W, kCir3ScratchSlotA, kCir3ScratchSlotA, *Src, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Neg");
        }
        const uint8_t Fm = static_cast<uint8_t>((*Cc) << 1);
        if (auto E = Emit(Cir3Op::Select, *W, *Dst, kCir3ScratchSlotA, *Src, Fm, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Neg");
        }
      }
      break;
    }
    case FEXCore::IR::IROps::OP_WASMSHIFTALU: {
      // Exact match to ALUOps.cpp:624-667 (zero new opcodes; uses scratch slot B).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmShiftALU>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = TryResolveRegSlot(IR, P->Src1);
      const auto Src2 = TryResolveRegSlot(IR, P->Src2);
      if (!W || !Dst || !Src1 || !Src2) {
        return Reject(Input.EntryRIP, "unsupported_alu_operand", "WasmShiftALU");
      }
      const uint8_t MaxBits = static_cast<uint8_t>((*W) * 8u);
      if (P->ShiftAmt >= MaxBits) {
        return Reject(Input.EntryRIP, "unsupported_shift_amount", "WasmShiftALU");
      }
      Cir3Op ShOp = Cir3Op::Shl;
      switch (P->ShiftKind) {
      case 0: ShOp = Cir3Op::Shl; break;
      case 1: ShOp = Cir3Op::Shr; break;
      case 2: ShOp = Cir3Op::Sar; break;
      default: return Reject(Input.EntryRIP, "unsupported_shift_type", "WasmShiftALU");
      }
      Cir3Op AluOp = Cir3Op::Add;
      switch (P->AluOp) {
      case 0: AluOp = Cir3Op::Add; break;
      case 1: AluOp = Cir3Op::Sub; break;
      case 2: AluOp = Cir3Op::And; break;
      case 3: AluOp = Cir3Op::Or; break;
      case 4: AluOp = Cir3Op::Xor; break;
      default: return Reject(Input.EntryRIP, "unsupported_alu_op", "WasmShiftALU");
      }
      uint8_t Rhs = *Src2;
      if (P->ShiftAmt != 0u) {
        if (auto E = Emit(ShOp, *W, kCir3ScratchSlotB, *Src2, 0u, kCir3FlagImmMode, P->ShiftAmt); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "WasmShiftALU");
        }
        Rhs = kCir3ScratchSlotB;
      }
      if (auto E = Emit(AluOp, *W, *Dst, *Src1, Rhs, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmShiftALU");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_WASMMADD: {
      // H3 W436: exact match to ALUOps.cpp:447-482 (zero new wire opcodes, zero flags).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmMAdd>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Mul1 = TryResolveRegSlot(IR, P->Mul1);
      const auto Mul2 = TryResolveRegSlot(IR, P->Mul2);
      const auto Addend = TryResolveRegSlot(IR, P->Addend);
      if (!W || (*W != 4u && *W != 8u) || !Dst || !Mul1 || !Mul2 || !Addend) {
        return Reject(Input.EntryRIP, "unsupported_alu_operand", "WasmMAdd");
      }
      if (auto E = Emit(Cir3Op::Mul, *W, kCir3ScratchSlotA, *Mul1, *Mul2, 0x00u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmMAdd");
      }
      const Cir3Op FinalOp = P->Subtract ? Cir3Op::Sub : Cir3Op::Add;
      const uint8_t Lhs = P->Subtract ? *Addend : kCir3ScratchSlotA;
      const uint8_t Rhs = P->Subtract ? kCir3ScratchSlotA : *Addend;
      if (auto E = Emit(FinalOp, *W, *Dst, Lhs, Rhs, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmMAdd");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_WASMADDRSCALEADD: {
      // H3 W436: exact match to ALUOps.cpp:484-515 (zero new wire opcodes, zero flags).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmAddrScaleAdd>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Base = TryResolveRegSlot(IR, P->Base);
      const auto Index = TryResolveRegSlot(IR, P->Index);
      if (!W || (*W != 4u && *W != 8u) || !Dst || !Base || !Index) {
        return Reject(Input.EntryRIP, "unsupported_alu_operand", "WasmAddrScaleAdd");
      }
      const uint8_t MaxBits = static_cast<uint8_t>((*W) * 8u);
      if (P->Shift >= MaxBits) {
        return Reject(Input.EntryRIP, "unsupported_shift_amount", "WasmAddrScaleAdd");
      }
      uint8_t IdxSlot = *Index;
      if (P->Shift != 0u) {
        if (auto E = Emit(Cir3Op::Shl, *W, kCir3ScratchSlotA, *Index, 0u, kCir3FlagImmMode, P->Shift); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "WasmAddrScaleAdd");
        }
        IdxSlot = kCir3ScratchSlotA;
      }
      if (auto E = Emit(Cir3Op::Add, *W, *Dst, *Base, IdxSlot, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmAddrScaleAdd");
      }
      if (P->Disp != 0) {
        const uint64_t DispImm = static_cast<uint64_t>(static_cast<int64_t>(P->Disp)) & WidthMask(*W);
        if (auto E = Emit(Cir3Op::Add, *W, *Dst, *Dst, 0u, kCir3FlagImmMode, DispImm); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "WasmAddrScaleAdd");
        }
      }
      break;
    }
    case FEXCore::IR::IROps::OP_WASMROTXOR: {
      // H3 W436: exact match to ALUOps.cpp:547-570 (zero new wire opcodes, zero flags).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmRotXor>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = TryResolveRegSlot(IR, P->Src1);
      const auto Src2 = TryResolveRegSlot(IR, P->Src2);
      if (!W || (*W != 4u && *W != 8u) || !Dst || !Src1 || !Src2) {
        return Reject(Input.EntryRIP, "unsupported_alu_operand", "WasmRotXor");
      }
      const uint8_t MaxBits = static_cast<uint8_t>((*W) * 8u);
      if (P->Rot >= MaxBits) {
        return Reject(Input.EntryRIP, "unsupported_shift_amount", "WasmRotXor");
      }
      uint8_t Rhs = *Src2;
      if (P->Rot != 0u) {
        if (auto E = Emit(Cir3Op::Ror, *W, kCir3ScratchSlotA, *Src2, 0u, kCir3FlagImmMode, P->Rot); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "WasmRotXor");
        }
        Rhs = kCir3ScratchSlotA;
      }
      if (auto E = Emit(Cir3Op::Xor, *W, *Dst, *Src1, Rhs, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmRotXor");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_WASMABS: {
      // H3 W436: exact match to ALUOps.cpp:781-806 (wrapping INT_MIN, zero flags, zero mem).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmAbs>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = TryResolveRegSlot(IR, P->Src);
      if (!W || (*W != 4u && *W != 8u) || !Dst || !Src) {
        return Reject(Input.EntryRIP, "unsupported_alu_operand", "WasmAbs");
      }
      const uint64_t SignShift = (*W == 4u) ? 31u : 63u;
      if (auto E = Emit(Cir3Op::Sar, *W, kCir3ScratchSlotA, *Src, 0u, kCir3FlagImmMode, SignShift); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmAbs");
      }
      if (auto E = Emit(Cir3Op::Xor, *W, kCir3ScratchSlotB, *Src, kCir3ScratchSlotA, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmAbs");
      }
      if (auto E = Emit(Cir3Op::Sub, *W, *Dst, kCir3ScratchSlotB, kCir3ScratchSlotA, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmAbs");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_WASMBITFIELDANDSHIFT: {
      // H3 W438: exact match to ALUOps.cpp:517-545 (zero new wire opcodes, zero flags, zero mem).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmBitfieldAndShift>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = TryResolveRegSlot(IR, P->Src);
      if (!W || (*W != 4u && *W != 8u) || !Dst || !Src) {
        return Reject(Input.EntryRIP, "unsupported_alu_operand", "WasmBitfieldAndShift");
      }
      const uint8_t MaxBits = static_cast<uint8_t>((*W) * 8u);
      if (P->Shift >= MaxBits) {
        return Reject(Input.EntryRIP, "unsupported_shift_amount", "WasmBitfieldAndShift");
      }
      const uint64_t WMask = WidthMask(*W);
      const uint64_t Mask = P->Mask & WMask;
      if (P->Shift == 0u && Mask == WMask) {
        if (auto E = Emit(Cir3Op::Copy, *W, *Dst, *Src, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "WasmBitfieldAndShift");
        }
      } else if (P->Shift != 0u && Mask == WMask) {
        if (auto E = Emit(Cir3Op::Shr, *W, *Dst, *Src, 0u, kCir3FlagImmMode, P->Shift); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "WasmBitfieldAndShift");
        }
      } else if (P->Shift == 0u) {
        if (auto E = Emit(Cir3Op::And, *W, *Dst, *Src, 0u, kCir3FlagImmMode, Mask); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "WasmBitfieldAndShift");
        }
      } else {
        if (auto E = Emit(Cir3Op::Shr, *W, kCir3ScratchSlotA, *Src, 0u, kCir3FlagImmMode, P->Shift); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "WasmBitfieldAndShift");
        }
        if (auto E = Emit(Cir3Op::And, *W, *Dst, kCir3ScratchSlotA, 0u, kCir3FlagImmMode, Mask); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "WasmBitfieldAndShift");
        }
      }
      break;
    }
    case FEXCore::IR::IROps::OP_WASMXORMUL: {
      // H3 W438: exact match to ALUOps.cpp:572-591 (zero new wire opcodes, zero flags, zero mem).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmXorMul>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = TryResolveRegSlot(IR, P->Src1);
      const auto Src2 = TryResolveRegSlot(IR, P->Src2);
      const auto Mul = TryResolveRegSlot(IR, P->Mul);
      if (!W || (*W != 4u && *W != 8u) || !Dst || !Src1 || !Src2 || !Mul) {
        return Reject(Input.EntryRIP, "unsupported_alu_operand", "WasmXorMul");
      }
      if (auto E = Emit(Cir3Op::Xor, *W, kCir3ScratchSlotA, *Src1, *Src2, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmXorMul");
      }
      if (auto E = Emit(Cir3Op::Mul, *W, *Dst, kCir3ScratchSlotA, *Mul, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmXorMul");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_WASMMASKALU: {
      // H3 W438: exact match to ALUOps.cpp:593-622 (zero new wire opcodes, zero flags, zero mem).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmMaskALU>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = TryResolveRegSlot(IR, P->Src1);
      const auto Src2 = TryResolveRegSlot(IR, P->Src2);
      if (!W || (*W != 4u && *W != 8u) || !Dst || !Src1 || !Src2) {
        return Reject(Input.EntryRIP, "unsupported_alu_operand", "WasmMaskALU");
      }
      Cir3Op FinalOp;
      switch (P->ALUOp) {
      case 0: FinalOp = Cir3Op::Add; break;
      case 1: FinalOp = Cir3Op::Sub; break;
      case 2: FinalOp = Cir3Op::Xor; break;
      case 3: FinalOp = Cir3Op::Or; break;
      default: return Reject(Input.EntryRIP, "unsupported_alu_op", "WasmMaskALU");
      }
      const uint64_t Mask = P->Mask & WidthMask(*W);
      if (auto E = Emit(Cir3Op::And, *W, kCir3ScratchSlotA, *Src1, 0u, kCir3FlagImmMode, Mask); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmMaskALU");
      }
      if (auto E = Emit(FinalOp, *W, *Dst, kCir3ScratchSlotA, *Src2, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmMaskALU");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_WASMBITSELECT: {
      // H3 W438: exact match to ALUOps.cpp:669-692 (zero new wire opcodes, zero flags, zero mem).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmBitSelect>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = TryResolveRegSlot(IR, P->Src1);
      const auto Src2 = TryResolveRegSlot(IR, P->Src2);
      const auto Mask = TryResolveRegSlot(IR, P->Mask);
      if (!W || (*W != 4u && *W != 8u) || !Dst || !Src1 || !Src2 || !Mask) {
        return Reject(Input.EntryRIP, "unsupported_alu_operand", "WasmBitSelect");
      }
      if (auto E = Emit(Cir3Op::Xor, *W, kCir3ScratchSlotA, *Src1, *Src2, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmBitSelect");
      }
      if (auto E = Emit(Cir3Op::And, *W, kCir3ScratchSlotA, kCir3ScratchSlotA, *Mask, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmBitSelect");
      }
      if (auto E = Emit(Cir3Op::Xor, *W, *Dst, kCir3ScratchSlotA, *Src2, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmBitSelect");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_WASMEXTENDALU: {
      // H3 W438: exact match to ALUOps.cpp:694-744 (i64, zero new wire opcodes, zero flags, zero mem).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmExtendALU>(CN);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = TryResolveRegSlot(IR, P->Src1);
      const auto Src2 = TryResolveRegSlot(IR, P->Src2);
      if (IROp->Size != FEXCore::IR::OpSize::i64Bit || !Dst || !Src1 || !Src2) {
        return Reject(Input.EntryRIP, "unsupported_alu_operand", "WasmExtendALU");
      }
      if (P->ShiftAmt >= 64u) {
        return Reject(Input.EntryRIP, "unsupported_shift_amount", "WasmExtendALU");
      }
      uint64_t Bw = 0u;
      bool Sext = false;
      switch (P->ExtKind) {
      case 0: Bw = 8u; Sext = false; break;
      case 1: Bw = 16u; Sext = false; break;
      case 2: Bw = 32u; Sext = false; break;
      case 3: Bw = 8u; Sext = true; break;
      case 4: Bw = 16u; Sext = true; break;
      case 5: Bw = 32u; Sext = true; break;
      default: return Reject(Input.EntryRIP, "unsupported_extend_kind", "WasmExtendALU");
      }
      Cir3Op FinalOp;
      switch (P->AluOp) {
      case 0: FinalOp = Cir3Op::Add; break;
      case 1: FinalOp = Cir3Op::Sub; break;
      case 2: FinalOp = Cir3Op::And; break;
      case 3: FinalOp = Cir3Op::Or; break;
      case 4: FinalOp = Cir3Op::Xor; break;
      default: return Reject(Input.EntryRIP, "unsupported_alu_op", "WasmExtendALU");
      }
      const uint8_t BfeFm = static_cast<uint8_t>(kCir3FlagImmMode | (Sext ? kCir3FlagSignExtend : 0u));
      if (auto E = Emit(Cir3Op::Bfe, 8u, kCir3ScratchSlotA, *Src2, 0u, BfeFm, Bw); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmExtendALU");
      }
      if (P->ShiftAmt != 0u) {
        if (auto E = Emit(Cir3Op::Shl, 8u, kCir3ScratchSlotA, kCir3ScratchSlotA, 0u, kCir3FlagImmMode, P->ShiftAmt); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "WasmExtendALU");
        }
      }
      if (auto E = Emit(FinalOp, 8u, *Dst, *Src1, kCir3ScratchSlotA, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmExtendALU");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_SUB:
      if (auto E = EmitBinaryAlu(IR, CN, IROp, Cir3Op::Sub, IR.GetOp<FEXCore::IR::IROp_Sub>(CN)->Src1, IR.GetOp<FEXCore::IR::IROp_Sub>(CN)->Src2, 0u, false); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "Sub");
      LastPlainSubRecIdx = Records.size() - 1u;
      LastPlainSubDstSlot = Records.back().Dst;
      break;
    case FEXCore::IR::IROps::OP_AND:
      if (auto E = EmitBinaryAlu(IR, CN, IROp, Cir3Op::And, IR.GetOp<FEXCore::IR::IROp_And>(CN)->Src1, IR.GetOp<FEXCore::IR::IROp_And>(CN)->Src2, 0u, false); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "And");
      break;
    case FEXCore::IR::IROps::OP_ANDN: {
      // H1 W374: Dst = Src1 & ~Src2 (zero new opcodes; unlocks adc8/adc16).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Andn>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!W || !Dst) return Reject(Input.EntryRIP, "unsupported_andn", "Andn");
      std::optional<uint8_t> Src1 = TryResolveRegSlot(IR, P->Src1);
      if (!Src1) {
        const auto C1 = TryResolveInlineConst(IR, P->Src1, Input.EntryRIP);
        if (!C1 || !Emit(Cir3Op::Const, *W, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C1) & WidthMask(*W)).empty()) {
          return Reject(Input.EntryRIP, "unsupported_andn_src1", "Andn");
        }
        Src1 = kCir3ScratchSlotA;
      }
      std::optional<uint8_t> Src2 = TryResolveRegSlot(IR, P->Src2);
      if (!Src2) {
        const auto C2 = TryResolveInlineConst(IR, P->Src2, Input.EntryRIP);
        if (!C2) return Reject(Input.EntryRIP, "unsupported_andn_src2", "Andn");
        if (auto E = Emit(Cir3Op::And, *W, *Dst, *Src1, 0u, kCir3FlagImmMode, (~(*C2)) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Andn");
        }
        break;
      }
      if (auto E = Emit(Cir3Op::Not, *W, kCir3ScratchSlotB, *Src2, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Andn");
      }
      if (auto E = Emit(Cir3Op::And, *W, *Dst, *Src1, kCir3ScratchSlotB, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Andn");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_ANDSHIFT:
    case FEXCore::IR::IROps::OP_XORSHIFT:
    case FEXCore::IR::IROps::OP_XORNSHIFT: {
      // H3 W408: exact match to ScalarLogicalShiftOps.cpp:1-180 (w=4|8,
      // ShiftType LSL/LSR/ASR/ROR, ShiftAmount < width, aliasing-safe via
      // scratch A/B, zero flags clobbered, zero new wire opcodes).
      const bool IsAnd = (IROp->Op == FEXCore::IR::IROps::OP_ANDSHIFT);
      const bool IsXorNot = (IROp->Op == FEXCore::IR::IROps::OP_XORNSHIFT);
      const char* OpName = IsAnd ? "AndShift" : (IsXorNot ? "XornShift" : "XorShift");
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!W || !Dst) return Reject(Input.EntryRIP, "unsupported_logshift_operand", OpName);
      FEXCore::IR::OrderedNodeWrapper S1, S2;
      FEXCore::IR::ShiftType ShType = FEXCore::IR::ShiftType::LSL;
      uint8_t ShiftAmt = 0u;
      if (IsAnd) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_AndShift>(CN);
        S1 = P->Src1; S2 = P->Src2; ShType = P->Shift; ShiftAmt = P->ShiftAmount;
      } else if (IsXorNot) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_XornShift>(CN);
        S1 = P->Src1; S2 = P->Src2; ShType = P->Shift; ShiftAmt = P->ShiftAmount;
      } else {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_XorShift>(CN);
        S1 = P->Src1; S2 = P->Src2; ShType = P->Shift; ShiftAmt = P->ShiftAmount;
      }
      if (ShiftAmt >= static_cast<uint8_t>((*W) * 8u)) {
        return Reject(Input.EntryRIP, "unsupported_logshift_amount", OpName);
      }
      Cir3Op ShOp = Cir3Op::Shl;
      switch (ShType) {
      case FEXCore::IR::ShiftType::LSL: ShOp = Cir3Op::Shl; break;
      case FEXCore::IR::ShiftType::LSR: ShOp = Cir3Op::Shr; break;
      case FEXCore::IR::ShiftType::ASR: ShOp = Cir3Op::Sar; break;
      case FEXCore::IR::ShiftType::ROR: ShOp = Cir3Op::Ror; break;
      default: return Reject(Input.EntryRIP, "unsupported_logshift_type", OpName);
      }
      auto Src1 = TryResolveRegSlot(IR, S1);
      if (!Src1) {
        const auto C1 = TryResolveInlineConst(IR, S1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_logshift_src1", OpName);
        if (auto E = Emit(Cir3Op::Const, *W, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C1) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
        Src1 = kCir3ScratchSlotA;
      }
      auto Src2 = TryResolveRegSlot(IR, S2);
      if (!Src2) {
        const auto C2 = TryResolveInlineConst(IR, S2, Input.EntryRIP);
        if (!C2) return Reject(Input.EntryRIP, "unsupported_logshift_src2", OpName);
        if (auto E = Emit(Cir3Op::Const, *W, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, (*C2) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
        Src2 = kCir3ScratchSlotB;
      }
      uint8_t Rhs = *Src2;
      if (ShiftAmt != 0u) {
        if (auto E = Emit(ShOp, *W, kCir3ScratchSlotB, *Src2, 0u, kCir3FlagImmMode, ShiftAmt); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
        Rhs = kCir3ScratchSlotB;
      }
      if (IsXorNot) {
        if (auto E = Emit(Cir3Op::Not, *W, kCir3ScratchSlotB, Rhs, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
        Rhs = kCir3ScratchSlotB;
      }
      if (auto E = Emit(IsAnd ? Cir3Op::And : Cir3Op::Xor, *W, *Dst, *Src1, Rhs, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_OR:
      if (auto E = EmitBinaryAlu(IR, CN, IROp, Cir3Op::Or, IR.GetOp<FEXCore::IR::IROp_Or>(CN)->Src1, IR.GetOp<FEXCore::IR::IROp_Or>(CN)->Src2, 0u, false); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "Or");
      break;
    case FEXCore::IR::IROps::OP_ORLSHL:
    case FEXCore::IR::IROps::OP_ORLSHR:
    case FEXCore::IR::IROps::OP_ORNROR: {
      // H3 W407: exact match to ALUOps.cpp:1780-1870 (zero new wire opcodes; zero flags clobbered).
      const bool IsShl = (IROp->Op == FEXCore::IR::IROps::OP_ORLSHL);
      const bool IsShr = (IROp->Op == FEXCore::IR::IROps::OP_ORLSHR);
      const char* OpName = IsShl ? "OrLshl" : (IsShr ? "OrLshr" : "OrnRor");
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!W || !Dst) return Reject(Input.EntryRIP, "unsupported_fused_or_operand", OpName);
      FEXCore::IR::OrderedNodeWrapper S1, S2;
      uint8_t BitShift = 0u;
      if (IsShl) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_Orlshl>(CN);
        S1 = P->Src1; S2 = P->Src2; BitShift = P->BitShift;
      } else if (IsShr) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_Orlshr>(CN);
        S1 = P->Src1; S2 = P->Src2; BitShift = P->BitShift;
      } else {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_Ornror>(CN);
        S1 = P->Src1; S2 = P->Src2; BitShift = P->BitShift;
      }
      if (BitShift >= static_cast<uint8_t>((*W) * 8u)) {
        return Reject(Input.EntryRIP, "unsupported_fused_or_shift", OpName);
      }
      auto Src1 = TryResolveRegSlot(IR, S1);
      if (!Src1) {
        const auto C1 = TryResolveInlineConst(IR, S1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_fused_or_src1", OpName);
        if (auto E = Emit(Cir3Op::Const, *W, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C1) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
        Src1 = kCir3ScratchSlotA;
      }
      auto Src2 = TryResolveRegSlot(IR, S2);
      if (!Src2) {
        const auto C2 = TryResolveInlineConst(IR, S2, Input.EntryRIP);
        if (!C2) return Reject(Input.EntryRIP, "unsupported_fused_or_src2", OpName);
        if (auto E = Emit(Cir3Op::Const, *W, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, (*C2) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
        Src2 = kCir3ScratchSlotB;
      }
      uint8_t Rhs = *Src2;
      if (IsShl || IsShr) {
        if (BitShift != 0u) {
          if (auto E = Emit(IsShl ? Cir3Op::Shl : Cir3Op::Shr, *W, kCir3ScratchSlotB, *Src2, 0u, kCir3FlagImmMode, BitShift); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), OpName);
          }
          Rhs = kCir3ScratchSlotB;
        }
      } else {
        if (BitShift != 0u) {
          if (auto E = Emit(Cir3Op::Ror, *W, kCir3ScratchSlotB, *Src2, 0u, kCir3FlagImmMode, BitShift); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), OpName);
          }
          if (auto E = Emit(Cir3Op::Not, *W, kCir3ScratchSlotB, kCir3ScratchSlotB, 0u, 0u, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), OpName);
          }
        } else {
          if (auto E = Emit(Cir3Op::Not, *W, kCir3ScratchSlotB, *Src2, 0u, 0u, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), OpName);
          }
        }
        Rhs = kCir3ScratchSlotB;
      }
      if (auto E = Emit(Cir3Op::Or, *W, *Dst, *Src1, Rhs, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_XOR: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Xor>(CN);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto S1 = TryResolveRegSlot(IR, P->Src1);
      const auto S2 = TryResolveRegSlot(IR, P->Src2);
      if (Dst && *Dst == 17u && S1 && S2) {
        PendingAfHelper = AfHelperInfo{false, *Dst, *S1, *S2};
        DefinedTempMask |= TempBit(*Dst);
        break;
      }
      const auto XS1 = TryResolveRegSlot(IR, P->Src1);
      const auto XS2 = TryResolveRegSlot(IR, P->Src2);
      if (auto E = EmitBinaryAlu(IR, CN, IROp, Cir3Op::Xor, P->Src1, P->Src2, 0u, false); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "Xor");
      if (Dst && *Dst < 64u && XS1 && XS2 && *XS1 == *XS2) SlotIsZero[*Dst] = true;
      break;
    }
    case FEXCore::IR::IROps::OP_NOT: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Not>(CN);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = TryResolveRegSlot(IR, P->Src);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "unsupported_not", "Not");
      if (*Dst == 17u) {
        PendingAfHelper = AfHelperInfo{true, *Dst, *Src, 0u};
        DefinedTempMask |= TempBit(*Dst);
        break;
      }
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_not_width", "Not");
      if (auto E = Emit(Cir3Op::Not, *W, *Dst, *Src, 0u, 0u, 0u); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "Not");
      break;
    }
    case FEXCore::IR::IROps::OP_FINDLSB:
    case FEXCore::IR::IROps::OP_FINDTRAILINGZEROES: {
      const bool IsLsb = (IROp->Op == FEXCore::IR::IROps::OP_FINDLSB);
      const char* OpName = IsLsb ? "FindLSB" : "FindTrailingZeroes";
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto SrcNode = IsLsb ? IR.GetOp<FEXCore::IR::IROp_FindLSB>(CN)->Src
                                 : IR.GetOp<FEXCore::IR::IROp_FindTrailingZeroes>(CN)->Src;
      const auto Src = TryResolveRegSlot(IR, SrcNode);
      if (!W || !Dst || !Src) return Reject(Input.EntryRIP, "unsupported_ctz_operand", OpName);
      if (auto E = Emit(Cir3Op::Ctz, *W, *Dst, *Src, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_COUNTLEADINGZEROES:
    case FEXCore::IR::IROps::OP_FINDMSB: {
      const bool IsMsb = (IROp->Op == FEXCore::IR::IROps::OP_FINDMSB);
      const char* OpName = IsMsb ? "FindMSB" : "CountLeadingZeroes";
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto SrcNode = IsMsb ? IR.GetOp<FEXCore::IR::IROp_FindMSB>(CN)->Src
                                 : IR.GetOp<FEXCore::IR::IROp_CountLeadingZeroes>(CN)->Src;
      const auto Src = TryResolveRegSlot(IR, SrcNode);
      if (!W || !Dst || !Src) return Reject(Input.EntryRIP, "unsupported_clz_operand", OpName);
      const uint8_t Fm = IsMsb ? 0x02u : 0x00u;
      if (auto E = Emit(Cir3Op::Clz, *W, *Dst, *Src, 0u, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_ADDWITHFLAGS:
      if (auto E = EmitBinaryAlu(IR, CN, IROp, Cir3Op::Add, IR.GetOp<FEXCore::IR::IROp_AddWithFlags>(CN)->Src1, IR.GetOp<FEXCore::IR::IROp_AddWithFlags>(CN)->Src2, kCir3FlagWriteNZCV, true); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "AddWithFlags");
      break;
    case FEXCore::IR::IROps::OP_SUBWITHFLAGS:
      if (auto E = EmitBinaryAlu(IR, CN, IROp, Cir3Op::Sub, IR.GetOp<FEXCore::IR::IROp_SubWithFlags>(CN)->Src1, IR.GetOp<FEXCore::IR::IROp_SubWithFlags>(CN)->Src2, kCir3FlagWriteNZCV, true); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "SubWithFlags");
      break;
    case FEXCore::IR::IROps::OP_ANDWITHFLAGS:
      if (auto E = EmitBinaryAlu(IR, CN, IROp, Cir3Op::And, IR.GetOp<FEXCore::IR::IROp_AndWithFlags>(CN)->Src1, IR.GetOp<FEXCore::IR::IROp_AndWithFlags>(CN)->Src2, kCir3FlagWriteNZCV, true); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "AndWithFlags");
      break;
    case FEXCore::IR::IROps::OP_ADC:
      // H1 W387: FEX invokes OP_ADC with CFInverted=false (nzcv.29==CF), while C1 AdcSbb
      // reads architectural CF (!nzcv.29). Flip before & after so cmc/bt/inc/add/sub all stay exact.
      if (auto E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "Adc");
      if (auto E = EmitBinaryAlu(IR, CN, IROp, Cir3Op::AdcSbb, IR.GetOp<FEXCore::IR::IROp_Adc>(CN)->Src1, IR.GetOp<FEXCore::IR::IROp_Adc>(CN)->Src2, 0u, false); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "Adc");
      if (auto E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "Adc");
      break;
    case FEXCore::IR::IROps::OP_SBB:
      if (auto E = EmitBinaryAlu(IR, CN, IROp, Cir3Op::AdcSbb, IR.GetOp<FEXCore::IR::IROp_Sbb>(CN)->Src1, IR.GetOp<FEXCore::IR::IROp_Sbb>(CN)->Src2, 0x20u, false); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "Sbb");
      break;
    case FEXCore::IR::IROps::OP_ADCWITHFLAGS: {
      // H1 W387: preserve any preceding cmc/bt/RectifyCarryInvert verbatim and bracket
      // AdcSbb(ADC) with CarryInvert(37u) before & after (cancel adjacent pairs cleanly).
      if (!Records.empty() && Records.back().Op == static_cast<uint8_t>(Cir3Op::CarryInvert)) {
        Records.pop_back();
      } else {
        if (auto E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "AdcWithFlags");
      }
      if (auto E = EmitBinaryAlu(IR, CN, IROp, Cir3Op::AdcSbb, IR.GetOp<FEXCore::IR::IROp_AdcWithFlags>(CN)->Src1, IR.GetOp<FEXCore::IR::IROp_AdcWithFlags>(CN)->Src2, kCir3FlagWriteNZCV, true); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "AdcWithFlags");
      if (auto E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "AdcWithFlags");
      PendingAdcExitCarryInvert = false;
      break;
    }
    case FEXCore::IR::IROps::OP_ADCZERO:
    case FEXCore::IR::IROps::OP_ADCZEROWITHFLAGS: {
      // H3 W408: exact match to FlagOps.cpp:349-357,376-385,50-95 (w=1|2|4|8,
      // zero new wire opcodes). FEX passes InvertCarryIn=true (reads !NZCV.C = st->cf
      // directly, so NO leading CarryInvert). OP_ADCZEROWITHFLAGS writes uninverted
      // ARM carry-out (NZCV.C = cout), requiring ONE trailing CarryInvert after AdcSbb.
      const bool WithFlags = (IROp->Op == FEXCore::IR::IROps::OP_ADCZEROWITHFLAGS);
      const char* OpName = WithFlags ? "AdcZeroWithFlags" : "AdcZero";
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!W || !Dst) return Reject(Input.EntryRIP, "unsupported_adczero_operand", OpName);
      const auto S1Node = WithFlags ? IR.GetOp<FEXCore::IR::IROp_AdcZeroWithFlags>(CN)->Src1
                                    : IR.GetOp<FEXCore::IR::IROp_AdcZero>(CN)->Src1;
      auto Src1 = TryResolveRegSlot(IR, S1Node);
      if (!Src1) {
        const auto C1 = TryResolveInlineConst(IR, S1Node, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_adczero_src1", OpName);
        const uint8_t CW = (*W < 4u) ? uint8_t{4u} : *W;
        if (auto E = Emit(Cir3Op::Const, CW, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C1) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
        Src1 = kCir3ScratchSlotA;
      }
      const uint8_t Fm = static_cast<uint8_t>(kCir3FlagImmMode | (WithFlags ? kCir3FlagWriteNZCV : 0u));
      if (auto E = Emit(Cir3Op::AdcSbb, *W, *Dst, *Src1, 0u, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      if (WithFlags) {
        if (auto E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
        LastFlagRecIdx.reset();
        LastFlagDstSlot.reset();
        LastFlagWasAddOrAnd = false;
        LastFlagWasNarrowSubNZCV = false;
        LastFlagWasNarrowTestNZ = false;
        LastPlainSubRecIdx.reset();
        LastPlainSubDstSlot.reset();
        PendingAdcExitCarryInvert = false;
      }
      break;
    }
    case FEXCore::IR::IROps::OP_SBBWITHFLAGS:
      if (auto E = EmitBinaryAlu(IR, CN, IROp, Cir3Op::AdcSbb, IR.GetOp<FEXCore::IR::IROp_SbbWithFlags>(CN)->Src1, IR.GetOp<FEXCore::IR::IROp_SbbWithFlags>(CN)->Src2, static_cast<uint8_t>(kCir3FlagWriteNZCV | 0x20u), true); !E.empty()) return Reject(Input.EntryRIP, std::move(E), "SbbWithFlags");
      break;
    case FEXCore::IR::IROps::OP_ADCNZCV:
    case FEXCore::IR::IROps::OP_SBBNZCV: {
      // H3 W407: exact match to FlagOps.cpp:386-401 (flag-only carry arithmetic,
      // w=1|2|4|8, zero new wire opcodes; ADC brackets with CarryInvert to match
      // OP_ADCWITHFLAGS CF polarity, SBB matches OP_SBBWITHFLAGS directly).
      const bool IsSbb = (IROp->Op == FEXCore::IR::IROps::OP_SBBNZCV);
      const char* OpName = IsSbb ? "SbbNZCV" : "AdcNZCV";
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_carry_nzcv_width", OpName);
      FEXCore::IR::OrderedNodeWrapper S1, S2;
      if (IsSbb) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_SbbNZCV>(CN); S1 = P->Src1; S2 = P->Src2;
      } else {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_AdcNZCV>(CN); S1 = P->Src1; S2 = P->Src2;
      }
      const auto S1Reg = TryResolveRegSlot(IR, S1);
      const auto S1Const = S1Reg ? std::nullopt : TryResolveInlineConst(IR, S1, Input.EntryRIP);
      if (!S1Reg && !S1Const) return Reject(Input.EntryRIP, "unsupported_carry_nzcv_src1", OpName);
      const auto S2Const = TryResolveInlineConst(IR, S2, Input.EntryRIP);
      const auto S2Reg = S2Const ? std::nullopt : TryResolveRegSlot(IR, S2);
      if (!S2Const && !S2Reg) return Reject(Input.EntryRIP, "unsupported_carry_nzcv_src2", OpName);
      if (!IsSbb) {
        if (!Records.empty() && Records.back().Op == static_cast<uint8_t>(Cir3Op::CarryInvert)) {
          Records.pop_back();
        } else if (auto E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
      }
      uint8_t Src1 = 0u;
      if (S1Reg) {
        Src1 = *S1Reg;
      } else {
        const uint8_t CW = (*W < 4u) ? uint8_t{4u} : *W;
        if (auto E = Emit(Cir3Op::Const, CW, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*S1Const) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
        Src1 = kCir3ScratchSlotA;
      }
      const uint8_t Fm = static_cast<uint8_t>(kCir3FlagWriteNZCV | kCir3FlagDiscardDst | (IsSbb ? 0x20u : 0x00u));
      if (S2Const) {
        if (auto E = Emit(Cir3Op::AdcSbb, *W, 0u, Src1, 0u, static_cast<uint8_t>(Fm | kCir3FlagImmMode), (*S2Const) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
      } else {
        if (auto E = Emit(Cir3Op::AdcSbb, *W, 0u, Src1, *S2Reg, Fm, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
      }
      if (!IsSbb) {
        if (auto E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
        PendingAdcExitCarryInvert = false;
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      LastFlagWasAddOrAnd = false;
      LastFlagWasNarrowSubNZCV = false;
      LastFlagWasNarrowTestNZ = false;
      LastPlainSubRecIdx.reset();
      LastPlainSubDstSlot.reset();
      break;
    }
    case FEXCore::IR::IROps::OP_POPCOUNT: {
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = TryResolveRegSlot(IR, IR.GetOp<FEXCore::IR::IROp_Popcount>(CN)->Src);
      if (!W || *W < 2u || !Dst || !Src) return Reject(Input.EntryRIP, "unsupported_popcount", "Popcount");
      if (auto E = Emit(Cir3Op::BitCount, *W, *Dst, *Src, 0u, 0x00u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Popcount");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_ADDNZCV:
    case FEXCore::IR::IROps::OP_SUBNZCV:
    case FEXCore::IR::IROps::OP_TESTNZ: {
      const bool IsAdd = (IROp->Op == FEXCore::IR::IROps::OP_ADDNZCV);
      const bool IsSub = (IROp->Op == FEXCore::IR::IROps::OP_SUBNZCV);
      const char* OpName = IsAdd ? "AddNZCV" : (IsSub ? "SubNZCV" : "TestNZ");
      uint8_t W = 0u;
      uint8_t NarrowBits = 0u;
      switch (IROp->Size) {
      case FEXCore::IR::OpSize::i8Bit:  W = 1u; break;
      case FEXCore::IR::OpSize::i16Bit: W = 2u; break;
      case FEXCore::IR::OpSize::i32Bit: W = 4u; break;
      case FEXCore::IR::OpSize::i64Bit: W = 8u; break;
      default: return Reject(Input.EntryRIP, "unsupported_flag_cmp_width", OpName);
      }
      FEXCore::IR::OrderedNodeWrapper S1, S2;
      if (IsAdd) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_AddNZCV>(CN); S1 = P->Src1; S2 = P->Src2;
      } else if (IsSub) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_SubNZCV>(CN); S1 = P->Src1; S2 = P->Src2;
      } else {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_TestNZ>(CN); S1 = P->Src1; S2 = P->Src2;
      }
      const uint8_t BaseFlags = static_cast<uint8_t>(kCir3FlagWriteNZCV | kCir3FlagDiscardDst);
      const Cir3Op Op = IsAdd ? Cir3Op::Add : (IsSub ? Cir3Op::Sub : Cir3Op::And);
      if (NarrowBits == 0u) {
        std::optional<uint8_t> Src1 = TryResolveRegSlot(IR, S1);
        if (!Src1) {
          const auto C1 = TryResolveInlineConst(IR, S1, Input.EntryRIP);
          if (!C1) return Reject(Input.EntryRIP, "unsupported_flag_cmp_src1", OpName);
          const uint8_t CW = (W < 4u) ? uint8_t{4u} : W;
          if (auto E = Emit(Cir3Op::Const, CW, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C1) & WidthMask(W)); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), OpName);
          }
          Src1 = kCir3ScratchSlotA;
        }
        if (const auto C2 = TryResolveInlineConst(IR, S2, Input.EntryRIP)) {
          if (auto E = Emit(Op, W, 0u, *Src1, 0u, static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode), (*C2) & WidthMask(W)); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), OpName);
          }
        } else {
          const auto Src2 = TryResolveRegSlot(IR, S2);
          if (!Src2) return Reject(Input.EntryRIP, "unsupported_flag_cmp_src2", OpName);
          if (auto E = Emit(Op, W, 0u, *Src1, *Src2, BaseFlags, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), OpName);
          }
        }
      } else {
        // Exact i8/i16 lowering using only existing CIR3 w=4 ops (zero wire-format changes):
        // SubNZCV: shift both operands left by (32 - B), then Sub(WRITE_NZCV|DISCARD_DST) -> exact N,Z,C(!borrow),V.
        // TestNZ:  And into scratch, shift left by (32 - B), then And(WRITE_NZCV|DISCARD_DST) -> exact N,Z,C=0,V=0.
        const uint8_t Shift = static_cast<uint8_t>(32u - NarrowBits);
        const uint64_t NMask = (1ULL << NarrowBits) - 1ULL;
        const auto S1Reg = TryResolveRegSlot(IR, S1);
        const auto S1Const = S1Reg ? std::nullopt : TryResolveInlineConst(IR, S1, Input.EntryRIP);
        if (!S1Reg && !S1Const) return Reject(Input.EntryRIP, "unsupported_flag_cmp_src1", OpName);
        if (IsSub) {
          if (S1Reg) {
            if (auto E = Emit(Cir3Op::Shl, 4u, kCir3ScratchSlotA, *S1Reg, 0u, kCir3FlagImmMode, Shift); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), OpName);
            }
          } else {
            if (auto E = Emit(Cir3Op::Const, 4u, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, ((*S1Const) & NMask) << Shift); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), OpName);
            }
          }
          if (const auto C2 = TryResolveInlineConst(IR, S2, Input.EntryRIP)) {
            if (auto E = Emit(Cir3Op::Sub, 4u, 0u, kCir3ScratchSlotA, 0u, static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode), ((*C2) & NMask) << Shift); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), OpName);
            }
          } else {
            const auto S2Reg = TryResolveRegSlot(IR, S2);
            if (!S2Reg) return Reject(Input.EntryRIP, "unsupported_flag_cmp_src2", OpName);
            if (auto E = Emit(Cir3Op::Shl, 4u, kCir3ScratchSlotB, *S2Reg, 0u, kCir3FlagImmMode, Shift); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), OpName);
            }
            if (auto E = Emit(Cir3Op::Sub, 4u, 0u, kCir3ScratchSlotA, kCir3ScratchSlotB, BaseFlags, 0u); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), OpName);
            }
          }
        } else {
          uint8_t A = 0u;
          if (S1Reg) {
            A = *S1Reg;
          } else {
            if (auto E = Emit(Cir3Op::Const, 4u, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*S1Const) & NMask); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), OpName);
            }
            A = kCir3ScratchSlotA;
          }
          if (const auto C2 = TryResolveInlineConst(IR, S2, Input.EntryRIP)) {
            if (auto E = Emit(Cir3Op::And, 4u, kCir3ScratchSlotA, A, 0u, kCir3FlagImmMode, (*C2) & NMask); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), OpName);
            }
          } else {
            const auto S2Reg = TryResolveRegSlot(IR, S2);
            if (!S2Reg) return Reject(Input.EntryRIP, "unsupported_flag_cmp_src2", OpName);
            if (auto E = Emit(Cir3Op::And, 4u, kCir3ScratchSlotA, A, *S2Reg, 0u, 0u); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), OpName);
            }
          }
          if (auto E = Emit(Cir3Op::Shl, 4u, kCir3ScratchSlotA, kCir3ScratchSlotA, 0u, kCir3FlagImmMode, Shift); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), OpName);
          }
          if (auto E = Emit(Cir3Op::And, 4u, 0u, kCir3ScratchSlotA, kCir3ScratchSlotA, BaseFlags, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), OpName);
          }
        }
      }
      LastFlagRecIdx = Records.size() - 1u;
      LastFlagDstSlot.reset();
      LastFlagWasAddOrAnd = false;
      LastFlagWasNarrowSubNZCV = (IsSub && (IROp->Size == FEXCore::IR::OpSize::i8Bit || IROp->Size == FEXCore::IR::OpSize::i16Bit));
      LastFlagWasNarrowTestNZ = (!IsAdd && !IsSub && NarrowBits != 0u);
      // H1 W390 / C1 W233: FEX OP_TESTNZ writes raw C=0 while CIR And writes !CF=1.
      // Normalize both AddNZCV and TestNZ with CarryInvert (37u) before any Select or carry read.
      if (!IsSub) {
        if (auto E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
      }
      LastPlainSubRecIdx.reset();
      LastPlainSubDstSlot.reset();
      break;
    }
    case FEXCore::IR::IROps::OP_CMPPAIRZ: {
      // H3 W423 / FlagOps.cpp:122-167 (EmitCmpPairZ): ZF = (Src1Lo==Src2Lo) & (Src1Hi==Src2Hi);
      // updates ONLY ZF (bit 30 of NZCV), preserving N/C/V and PF/AF. Zero new wire opcodes via
      // Xor/Or + Clz + RmifNzcv(mask4=0x4, rot=3 for w=4 / 4 for w=8).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_CmpPairZ>(CN);
      const uint8_t W = (IROp->Size == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                      : (IROp->Size == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (W == 0u) return Reject(Input.EntryRIP, "unsupported_cmppairz_width", "CmpPairZ");
      const uint64_t WMask = WidthMask(W);
      auto EmitPairDiff = [&](FEXCore::IR::OrderedNodeWrapper S1,
                              FEXCore::IR::OrderedNodeWrapper S2,
                              uint8_t OutSlot,
                              std::optional<uint64_t>& OutConst) -> std::string {
        const auto R1 = TryResolveRegSlot(IR, S1);
        const auto R2 = TryResolveRegSlot(IR, S2);
        const auto C1 = R1 ? std::optional<uint64_t>{} : TryResolveInlineConst(IR, S1, Input.EntryRIP);
        const auto C2 = R2 ? std::optional<uint64_t>{} : TryResolveInlineConst(IR, S2, Input.EntryRIP);
        if ((!R1 && !C1) || (!R2 && !C2)) return "unsupported_cmppairz_operand";
        if (C1 && C2) {
          OutConst = ((*C1) ^ (*C2)) & WMask;
          return {};
        }
        OutConst.reset();
        if (R1 && R2) {
          return Emit(Cir3Op::Xor, W, OutSlot, *R1, *R2, 0u, 0u);
        }
        const uint8_t Reg = R1 ? *R1 : *R2;
        const uint64_t Imm = (C1 ? *C1 : *C2) & WMask;
        if (Imm == 0u) {
          return Emit(Cir3Op::Copy, W, OutSlot, Reg, 0u, 0u, 0u);
        }
        return Emit(Cir3Op::Xor, W, OutSlot, Reg, 0u, kCir3FlagImmMode, Imm);
      };
      std::optional<uint64_t> LoConst, HiConst;
      if (auto E = EmitPairDiff(P->Src1Lo, P->Src2Lo, kCir3ScratchSlotA, LoConst); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "CmpPairZ");
      }
      if (auto E = EmitPairDiff(P->Src1Hi, P->Src2Hi, kCir3ScratchSlotB, HiConst); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "CmpPairZ");
      }
      if (LoConst && HiConst) {
        const uint64_t ZfImm = (((*LoConst) | (*HiConst)) == 0u) ? 4ULL : 0ULL;
        if (auto E = Emit(Cir3Op::RmifNzcv, 8u, 0u, 0u, 0u, 0x41u, ZfImm); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "CmpPairZ");
        }
      } else {
        uint8_t DiffSlot = kCir3ScratchSlotA;
        if (LoConst) {
          DiffSlot = kCir3ScratchSlotB;
          if (*LoConst != 0u) {
            if (auto E = Emit(Cir3Op::Or, W, DiffSlot, DiffSlot, 0u, kCir3FlagImmMode, *LoConst); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), "CmpPairZ");
            }
          }
        } else if (HiConst) {
          DiffSlot = kCir3ScratchSlotA;
          if (*HiConst != 0u) {
            if (auto E = Emit(Cir3Op::Or, W, DiffSlot, DiffSlot, 0u, kCir3FlagImmMode, *HiConst); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), "CmpPairZ");
            }
          }
        } else {
          if (auto E = Emit(Cir3Op::Or, W, kCir3ScratchSlotA, kCir3ScratchSlotA, kCir3ScratchSlotB, 0u, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "CmpPairZ");
          }
        }
        if (auto E = Emit(Cir3Op::Clz, W, DiffSlot, DiffSlot, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "CmpPairZ");
        }
        const uint8_t Rot = (W == 4u) ? 3u : 4u;
        if (auto E = Emit(Cir3Op::RmifNzcv, 8u, 0u, DiffSlot, Rot, 0x40u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "CmpPairZ");
        }
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      break;
    }
    case FEXCore::IR::IROps::OP_TESTZ: {
      // H3 W407: exact match to FlagOps.cpp:467-539 (N=0, Z=((S1&S2)&mask)==0, C=0, V=0;
      // w=1|2|4|8; preserves PF/AF; zero new wire opcodes via And + RmifNzcv + CarryInvert).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_TestZ>(CN);
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_testz_width", "TestZ");
      const uint8_t TestW = (*W < 4u) ? uint8_t{4u} : *W;
      const uint64_t WMask = WidthMask(*W);
      std::optional<uint8_t> Src1 = TryResolveRegSlot(IR, P->Src1);
      if (!Src1) {
        const auto C1 = TryResolveInlineConst(IR, P->Src1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_testz_src1", "TestZ");
        if (auto E = Emit(Cir3Op::Const, TestW, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C1) & WMask); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "TestZ");
        }
        Src1 = kCir3ScratchSlotA;
      }
      if (const auto C2 = TryResolveInlineConst(IR, P->Src2, Input.EntryRIP)) {
        if (auto E = Emit(Cir3Op::And, TestW, kCir3ScratchSlotA, *Src1, 0u, kCir3FlagImmMode, (*C2) & WMask); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "TestZ");
        }
      } else {
        const auto Src2 = TryResolveRegSlot(IR, P->Src2);
        if (!Src2) return Reject(Input.EntryRIP, "unsupported_testz_src2", "TestZ");
        if (auto E = Emit(Cir3Op::And, TestW, kCir3ScratchSlotA, *Src1, *Src2, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "TestZ");
        }
        if (*W < 4u) {
          if (auto E = Emit(Cir3Op::And, 4u, kCir3ScratchSlotA, kCir3ScratchSlotA, 0u, kCir3FlagImmMode, WMask); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "TestZ");
          }
        }
      }
      const uint8_t BaseFlags = static_cast<uint8_t>(kCir3FlagWriteNZCV | kCir3FlagDiscardDst);
      if (auto E = Emit(Cir3Op::And, TestW, 0u, kCir3ScratchSlotA, kCir3ScratchSlotA, BaseFlags, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "TestZ");
      }
      // Clear N (mask4=0x8, imm=0) so TestZ output is strictly N=0, Z=(res==0), C=0, V=0.
      if (auto E = Emit(Cir3Op::RmifNzcv, 8u, 0u, 0u, 0u, 0x81u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "TestZ");
      }
      // Normalize And's raw !CF=1 to FEX TestZ's raw C=0 polarity (matching OP_TESTNZ).
      if (auto E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "TestZ");
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      LastFlagWasAddOrAnd = false;
      LastFlagWasNarrowSubNZCV = false;
      LastFlagWasNarrowTestNZ = false;
      LastPlainSubRecIdx.reset();
      LastPlainSubDstSlot.reset();
      break;
    }
    case FEXCore::IR::IROps::OP_UMULH:
    case FEXCore::IR::IROps::OP_MULH: {
      // H1 W371: route OP_UMULH/OP_MULH through reachable Cir3Op::Mulh=30u (C1 W210 zero-libcall).
      const bool IsUMulH = (IROp->Op == FEXCore::IR::IROps::OP_UMULH);
      const char* OpName = IsUMulH ? "UMulH" : "MulH";
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      FEXCore::IR::OrderedNodeWrapper S1, S2;
      if (IsUMulH) { const auto* P = IR.GetOp<FEXCore::IR::IROp_UMulH>(CN); S1 = P->Src1; S2 = P->Src2; }
      else { const auto* P = IR.GetOp<FEXCore::IR::IROp_MulH>(CN); S1 = P->Src1; S2 = P->Src2; }
      if (!W || !Dst) return Reject(Input.EntryRIP, "unsupported_mulh_operand", OpName);
      std::optional<uint8_t> Src1 = TryResolveRegSlot(IR, S1);
      if (!Src1) {
        const auto C1 = TryResolveInlineConst(IR, S1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_mulh_src1", OpName);
        if (auto E = Emit(Cir3Op::Const, *W, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C1) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
        Src1 = kCir3ScratchSlotA;
      }
      const uint8_t SignBit = IsUMulH ? 0x00u : 0x20u;
      if (const auto C2 = TryResolveInlineConst(IR, S2, Input.EntryRIP)) {
        if (auto E = Emit(Cir3Op::Mulh, *W, *Dst, *Src1, 0u, static_cast<uint8_t>(SignBit | kCir3FlagImmMode), (*C2) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
      } else {
        const auto Src2 = TryResolveRegSlot(IR, S2);
        if (!Src2) return Reject(Input.EntryRIP, "unsupported_mulh_src2", OpName);
        if (auto E = Emit(Cir3Op::Mulh, *W, *Dst, *Src1, *Src2, SignBit, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
      }
      break;
    }
    case FEXCore::IR::IROps::OP_MUL:
    case FEXCore::IR::IROps::OP_UMUL: {
      // H1 W374: OP_UMUL low half shares exact wrap semantics with Cir3Op::Mul=22u (fm=0x00).
      const bool IsUMul = (IROp->Op == FEXCore::IR::IROps::OP_UMUL);
      const char* OpName = IsUMul ? "UMul" : "Mul";
      const auto S1 = IsUMul ? IR.GetOp<FEXCore::IR::IROp_UMul>(CN)->Src1 : IR.GetOp<FEXCore::IR::IROp_Mul>(CN)->Src1;
      const auto S2 = IsUMul ? IR.GetOp<FEXCore::IR::IROp_UMul>(CN)->Src2 : IR.GetOp<FEXCore::IR::IROp_Mul>(CN)->Src2;
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!W || !Dst) return Reject(Input.EntryRIP, "unsupported_mul_operand", OpName);
      std::optional<uint8_t> Src1 = TryResolveRegSlot(IR, S1);
      if (!Src1) {
        const auto C1 = TryResolveInlineConst(IR, S1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_mul_src1", OpName);
        if (auto E = Emit(Cir3Op::Const, *W, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C1) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
        Src1 = kCir3ScratchSlotA;
      }
      std::optional<uint8_t> Src2 = TryResolveRegSlot(IR, S2);
      if (!Src2) {
        const auto C2 = TryResolveInlineConst(IR, S2, Input.EntryRIP);
        if (!C2) return Reject(Input.EntryRIP, "unsupported_mul_src2", OpName);
        if (auto E = Emit(Cir3Op::Const, *W, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, (*C2) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
        Src2 = kCir3ScratchSlotB;
      }
      if (auto E = Emit(Cir3Op::Mul, *W, *Dst, *Src1, *Src2, 0x00u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_UMULL:
    case FEXCore::IR::IROps::OP_SMULL: {
      // H3 W408: exact match to ALUOps.cpp:991-1002,1085-1101 (32x32->64 widening
      // multiply, zero flags clobbered, zero new wire opcodes via zext/sext + 64-bit Mul).
      const bool IsSigned = (IROp->Op == FEXCore::IR::IROps::OP_SMULL);
      const char* OpName = IsSigned ? "SMull" : "UMull";
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!Dst || IROp->Size != FEXCore::IR::OpSize::i64Bit) {
        return Reject(Input.EntryRIP, "unsupported_mull_operand", OpName);
      }
      const auto S1 = IsSigned ? IR.GetOp<FEXCore::IR::IROp_SMull>(CN)->Src1
                               : IR.GetOp<FEXCore::IR::IROp_UMull>(CN)->Src1;
      const auto S2 = IsSigned ? IR.GetOp<FEXCore::IR::IROp_SMull>(CN)->Src2
                               : IR.GetOp<FEXCore::IR::IROp_UMull>(CN)->Src2;
      auto EmitExt32 = [&](FEXCore::IR::OrderedNodeWrapper Node, uint8_t Scratch) -> std::string {
        if (const auto R = TryResolveRegSlot(IR, Node)) {
          if (IsSigned) {
            return Emit(Cir3Op::Bfe, 8u, Scratch, *R, 0u, static_cast<uint8_t>(kCir3FlagImmMode | kCir3FlagSignExtend), 32u);
          }
          return Emit(Cir3Op::Copy, 4u, Scratch, *R, 0u, 0u, 0u);
        }
        if (const auto C = TryResolveInlineConst(IR, Node, Input.EntryRIP)) {
          const uint64_t Ext = IsSigned
              ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(*C))))
              : ((*C) & 0xffffffffULL);
          return Emit(Cir3Op::Const, 8u, Scratch, 0u, 0u, kCir3FlagImmMode, Ext);
        }
        return "unsupported_mull_src";
      };
      if (auto E = EmitExt32(S1, kCir3ScratchSlotA); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      if (auto E = EmitExt32(S2, kCir3ScratchSlotB); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      if (auto E = Emit(Cir3Op::Mul, 8u, *Dst, kCir3ScratchSlotA, kCir3ScratchSlotB, 0x00u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_ROR: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Ror>(CN);
      const auto NarrowW = (IROp->Size == FEXCore::IR::OpSize::i8Bit) ? std::optional<uint8_t>{1u} :
                           (IROp->Size == FEXCore::IR::OpSize::i16Bit) ? std::optional<uint8_t>{2u} :
                           std::optional<uint8_t>{};
      if (NarrowW) {
        // H1 W381 / C1 W220@861e57c: narrow width=1|2 ROR via RotateNzcv=35u (fm=0x20 ROR | IMM).
        const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
        const auto Src1 = TryResolveRegSlot(IR, P->Src1);
        if (!Dst || !Src1) return Reject(Input.EntryRIP, "unsupported_ror_operand", "Ror");
        if (const auto C2 = TryResolveInlineConst(IR, P->Src2, Input.EntryRIP)) {
          if (auto E = Emit(Cir3Op::RotateNzcv, *NarrowW, *Dst, *Src1, 0u,
                            static_cast<uint8_t>(0x20u | kCir3FlagImmMode), (*C2) & 0x3fu); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "Ror");
          }
        } else {
          const auto Src2 = TryResolveRegSlot(IR, P->Src2);
          if (!Src2) return Reject(Input.EntryRIP, "unsupported_ror_src2", "Ror");
          if (auto E = Emit(Cir3Op::RotateNzcv, *NarrowW, *Dst, *Src1, *Src2, 0x20u, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "Ror");
          }
        }
        // H3 W442: RotateNzcv rejects kCir3FlagWritePF (0x04 -> ERR_BAD_FLAGS_MODE);
        // clear LastFlag* so a subsequent OP_STOREPF emits standalone StorePf instead.
        LastFlagRecIdx.reset();
        LastFlagDstSlot.reset();
        LastFlagWasAddOrAnd = false;
        LastFlagWasNarrowSubNZCV = false;
        LastFlagWasNarrowTestNZ = false;
        break;
      }
      if (auto E = EmitBinaryAlu(IR, CN, IROp, Cir3Op::Ror, P->Src1, P->Src2, 0u, false); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Ror");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_EXTR: {
      // H1 W388 / C1 W228@272f47a3: OP_EXTR(Upper, Lower, LSB) -> Extr(w=4|8, dst, lo, hi, fm=lsb<<2, imm=0).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Extr>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Lo = TryResolveRegSlot(IR, P->Lower);
      const auto Hi = TryResolveRegSlot(IR, P->Upper);
      if (!W || !Dst || !Lo || !Hi) {
        return Reject(Input.EntryRIP, "unsupported_extr_operand", "Extr");
      }
      const uint32_t WBits = static_cast<uint32_t>(*W) * 8u;
      const uint32_t Lsb = static_cast<uint32_t>(P->LSB) & (WBits - 1u);
      if (auto E = Emit(Cir3Op::Extr, *W, *Dst, *Lo, *Hi, static_cast<uint8_t>(Lsb << 2), 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Extr");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_REV: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Rev>(CN);
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = TryResolveRegSlot(IR, P->Src);
      if (!W || (*W != 2u && *W != 4u && *W != 8u) || !Dst || !Src) {
        return Reject(Input.EntryRIP, "unsupported_rev_operand", "Rev");
      }
      if (auto E = Emit(Cir3Op::Rev, *W, *Dst, *Src, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Rev");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_LSHL:
    case FEXCore::IR::IROps::OP_LSHR:
    case FEXCore::IR::IROps::OP_ASHR: {
      Cir3Op ShOp = Cir3Op::Shl; uint8_t ShKindFm = 0x00u; FEXCore::IR::OrderedNodeWrapper S1, S2;
      if (IROp->Op == FEXCore::IR::IROps::OP_LSHL) { const auto* P=IR.GetOp<FEXCore::IR::IROp_Lshl>(CN); ShOp=Cir3Op::Shl; ShKindFm=0x00u; S1=P->Src1; S2=P->Src2; }
      else if (IROp->Op == FEXCore::IR::IROps::OP_LSHR) { const auto* P=IR.GetOp<FEXCore::IR::IROp_Lshr>(CN); ShOp=Cir3Op::Shr; ShKindFm=0x20u; S1=P->Src1; S2=P->Src2; }
      else { const auto* P=IR.GetOp<FEXCore::IR::IROp_Ashr>(CN); ShOp=Cir3Op::Sar; ShKindFm=0x40u; S1=P->Src1; S2=P->Src2; }
      const auto ImmAmt = TryResolveInlineConst(IR, S2, Input.EntryRIP);
      const bool IsImm = ImmAmt.has_value();
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) {
        // H1 W361 / C1 W203 (#4741): narrow width=1|2 shifts use Cir3Op::ShiftNzcv=26u
        // with exact x86 0x1f count mask, cnt==0 flag preservation, and cnt==1 OF.
        uint8_t NW = 0u;
        if (IROp->Size == FEXCore::IR::OpSize::i8Bit) NW = 1u;
        else if (IROp->Size == FEXCore::IR::OpSize::i16Bit) NW = 2u;
        if (NW == 0u) {
          return Reject(Input.EntryRIP, "unsupported_shift_width", std::string(FEXCore::IR::GetName(IROp->Op)));
        }
        const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
        const auto Src1 = TryResolveRegSlot(IR, S1);
        if (!Dst || !Src1) {
          return Reject(Input.EntryRIP, "unsupported_shift_operand", std::string(FEXCore::IR::GetName(IROp->Op)));
        }
        uint8_t FM = ShKindFm;
        uint8_t Src2Slot = 0u;
        uint64_t ImmVal = 0u;
        if (IsImm) {
          FM |= kCir3FlagImmMode;
          ImmVal = (*ImmAmt) & 31u;
        } else {
          const auto S2Slot = TryResolveRegSlot(IR, S2);
          if (!S2Slot) return Reject(Input.EntryRIP, "unsupported_shift_operand", std::string(FEXCore::IR::GetName(IROp->Op)));
          Src2Slot = *S2Slot;
        }
        if (auto E = Emit(Cir3Op::ShiftNzcv, NW, *Dst, *Src1, Src2Slot, FM, ImmVal); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), std::string(FEXCore::IR::GetName(IROp->Op)));
        }
        LastFlagRecIdx = Records.size() - 1u;
        LastFlagDstSlot = *Dst;
        LastFlagWasAddOrAnd = false;
        LastFlagWasNarrowSubNZCV = false;
        LastFlagWasNarrowTestNZ = false;
        if (IsImm && IsShiftFlagPackAhead(OpIdx)) InShiftFlagPack = true;
        ShiftDstSlot = *Dst; ShiftWidth = NW;
        break;
      }
      // H1 W375: only enter shift-flag-pack / write NZCV on immediate shifts when
      // a real [SUBNZCV/XOR/BFE/LOADNZCV/BFI -> STORENZCV] pack actually follows;
      // otherwise emit a pure value shift (fm=0x01) so dead-flag / helper shifts
      // do not reject on following OP_LSHR/OP_ADD/OP_GUESTOPCODE or clobber flags.
      const bool HasPack = IsImm && IsShiftFlagPackAhead(OpIdx);
      const uint8_t ShFlags = (!IsImm || HasPack) ? kCir3FlagWriteNZCV : 0u;
      const bool ShSetsFlag = (!IsImm || HasPack);
      if (auto E = EmitBinaryAlu(IR, CN, IROp, ShOp, S1, S2, ShFlags, ShSetsFlag); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), std::string(FEXCore::IR::GetName(IROp->Op)));
      }
      if (HasPack) {
        InShiftFlagPack = true;
      }
      if (ShOp == Cir3Op::Sar && IsImm && ((*ImmAmt) == (static_cast<uint64_t>(*W) * 8u - 1u))) {
        const auto SarSrc = TryResolveRegSlot(IR, S1);
        const auto SarDst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
        if (SarSrc && SarDst && *SarDst < 64u && *SarSrc != *SarDst) {
          SlotHasSignExt[*SarDst] = true;
          SlotSignExtSrc[*SarDst] = {*SarSrc, *W};
        }
      }
      if (ShSetsFlag) {
        ShiftDstSlot = LastFlagDstSlot;
        ShiftWidth = *W;
      }
      break;
    }
    case FEXCore::IR::IROps::OP_RMIFNZCV: {
      // H1 W386 / C1 W225: exact Wafex FlagOps.cpp:489-535 lowering (closes 180 RmifNZCV chains!).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_RmifNZCV>(CN);
      const uint8_t Mask4 = static_cast<uint8_t>(P->Mask & 0x0fu);
      if (Mask4 == 0u) break; // no-op per FlagOps.cpp:493
      const uint8_t Rot = static_cast<uint8_t>(P->Rotate & 63u);
      const uint8_t BaseFm = static_cast<uint8_t>(Mask4 << 4);
      if (P->Src.IsInvalid()) {
        // Clear masked NZCV bits (imm=0, fm=(mask4<<4)|IMM).
        if (auto E = Emit(Cir3Op::RmifNzcv, 8u, 0u, 0u, Rot, static_cast<uint8_t>(BaseFm | kCir3FlagImmMode), 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "RmifNZCV");
        }
        break;
      }
      if (const auto C = TryResolveInlineConst(IR, P->Src, Input.EntryRIP)) {
        if (auto E = Emit(Cir3Op::RmifNzcv, 8u, 0u, 0u, Rot, static_cast<uint8_t>(BaseFm | kCir3FlagImmMode), *C); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "RmifNZCV");
        }
        break;
      }
      const auto Src = TryResolveRegSlot(IR, P->Src);
      if (!Src) return Reject(Input.EntryRIP, "unsupported_rmif_src", "RmifNZCV");
      if (auto E = Emit(Cir3Op::RmifNzcv, 8u, 0u, *Src, Rot, BaseFm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "RmifNZCV");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_SETSMALLNZV: {
      // H1 W394 / FlagOps.cpp:534-584: exact 8/16-bit SETF8/SETF16 lowering using 8 existing
      // CIR3 records (zero new wire opcodes). Preserves C, PF, AF; sets exact N, Z, V:
      //   N = bit(W-1), Z = ((Src & LowMask) == 0), V = bit(W) ^ bit(W-1).
      if (IROp->Size != FEXCore::IR::OpSize::i8Bit && IROp->Size != FEXCore::IR::OpSize::i16Bit) {
        return Reject(Input.EntryRIP, "unsupported_setsmallnzv_width", "SetSmallNZV");
      }
      const auto* P = IR.GetOp<FEXCore::IR::IROp_SetSmallNZV>(CN);
      const uint32_t W = (IROp->Size == FEXCore::IR::OpSize::i8Bit) ? 8u : 16u;
      const uint64_t LowMask = (1ULL << W) - 1ULL;
      const auto Src = TryResolveRegSlot(IR, P->Src);
      if (!Src) return Reject(Input.EntryRIP, "unsupported_setsmallnzv_operand", "SetSmallNZV");
      // N (bit 31 -> nzcv bit 3, mask4=0x08 -> fm=0x80)
      if (auto E = Emit(Cir3Op::RmifNzcv, 8u, 0u, *Src, static_cast<uint8_t>(W - 4u), 0x80u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "SetSmallNZV");
      }
      // Z (clz32(Src & LowMask) == 32 -> bit 5 set -> rot right 3 -> nzcv bit 2, fm=0x40)
      if (auto E = Emit(Cir3Op::And, 4u, kCir3ScratchSlotA, *Src, 0u, kCir3FlagImmMode, LowMask); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "SetSmallNZV");
      }
      if (auto E = Emit(Cir3Op::Clz, 4u, kCir3ScratchSlotA, kCir3ScratchSlotA, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "SetSmallNZV");
      }
      if (auto E = Emit(Cir3Op::RmifNzcv, 8u, 0u, kCir3ScratchSlotA, 3u, 0x40u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "SetSmallNZV");
      }
      // V (bit(W) ^ bit(W-1) -> nzcv bit 0, mask4=0x01 -> fm=0x10)
      if (auto E = Emit(Cir3Op::Shr, 4u, kCir3ScratchSlotA, *Src, 0u, kCir3FlagImmMode, W); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "SetSmallNZV");
      }
      if (auto E = Emit(Cir3Op::Shr, 4u, kCir3ScratchSlotB, *Src, 0u, kCir3FlagImmMode, W - 1u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "SetSmallNZV");
      }
      if (auto E = Emit(Cir3Op::Xor, 4u, kCir3ScratchSlotA, kCir3ScratchSlotA, kCir3ScratchSlotB, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "SetSmallNZV");
      }
      if (auto E = Emit(Cir3Op::RmifNzcv, 8u, 0u, kCir3ScratchSlotA, 0u, 0x10u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "SetSmallNZV");
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      LastFlagWasAddOrAnd = false;
      LastFlagWasNarrowSubNZCV = false;
      LastFlagWasNarrowTestNZ = false;
      LastPlainSubRecIdx.reset();
      LastPlainSubDstSlot.reset();
      break;
    }
    case FEXCore::IR::IROps::OP_CARRYINVERT: {
      // H1 W385 / C1 W224: elide exit RectifyCarryInvert(true) paired with OP_ADCWITHFLAGS;
      // otherwise emit Cir3Op::CarryInvert=37u (nzcv ^= 0x20000000, PF/AF untouched).
      if (PendingAdcExitCarryInvert) {
        PendingAdcExitCarryInvert = false;
        break;
      }
      if (!Records.empty() && Records.back().Op == static_cast<uint8_t>(Cir3Op::CarryInvert)) {
        Records.pop_back();
      } else if (auto E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "CarryInvert");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_LOADNZCV: {
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!Dst) return Reject(Input.EntryRIP, "unsupported_load_nzcv_dst", "LoadNZCV");
      if (LastFlagWasAddOrAnd) {
        CarryInvertReg = static_cast<uint8_t>(FEXCore::IR::PhysicalRegister(CN).Reg);
        CarryInvertSlot = *Dst;
        CarryInvertXorSlot.reset();
        CarryInvertFlipped = false;
      } else {
        if (auto E = Emit(Cir3Op::LoadNzcv, 4u, *Dst, 0u, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "LoadNZCV");
        }
      }
      break;
    }
    case FEXCore::IR::IROps::OP_LOADPF:
    case FEXCore::IR::IROps::OP_LOADAF: {
      const bool IsPf = (IROp->Op == FEXCore::IR::IROps::OP_LOADPF);
      const char* OpName = IsPf ? "LoadPF" : "LoadAF";
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!W || *W == 2u || !Dst) return Reject(Input.EntryRIP, "unsupported_load_pf_af", OpName);
      if (auto E = Emit(IsPf ? Cir3Op::LoadPf : Cir3Op::LoadAf, *W, *Dst, 0u, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      LastFlagWasAddOrAnd = false;
      LastFlagWasNarrowSubNZCV = false;
      LastFlagWasNarrowTestNZ = false;
      break;
    }
    case FEXCore::IR::IROps::OP_SHIFTFLAGS: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_ShiftFlags>(CN);
      const auto W = MemSizeToWidth(P->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!W || !Dst || IROp->Size != FEXCore::IR::OpSize::i64Bit) {
        return Reject(Input.EntryRIP, "unsupported_shiftflags", "ShiftFlags");
      }
      uint8_t KindFm = 0x00u;
      switch (P->Shift) {
      case FEXCore::IR::ShiftType::LSL: KindFm = 0x00u; break;
      case FEXCore::IR::ShiftType::LSR: KindFm = 0x20u; break;
      case FEXCore::IR::ShiftType::ASR: KindFm = 0x40u; break;
      default: return Reject(Input.EntryRIP, "unsupported_shiftflags_type", "ShiftFlags");
      }
      const uint8_t ConstW = (*W < 4u) ? uint8_t{4u} : *W;
      std::optional<uint8_t> Src1 = TryResolveRegSlot(IR, P->Src1);
      if (!Src1) {
        const auto C1 = TryResolveInlineConst(IR, P->Src1, Input.EntryRIP);
        if (!C1 || !Emit(Cir3Op::Const, ConstW, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C1) & WidthMask(*W)).empty()) {
          return Reject(Input.EntryRIP, "unsupported_shiftflags_src1", "ShiftFlags");
        }
        Src1 = kCir3ScratchSlotA;
      }
      std::optional<uint8_t> PfSlot = TryResolveRegSlot(IR, P->PFInput);
      if (!PfSlot) {
        const auto CPf = TryResolveInlineConst(IR, P->PFInput, Input.EntryRIP);
        if (!CPf || !Emit(Cir3Op::Const, 8u, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, *CPf).empty()) {
          return Reject(Input.EntryRIP, "unsupported_shiftflags_pf", "ShiftFlags");
        }
        PfSlot = kCir3ScratchSlotB;
      }
      const auto ResSlot = TryResolveRegSlot(IR, P->Result);
      if (!ResSlot) {
        return Reject(Input.EntryRIP, "unsupported_shiftflags_result", "ShiftFlags");
      }
      if (!UseTemp(*Src1) || !UseTemp(*PfSlot) || !UseTemp(*ResSlot)) {
        return Reject(Input.EntryRIP, "undef_temp_shiftflags", "ShiftFlags");
      }
      uint8_t Fm = static_cast<uint8_t>(KindFm | (P->InvertCF ? 0x02u : 0x00u));
      uint8_t Src2Slot = 0u;
      uint64_t ImmVal = 0u;
      if (const auto ImmCnt = TryResolveInlineConst(IR, P->Src2, Input.EntryRIP)) {
        Fm |= kCir3FlagImmMode;
        ImmVal = (*ImmCnt) & ((*W == 8u) ? 63ULL : 31ULL);
      } else {
        const auto CntSlot = TryResolveRegSlot(IR, P->Src2);
        if (!CntSlot || !UseTemp(*CntSlot)) {
          return Reject(Input.EntryRIP, "unsupported_shiftflags_count", "ShiftFlags");
        }
        Src2Slot = *CntSlot;
      }
      if (Records.size() >= kCir3MaxRecords) {
        return Reject(Input.EntryRIP, "record_count_overflow", "ShiftFlags");
      }
      Cir3Record Rec;
      Rec.Op = static_cast<uint8_t>(Cir3Op::ShiftFlags);
      Rec.Width = *W;
      Rec.Dst = *Dst;
      Rec.Src = *Src1;
      Rec.Src2 = Src2Slot;
      Rec.FlagsMode = Fm;
      Rec.Reserved = static_cast<uint16_t>((static_cast<uint16_t>(*ResSlot) << 8) | static_cast<uint16_t>(*PfSlot));
      Rec.Imm = ImmVal;
      Records.push_back(Rec);
      if (IsTempSlot(*Dst)) DefinedTempMask |= TempBit(*Dst);
      InvalidateWrittenSlot(*Dst);
      LastLoadRecIdx.reset();
      LastLoadDstSlot.reset();
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      LastFlagWasAddOrAnd = false;
      LastFlagWasNarrowSubNZCV = false;
      LastFlagWasNarrowTestNZ = false;
      break;
    }
    case FEXCore::IR::IROps::OP_ROTATEFLAGS: {
      // H3 W409: exact match to ShiftFlagOps.cpp:215-270 (w=1|2|4|8, preserves N/Z/PF/AF,
      // updates only CF and OF for nonzero masked counts; zero-emit for const count 0).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_RotateFlags>(CN);
      const auto W = MemSizeToWidth(P->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_rotateflags_width", "RotateFlags");
      const uint64_t CntMask = (*W == 8u) ? 63ULL : 31ULL;
      uint8_t Fm = P->Left ? 0x00u : 0x20u;
      uint8_t Src2Slot = 0u;
      uint64_t ImmVal = 0u;
      if (const auto CntC = TryResolveInlineConst(IR, P->Shift, Input.EntryRIP)) {
        const uint64_t Masked = (*CntC) & CntMask;
        if (Masked == 0u) {
          break;
        }
        Fm |= kCir3FlagImmMode;
        ImmVal = Masked;
      } else {
        const auto CntSlot = TryResolveRegSlot(IR, P->Shift);
        if (!CntSlot) return Reject(Input.EntryRIP, "unsupported_rotateflags_count", "RotateFlags");
        Src2Slot = *CntSlot;
      }
      auto ResSlot = TryResolveRegSlot(IR, P->Result);
      if (!ResSlot) {
        const auto CR = TryResolveInlineConst(IR, P->Result, Input.EntryRIP);
        if (!CR) return Reject(Input.EntryRIP, "unsupported_rotateflags_result", "RotateFlags");
        const uint8_t CW = (*W < 4u) ? uint8_t{4u} : *W;
        if (auto E = Emit(Cir3Op::Const, CW, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*CR) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "RotateFlags");
        }
        ResSlot = kCir3ScratchSlotA;
      }
      if (auto E = Emit(Cir3Op::RotateFlags, *W, 0u, *ResSlot, Src2Slot, Fm, ImmVal); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "RotateFlags");
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      LastFlagWasAddOrAnd = false;
      LastFlagWasNarrowSubNZCV = false;
      LastFlagWasNarrowTestNZ = false;
      LastPlainSubRecIdx.reset();
      LastPlainSubDstSlot.reset();
      break;
    }
    case FEXCore::IR::IROps::OP_FENCE: {
      // H3 W410: single-threaded ColdIR executes Phase 2/3 atomically; valid fences are no-ops.
      const auto* F = IR.GetOp<FEXCore::IR::IROp_Fence>(CN);
      switch (F->Fence) {
      case FEXCore::IR::FenceType::Load:
      case FEXCore::IR::FenceType::Store:
      case FEXCore::IR::FenceType::LoadStore:
      case FEXCore::IR::FenceType::Inst:
        break;
      default:
        return Reject(Input.EntryRIP, "unsupported_fence_type", "Fence");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_ATOMICSWAP:
    case FEXCore::IR::IROps::OP_ATOMICFETCHADD:
    case FEXCore::IR::IROps::OP_ATOMICFETCHSUB:
    case FEXCore::IR::IROps::OP_ATOMICFETCHAND:
    case FEXCore::IR::IROps::OP_ATOMICFETCHOR:
    case FEXCore::IR::IROps::OP_ATOMICFETCHXOR:
    case FEXCore::IR::IROps::OP_ATOMICFETCHCLR:
    case FEXCore::IR::IROps::OP_ATOMICFETCHNEG: {
      // H3 W410: exact match to AtomicOps.cpp + GuestMemoryOps.cpp:1210-1400.
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!W || !Dst) return Reject(Input.EntryRIP, "unsupported_atomic_operand", "AtomicRmw");
      uint8_t Kind = 0u;
      FEXCore::IR::OrderedNodeWrapper Addr {}, Val {};
      bool HasVal = true;
      const char* OpName = "AtomicRmw";
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_ATOMICSWAP: {
        const auto* A = IR.GetOp<FEXCore::IR::IROp_AtomicSwap>(CN);
        Kind = 0u; Addr = A->Addr; Val = A->Value; OpName = "AtomicSwap"; break;
      }
      case FEXCore::IR::IROps::OP_ATOMICFETCHADD: {
        const auto* A = IR.GetOp<FEXCore::IR::IROp_AtomicFetchAdd>(CN);
        Kind = 1u; Addr = A->Addr; Val = A->Value; OpName = "AtomicFetchAdd"; break;
      }
      case FEXCore::IR::IROps::OP_ATOMICFETCHSUB: {
        const auto* A = IR.GetOp<FEXCore::IR::IROp_AtomicFetchSub>(CN);
        Kind = 2u; Addr = A->Addr; Val = A->Value; OpName = "AtomicFetchSub"; break;
      }
      case FEXCore::IR::IROps::OP_ATOMICFETCHAND: {
        const auto* A = IR.GetOp<FEXCore::IR::IROp_AtomicFetchAnd>(CN);
        Kind = 3u; Addr = A->Addr; Val = A->Value; OpName = "AtomicFetchAnd"; break;
      }
      case FEXCore::IR::IROps::OP_ATOMICFETCHOR: {
        const auto* A = IR.GetOp<FEXCore::IR::IROp_AtomicFetchOr>(CN);
        Kind = 4u; Addr = A->Addr; Val = A->Value; OpName = "AtomicFetchOr"; break;
      }
      case FEXCore::IR::IROps::OP_ATOMICFETCHXOR: {
        const auto* A = IR.GetOp<FEXCore::IR::IROp_AtomicFetchXor>(CN);
        Kind = 5u; Addr = A->Addr; Val = A->Value; OpName = "AtomicFetchXor"; break;
      }
      case FEXCore::IR::IROps::OP_ATOMICFETCHCLR: {
        const auto* A = IR.GetOp<FEXCore::IR::IROp_AtomicFetchCLR>(CN);
        Kind = 6u; Addr = A->Addr; Val = A->Value; OpName = "AtomicFetchCLR"; break;
      }
      case FEXCore::IR::IROps::OP_ATOMICFETCHNEG: {
        const auto* A = IR.GetOp<FEXCore::IR::IROp_AtomicFetchNeg>(CN);
        Kind = 7u; Addr = A->Addr; HasVal = false; OpName = "AtomicFetchNeg"; break;
      }
      default:
        return Reject(Input.EntryRIP, "unsupported_atomic_op", OpName);
      }
      const auto Base = TryResolveRegSlot(IR, Addr);
      if (!Base || !UseTemp(*Base)) return Reject(Input.EntryRIP, "unsupported_atomic_addr", OpName);
      uint8_t Fm = static_cast<uint8_t>(Kind << 4);
      uint8_t Src2Slot = 0u;
      uint64_t ImmVal = 0u;
      if (HasVal) {
        if (const auto ValSlot = TryResolveRegSlot(IR, Val)) {
          if (!UseTemp(*ValSlot)) return Reject(Input.EntryRIP, "undef_temp_src2", OpName);
          Src2Slot = *ValSlot;
        } else if (const auto ValC = TryResolveInlineConst(IR, Val, Input.EntryRIP)) {
          Fm |= kCir3FlagImmMode;
          ImmVal = (*ValC) & WidthMask(*W);
        } else {
          return Reject(Input.EntryRIP, "unsupported_atomic_value", OpName);
        }
      }
      if (TotalStores >= kCir3MaxStores) return Reject(Input.EntryRIP, "multiple_stores_unsupported", OpName);
      if (PendingAfHelper &&
          (*Dst == PendingAfHelper->Src1 || (!PendingAfHelper->IsNot && *Dst == PendingAfHelper->Src2))) {
        if (Records.size() + 1u >= kCir3MaxRecords) return Reject(Input.EntryRIP, "record_count_overflow", OpName);
        const auto H = *PendingAfHelper;
        PendingAfHelper.reset();
        if (H.IsNot) {
          Records.push_back(Cir3Record{static_cast<uint8_t>(Cir3Op::Not), 4u, H.Slot, H.Src1, 0u, 0u, 0u, 0u});
        } else {
          Records.push_back(Cir3Record{static_cast<uint8_t>(Cir3Op::Xor), 4u, H.Slot, H.Src1, H.Src2, 0u, 0u, 0u});
        }
        if (IsTempSlot(H.Slot)) DefinedTempMask |= TempBit(H.Slot);
        InvalidateWrittenSlot(H.Slot);
      }
      if (Records.size() >= kCir3MaxRecords) return Reject(Input.EntryRIP, "record_count_overflow", OpName);
      Cir3Record Rec;
      Rec.Op = static_cast<uint8_t>(Cir3Op::AtomicRmw);
      Rec.Width = *W;
      Rec.Dst = *Dst;
      Rec.Src = *Base;
      Rec.Src2 = Src2Slot;
      Rec.FlagsMode = Fm;
      Rec.Reserved = 0u;
      Rec.Imm = ImmVal;
      Records.push_back(Rec);
      if (AllowMultiBlock) B.HasLoadOrRet = true;
      SawStore = true;
      ++TotalStores;
      if (IsTempSlot(*Dst)) DefinedTempMask |= TempBit(*Dst);
      InvalidateWrittenSlot(*Dst);
      LastLoadRecIdx.reset();
      LastLoadDstSlot.reset();
      break;
    }
    case FEXCore::IR::IROps::OP_CAS: {
      // H3 W410: exact match to AtomicOps.cpp + GuestMemoryOps.cpp:1210-1400.
      const auto* C = IR.GetOp<FEXCore::IR::IROp_CAS>(CN);
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Base = TryResolveRegSlot(IR, C->Addr);
      if (!W || !Dst || !Base || !UseTemp(*Base)) {
        return Reject(Input.EntryRIP, "unsupported_cas_operand", "CAS");
      }
      auto ExpSlot = TryResolveRegSlot(IR, C->Expected);
      if (ExpSlot) {
        if (!UseTemp(*ExpSlot)) return Reject(Input.EntryRIP, "undef_temp_expected", "CAS");
      } else {
        const auto ExpC = TryResolveInlineConst(IR, C->Expected, Input.EntryRIP);
        if (!ExpC) return Reject(Input.EntryRIP, "unsupported_cas_expected", "CAS");
        const uint8_t CW = (*W < 4u) ? uint8_t{4u} : *W;
        if (auto E = Emit(Cir3Op::Const, CW, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*ExpC) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "CAS");
        }
        ExpSlot = kCir3ScratchSlotA;
      }
      uint8_t Fm = 0u;
      uint8_t DesSlot = 0u;
      uint64_t ImmVal = 0u;
      if (const auto DS = TryResolveRegSlot(IR, C->Desired)) {
        if (!UseTemp(*DS)) return Reject(Input.EntryRIP, "undef_temp_desired", "CAS");
        DesSlot = *DS;
      } else if (const auto DC = TryResolveInlineConst(IR, C->Desired, Input.EntryRIP)) {
        Fm = kCir3FlagImmMode;
        ImmVal = (*DC) & WidthMask(*W);
      } else {
        return Reject(Input.EntryRIP, "unsupported_cas_desired", "CAS");
      }
      if (TotalStores >= kCir3MaxStores) return Reject(Input.EntryRIP, "multiple_stores_unsupported", "CAS");
      if (PendingAfHelper &&
          (*Dst == PendingAfHelper->Src1 || (!PendingAfHelper->IsNot && *Dst == PendingAfHelper->Src2))) {
        if (Records.size() + 1u >= kCir3MaxRecords) return Reject(Input.EntryRIP, "record_count_overflow", "CAS");
        const auto H = *PendingAfHelper;
        PendingAfHelper.reset();
        if (H.IsNot) {
          Records.push_back(Cir3Record{static_cast<uint8_t>(Cir3Op::Not), 4u, H.Slot, H.Src1, 0u, 0u, 0u, 0u});
        } else {
          Records.push_back(Cir3Record{static_cast<uint8_t>(Cir3Op::Xor), 4u, H.Slot, H.Src1, H.Src2, 0u, 0u, 0u});
        }
        if (IsTempSlot(H.Slot)) DefinedTempMask |= TempBit(H.Slot);
        InvalidateWrittenSlot(H.Slot);
      }
      if (Records.size() >= kCir3MaxRecords) return Reject(Input.EntryRIP, "record_count_overflow", "CAS");
      Cir3Record Rec;
      Rec.Op = static_cast<uint8_t>(Cir3Op::Cas);
      Rec.Width = *W;
      Rec.Dst = *Dst;
      Rec.Src = *Base;
      Rec.Src2 = DesSlot;
      Rec.FlagsMode = Fm;
      Rec.Reserved = static_cast<uint16_t>(*ExpSlot);
      Rec.Imm = ImmVal;
      Records.push_back(Rec);
      if (AllowMultiBlock) B.HasLoadOrRet = true;
      SawStore = true;
      ++TotalStores;
      if (IsTempSlot(*Dst)) DefinedTempMask |= TempBit(*Dst);
      InvalidateWrittenSlot(*Dst);
      LastLoadRecIdx.reset();
      LastLoadDstSlot.reset();
      break;
    }
    case FEXCore::IR::IROps::OP_MASKGENERATEFROMBITWIDTH: {
      // H3 W409: constant-width lowering matching BitManipulationOps.cpp:177-201
      // (zero flags clobbered; dynamic register width deferred cleanly).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_MaskGenerateFromBitWidth>(CN);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!Dst || IROp->Size != FEXCore::IR::OpSize::i64Bit) {
        return Reject(Input.EntryRIP, "unsupported_maskgen_operand", "MaskGenerateFromBitWidth");
      }
      const auto BW = TryResolveInlineConst(IR, P->BitWidth, Input.EntryRIP);
      if (!BW) {
        return Reject(Input.EntryRIP, "dynamic_maskgen_unsupported", "MaskGenerateFromBitWidth");
      }
      const uint64_t Mask = (*BW == 0u) ? ~0ULL : ((~0ULL << ((*BW) & 63u)) ^ ~0ULL);
      if (auto E = Emit(Cir3Op::Const, 8u, *Dst, 0u, 0u, kCir3FlagImmMode, Mask); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "MaskGenerateFromBitWidth");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_CONDSUBNZCV:
    case FEXCore::IR::IROps::OP_CONDADDNZCV: {
      const bool IsSub = (IROp->Op == FEXCore::IR::IROps::OP_CONDSUBNZCV);
      const char* OpName = IsSub ? "CondSubNZCV" : "CondAddNZCV";
      FEXCore::IR::OrderedNodeWrapper Src1W, Src2W;
      FEXCore::IR::CondClass CondC;
      uint8_t FalseN = 0u;
      if (IsSub) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_CondSubNZCV>(CN);
        Src1W = P->Src1; Src2W = P->Src2; CondC = P->Cond; FalseN = P->FalseNZCV;
      } else {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_CondAddNZCV>(CN);
        Src1W = P->Src1; Src2W = P->Src2; CondC = P->Cond; FalseN = P->FalseNZCV;
      }
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Jcc = MapCondClassToX86Jcc(CondC);
      if (!W || !Jcc || *Jcc == 10u || *Jcc == 11u) {
        return Reject(Input.EntryRIP, "unsupported_cond_addsub_nzcv", OpName);
      }
      const uint8_t ConstW = (*W < 4u) ? uint8_t{4u} : *W;
      std::optional<uint8_t> Src1 = TryResolveRegSlot(IR, Src1W);
      if (!Src1) {
        const auto C1 = TryResolveInlineConst(IR, Src1W, Input.EntryRIP);
        if (!C1 || !Emit(Cir3Op::Const, ConstW, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C1) & WidthMask(*W)).empty()) {
          return Reject(Input.EntryRIP, "unsupported_cond_addsub_src1", OpName);
        }
        Src1 = kCir3ScratchSlotA;
      }
      if (!UseTemp(*Src1)) {
        return Reject(Input.EntryRIP, "undef_temp_cond_addsub", OpName);
      }
      uint8_t Fm = static_cast<uint8_t>((*Jcc) << 4);
      uint8_t Src2Slot = 0u;
      uint64_t ImmVal = 0u;
      if (const auto C2 = TryResolveInlineConst(IR, Src2W, Input.EntryRIP)) {
        Fm |= kCir3FlagImmMode;
        ImmVal = (*C2) & WidthMask(*W);
      } else {
        const auto S2 = TryResolveRegSlot(IR, Src2W);
        if (!S2 || !UseTemp(*S2)) {
          return Reject(Input.EntryRIP, "unsupported_cond_addsub_src2", OpName);
        }
        Src2Slot = *S2;
      }
      if (Records.size() >= kCir3MaxRecords) {
        return Reject(Input.EntryRIP, "record_count_overflow", OpName);
      }
      Cir3Record Rec;
      Rec.Op = static_cast<uint8_t>(IsSub ? Cir3Op::CondSubNZCV : Cir3Op::CondAddNZCV);
      Rec.Width = *W;
      Rec.Dst = 0u;
      Rec.Src = *Src1;
      Rec.Src2 = Src2Slot;
      Rec.FlagsMode = Fm;
      Rec.Reserved = static_cast<uint16_t>(FalseN & 0x0fu);
      Rec.Imm = ImmVal;
      Records.push_back(Rec);
      LastLoadRecIdx.reset();
      LastLoadDstSlot.reset();
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      LastFlagWasAddOrAnd = false;
      LastFlagWasNarrowSubNZCV = false;
      LastFlagWasNarrowTestNZ = false;
      break;
    }
    case FEXCore::IR::IROps::OP_LOADDF: {
      // H1 W376 / C1 W216: C1 OP_LOAD_CTX_FIELD(fm=0) returns DF in {0,1};
      // FEX OP_LOADDF (ALUOps.cpp:398) returns sign-extended flags[10] in {+1,-1}.
      // Compute Dst = 1 - (df << 1) using zero-flag ops: exact +1 (DF=0) / -1 (DF=1).
      if (IROp->Size != FEXCore::IR::OpSize::i64Bit) {
        return Reject(Input.EntryRIP, "unsupported_loaddf_width", "LoadDF");
      }
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!Dst) return Reject(Input.EntryRIP, "unsupported_loaddf_dst", "LoadDF");
      if (auto E = Emit(Cir3Op::LoadCtxField, 8u, kCir3ScratchSlotA, 0u, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "LoadDF");
      }
      if (auto E = Emit(Cir3Op::Shl, 8u, kCir3ScratchSlotA, kCir3ScratchSlotA, 0u, kCir3FlagImmMode, 1u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "LoadDF");
      }
      if (auto E = Emit(Cir3Op::Const, 8u, *Dst, 0u, 0u, kCir3FlagImmMode, 1u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "LoadDF");
      }
      if (auto E = Emit(Cir3Op::Sub, 8u, *Dst, *Dst, kCir3ScratchSlotA, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "LoadDF");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_LOADCONTEXT:
    case FEXCore::IR::IROps::OP_LOADCONTEXTINDEXED:
    case FEXCore::IR::IROps::OP_LOADCONTEXTPAIR: {
      // H1 W376/W382 / C1 W216 / H3 W428: strict read-only allowlist (DF, MXCSR, FCW, AbridgedFTW, FSBase, GSBase).
      auto IsAllowlistedCtx = [](FEXCore::IR::RegClass Cls, FEXCore::IR::OpSize Sz, uint32_t Off) noexcept -> bool {
        if (Cls != FEXCore::IR::RegClass::GPR) return false;
        if (Sz == FEXCore::IR::OpSize::i8Bit &&
            Off == static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_DF_RAW_LOC]))) {
          return true;
        }
        if (Sz == FEXCore::IR::OpSize::i32Bit &&
            Off == static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr))) {
          return true;
        }
        if (Sz == FEXCore::IR::OpSize::i16Bit &&
            Off == static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, State.FCW))) {
          return true;
        }
        if (Sz == FEXCore::IR::OpSize::i8Bit &&
            Off == static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, State.AbridgedFTW))) {
          return true;
        }
        if (Sz == FEXCore::IR::OpSize::i64Bit &&
            (Off == static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, State.fs_cached)) ||
             Off == static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, State.gs_cached)))) {
          return true;
        }
        return false;
      };
      auto EmitAllowlistedCtx = [&](uint8_t DstSlot, FEXCore::IR::OpSize Sz, uint32_t Off) -> std::string {
        if (Sz == FEXCore::IR::OpSize::i8Bit &&
            Off == static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_DF_RAW_LOC]))) {
          if (auto E = Emit(Cir3Op::LoadCtxField, 8u, kCir3ScratchSlotA, 0u, 0u, 0u, 0u); !E.empty()) return E;
          if (auto E = Emit(Cir3Op::Shl, 8u, kCir3ScratchSlotA, kCir3ScratchSlotA, 0u, kCir3FlagImmMode, 1u); !E.empty()) return E;
          if (auto E = Emit(Cir3Op::Const, 8u, DstSlot, 0u, 0u, kCir3FlagImmMode, 1u); !E.empty()) return E;
          return Emit(Cir3Op::Sub, 8u, DstSlot, DstSlot, kCir3ScratchSlotA, 0u, 0u);
        }
        if (Sz == FEXCore::IR::OpSize::i32Bit &&
            Off == static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr))) {
          return Emit(Cir3Op::LoadCtxField, 4u, DstSlot, 0u, 0u, 3u, 0u);
        }
        if (Sz == FEXCore::IR::OpSize::i16Bit &&
            Off == static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, State.FCW))) {
          return Emit(Cir3Op::LoadCtxField, 2u, DstSlot, 0u, 0u, 4u, 0u);
        }
        if (Sz == FEXCore::IR::OpSize::i8Bit &&
            Off == static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, State.AbridgedFTW))) {
          if (auto E = Emit(Cir3Op::LoadCtxField, 2u, DstSlot, 0u, 0u, 5u, 0u); !E.empty()) return E;
          return Emit(Cir3Op::And, 4u, DstSlot, DstSlot, 0u, kCir3FlagImmMode, 0xffu);
        }
        const uint8_t FieldMode =
            (Off == static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, State.fs_cached))) ? 1u : 2u;
        return Emit(Cir3Op::LoadCtxField, 8u, DstSlot, 0u, 0u, FieldMode, 0u);
      };
      if (IROp->Op == FEXCore::IR::IROps::OP_LOADCONTEXT) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_LoadContext>(CN);
        const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
        if (!Dst || P->Offset < 0 || !IsAllowlistedCtx(P->Class, IROp->Size, static_cast<uint32_t>(P->Offset))) {
          return Reject(Input.EntryRIP, "unsupported_ir_op", "LoadContext");
        }
        if (auto E = EmitAllowlistedCtx(*Dst, IROp->Size, static_cast<uint32_t>(P->Offset)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "LoadContext");
        }
      } else if (IROp->Op == FEXCore::IR::IROps::OP_LOADCONTEXTINDEXED) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_LoadContextIndexed>(CN);
        const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
        const auto IdxC = TryResolveInlineConst(IR, P->Index, Input.EntryRIP);
        if (!Dst || !IdxC) {
          return Reject(Input.EntryRIP, "unsupported_ir_op", "LoadContextIndexed");
        }
        const uint64_t Stride = static_cast<uint64_t>(P->Stride);
        const uint64_t Base = static_cast<uint64_t>(P->BaseOffset);
        if (Stride != 0u && *IdxC > (UINT64_MAX - Base) / Stride) {
          return Reject(Input.EntryRIP, "unsupported_ir_op", "LoadContextIndexed");
        }
        const uint64_t Eff = Base + (*IdxC) * Stride;
        if (Eff > UINT32_MAX || !IsAllowlistedCtx(P->Class, IROp->Size, static_cast<uint32_t>(Eff))) {
          return Reject(Input.EntryRIP, "unsupported_ir_op", "LoadContextIndexed");
        }
        if (auto E = EmitAllowlistedCtx(*Dst, IROp->Size, static_cast<uint32_t>(Eff)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "LoadContextIndexed");
        }
      } else {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_LoadContextPair>(CN);
        const auto W = MemSizeToWidth(IROp->Size);
        const auto Out1 = TryResolveRegSlot(IR, P->OutValue1);
        const auto Out2 = TryResolveRegSlot(IR, P->OutValue2);
        if (!W || !Out1 || !Out2 || *Out1 == *Out2 ||
            static_cast<uint64_t>(P->Offset) + static_cast<uint64_t>(*W) > UINT32_MAX ||
            !IsAllowlistedCtx(P->Class, IROp->Size, P->Offset) ||
            !IsAllowlistedCtx(P->Class, IROp->Size, P->Offset + static_cast<uint32_t>(*W))) {
          return Reject(Input.EntryRIP, "unsupported_ir_op", "LoadContextPair");
        }
        if (auto E = EmitAllowlistedCtx(*Out1, IROp->Size, P->Offset); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "LoadContextPair");
        }
        if (auto E = EmitAllowlistedCtx(*Out2, IROp->Size, P->Offset + static_cast<uint32_t>(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "LoadContextPair");
        }
      }
      break;
    }
    case FEXCore::IR::IROps::OP_DIV:
    case FEXCore::IR::IROps::OP_UDIV: {
      // H1 W377 / C1 W217 / H3 W427 / H3 W428: wire Cir3Op::DivRem=33u (fail-closed #DE -> ERR_DIV_FAULT=30).
      // Both UDIV and signed DIV support live Upper (reg or inline const via ScratchB) with fm|=0x80 and Reserved=UpSlot.
      const bool IsSigned = (IROp->Op == FEXCore::IR::IROps::OP_DIV);
      const char* OpName = IsSigned ? "Div" : "UDiv";
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_div_width", OpName);
      const auto LowerW = IsSigned ? IR.GetOp<FEXCore::IR::IROp_Div>(CN)->Lower : IR.GetOp<FEXCore::IR::IROp_UDiv>(CN)->Lower;
      const auto UpperW = IsSigned ? IR.GetOp<FEXCore::IR::IROp_Div>(CN)->Upper : IR.GetOp<FEXCore::IR::IROp_UDiv>(CN)->Upper;
      const auto DivW = IsSigned ? IR.GetOp<FEXCore::IR::IROp_Div>(CN)->Divisor : IR.GetOp<FEXCore::IR::IROp_UDiv>(CN)->Divisor;
      const auto OutQW = IsSigned ? IR.GetOp<FEXCore::IR::IROp_Div>(CN)->OutQuotient : IR.GetOp<FEXCore::IR::IROp_UDiv>(CN)->OutQuotient;
      const auto OutRW = IsSigned ? IR.GetOp<FEXCore::IR::IROp_Div>(CN)->OutRemainder : IR.GetOp<FEXCore::IR::IROp_UDiv>(CN)->OutRemainder;
      const auto LowerSlot = TryResolveRegSlot(IR, LowerW);
      if (!LowerSlot) return Reject(Input.EntryRIP, "unsupported_div_lower", OpName);
      const auto QSlot = OutQW.IsInvalid() ? std::optional<uint8_t>{} : TryResolveRegSlot(IR, OutQW);
      const auto RSlot = OutRW.IsInvalid() ? std::optional<uint8_t>{} : TryResolveRegSlot(IR, OutRW);
      const auto DivC = TryResolveInlineConst(IR, DivW, Input.EntryRIP);
      const auto DivSlot = DivC ? std::optional<uint8_t>{} : TryResolveRegSlot(IR, DivW);
      if (UpperW.IsInvalid()) {
        // x86 DIV r/m8 emits OP_UDIV i16Bit w/ no Upper (OpcodeDispatcher.cpp:4099-4106);
        // DIV r/m16 always supplies DX and RegisterAllocationPass.cpp:514 only folds
        // Upper for i32Bit/i64Bit. Fail closed to JIT for 8-bit #DE semantics.
        if (!IsSigned && *W == 2u) {
          return Reject(Input.EntryRIP, "unsupported_x86_byte_div", OpName);
        }
        // x86 IDIV r/m8 emits OP_DIV i64Bit w/ no Upper, OP_SBFE(16,0) Lower,
        // OP_SBFE(8,0) Divisor, and merges Q/R via OP_BFI(8,8,Q,R)
        // (OpcodeDispatcher.cpp:4144-4153). By contrast, cqo; idiv rcx folds Upper
        // to Invalid in RegisterAllocationPass.cpp:514-522 without either signature.
        if (IsSigned && *W == 8u) {
          const bool ByteIdivOperands =
              (*LowerSlot < 64u && SlotSbfeLowWidth[*LowerSlot] == 16u) &&
              (DivSlot && *DivSlot < 64u && SlotSbfeLowWidth[*DivSlot] == 8u);
          bool ByteIdivBfi = false;
          for (size_t k = OpIdx + 1u; k < BlockOps.size(); ++k) {
            auto [NextCN, NextOp] = BlockOps[k];
            if (!NextOp) break;
            if (NextOp->Op == FEXCore::IR::IROps::OP_DUMMY ||
                NextOp->Op == FEXCore::IR::IROps::OP_INLINECONSTANT ||
                NextOp->Op == FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET ||
                NextOp->Op == FEXCore::IR::IROps::OP_INVALIDATEFLAGS) {
              continue;
            }
            if (NextOp->Op == FEXCore::IR::IROps::OP_BFI) {
              const auto* Bfi = IR.GetOp<FEXCore::IR::IROp_Bfi>(NextCN);
              if (Bfi->Width == 8u && Bfi->lsb == 8u) {
                const auto BDst = TryResolveRegSlot(IR, Bfi->Dest);
                const auto BSrc = TryResolveRegSlot(IR, Bfi->Src);
                if ((QSlot && RSlot && BDst == QSlot && BSrc == RSlot) ||
                    ((!QSlot || !RSlot) && ((QSlot && BDst == QSlot) || (RSlot && BSrc == RSlot)))) {
                  ByteIdivBfi = true;
                }
              }
            }
            break;
          }
          if (ByteIdivOperands || ByteIdivBfi) {
            return Reject(Input.EntryRIP, "unsupported_x86_byte_div", OpName);
          }
        }
      }
      bool HasUpper = false;
      uint16_t UpRsv = 0u;
      if (!UpperW.IsInvalid()) {
        const auto UpC = TryResolveInlineConst(IR, UpperW, Input.EntryRIP);
        const auto UpS = TryResolveRegSlot(IR, UpperW);
        bool UpperOk = false;
        if (!IsSigned) {
          if (UpC && ((*UpC) & WidthMask(*W)) == 0u) {
            UpperOk = true;
          } else if (UpS && *UpS < 64u && SlotIsZero[*UpS]) {
            UpperOk = true;
          }
        } else {
          if (UpS && *UpS < 64u && SlotHasSignExt[*UpS] &&
              SlotSignExtSrc[*UpS].first == *LowerSlot && SlotSignExtSrc[*UpS].second == *W) {
            UpperOk = true;
          }
        }
        if (!UpperOk) {
          if (UpS && *UpS <= kCir3MaxTempSlot) {
            HasUpper = true;
            UpRsv = static_cast<uint16_t>(*UpS);
            UpperOk = true;
          } else if (UpC) {
            const uint8_t CW = (*W < 4u) ? uint8_t{4u} : *W;
            if (auto E = Emit(Cir3Op::Const, CW, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, (*UpC) & WidthMask(*W)); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), OpName);
            }
            HasUpper = true;
            UpRsv = static_cast<uint16_t>(kCir3ScratchSlotB);
            UpperOk = true;
          }
        }
        if (!UpperOk) return Reject(Input.EntryRIP, "unsupported_div_upper", OpName);
      }
      if (*W < 4u && !HasUpper) {
        if (IsSigned) return Reject(Input.EntryRIP, "unsupported_div_upper", OpName);
        if (auto E = Emit(Cir3Op::Const, 4u, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
        HasUpper = true;
        UpRsv = static_cast<uint16_t>(kCir3ScratchSlotB);
      }
      if (!QSlot && !RSlot) return Reject(Input.EntryRIP, "unsupported_div_dst", OpName);
      if (QSlot && RSlot && *QSlot == *RSlot) return Reject(Input.EntryRIP, "unsupported_div_alias", OpName);
      const uint8_t BaseFm = static_cast<uint8_t>((IsSigned ? 0x20u : 0x00u) | (HasUpper ? 0x80u : 0x00u));
      if (!DivC && !DivSlot) return Reject(Input.EntryRIP, "unsupported_div_divisor", OpName);
      const uint8_t FmQ = static_cast<uint8_t>(BaseFm | (DivC ? kCir3FlagImmMode : 0u));
      const uint8_t FmR = static_cast<uint8_t>(BaseFm | 0x40u | (DivC ? kCir3FlagImmMode : 0u));
      const uint8_t S2 = DivC ? 0u : *DivSlot;
      const uint64_t Imm = DivC ? ((*DivC) & WidthMask(*W)) : 0u;
      const uint8_t CopyW = (*W < 4u) ? uint8_t{4u} : *W;
      // Preserve Lower, Upper & Divisor across Q/R computation via ScratchA.
      if (QSlot && RSlot) {
        if (auto E = Emit(Cir3Op::DivRem, *W, kCir3ScratchSlotA, *LowerSlot, S2, FmQ, Imm, UpRsv); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
        if (auto E = Emit(Cir3Op::DivRem, *W, *RSlot, *LowerSlot, S2, FmR, Imm, UpRsv); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
        if (auto E = Emit(Cir3Op::Copy, CopyW, *QSlot, kCir3ScratchSlotA, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
      } else if (QSlot) {
        if (auto E = Emit(Cir3Op::DivRem, *W, *QSlot, *LowerSlot, S2, FmQ, Imm, UpRsv); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
      } else {
        if (auto E = Emit(Cir3Op::DivRem, *W, *RSlot, *LowerSlot, S2, FmR, Imm, UpRsv); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
      }
      break;
    }
    case FEXCore::IR::IROps::OP_WASMCHECKALIGNMENT: {
      // H3 W427 / AlignedMemoryOps.cpp -> Cir3Op::CheckAlign=77u (read-only trap/fallback before mutation).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmCheckAlignment>(CN);
      if (P->Addr.IsInvalid()) {
        return Reject(Input.EntryRIP, "invalid_align_addr", "WasmCheckAlignment");
      }
      if (P->Alignment == 0u || (P->Alignment & (P->Alignment - 1u)) != 0u) {
        return Reject(Input.EntryRIP, "invalid_align_check", "WasmCheckAlignment");
      }
      if (P->Alignment == 1u) {
        break;
      }
      const uint64_t Mask = static_cast<uint64_t>(P->Alignment) - 1ULL;
      if (const auto C = TryResolveInlineConst(IR, P->Addr, Input.EntryRIP)) {
        if (((*C) & Mask) == 0ULL) {
          break;
        }
        return Reject(Input.EntryRIP, "misaligned_const_addr", "WasmCheckAlignment");
      }
      const auto AddrSlot = TryResolveRegSlot(IR, P->Addr);
      if (!AddrSlot) {
        return Reject(Input.EntryRIP, "unsupported_align_addr", "WasmCheckAlignment");
      }
      const uint8_t W = (!P->Addr.IsImmediate() &&
                         IR.GetOp<FEXCore::IR::IROp_Header>(P->Addr)->Size == FEXCore::IR::OpSize::i32Bit)
                        ? uint8_t{4u} : uint8_t{8u};
      if (auto E = Emit(Cir3Op::CheckAlign, W, 0u, *AddrSlot, 0u, 0u, static_cast<uint64_t>(P->Alignment)); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmCheckAlignment");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_STORECONTEXT: {
      // H1 W377 / C1 W218: wire CLD/STD -> Cir3Op::StoreDf=34u (w=1, fm=0x01, imm=0|1).
      const auto* P = IR.GetOp<FEXCore::IR::IROp_StoreContext>(CN);
      constexpr uint32_t kDfOffset = static_cast<uint32_t>(
          offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_DF_RAW_LOC]));
      if (IROp->Size == FEXCore::IR::OpSize::i8Bit && P->Offset == kDfOffset) {
        if (const auto C = TryResolveInlineConst(IR, P->Value, Input.EntryRIP)) {
          const uint8_t LowByte = static_cast<uint8_t>((*C) & 0xffu);
          if (LowByte == 0x01u || LowByte == 0xffu) {
            if (auto E = Emit(Cir3Op::StoreDf, 1u, 0u, 0u, 0u, kCir3FlagImmMode, (LowByte == 0xffu) ? 1u : 0u); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), "StoreDF");
            }
            break;
          }
        }
      }
      constexpr uint32_t kRipOffset = static_cast<uint32_t>(
          offsetof(FEXCore::Core::CpuStateFrame, State.rip));
      if (IROp->Size == FEXCore::IR::OpSize::i64Bit &&
          P->Class == FEXCore::IR::RegClass::GPR &&
          P->Offset == kRipOffset) {
        if (const auto C = TryResolveInlineConst(IR, P->Value, Input.EntryRIP)) {
          if (!IsCanonicalRIP(*C)) {
            return Reject(Input.EntryRIP, "non_canonical_store_rip", "StoreContext");
          }
          PendingStoreRip = PendingStoreRipInfo{*C, std::nullopt};
          break;
        }
        if (const auto R = TryResolveRegSlot(IR, P->Value)) {
          PendingStoreRip = PendingStoreRipInfo{std::nullopt, *R};
          break;
        }
        return Reject(Input.EntryRIP, "unsupported_store_rip_value", "StoreContext");
      }
      return Reject(Input.EntryRIP, "unsupported_ir_op", "StoreContext");
    }
    case FEXCore::IR::IROps::OP_STOREAF: {
      const auto AfNode = IR.GetOp<FEXCore::IR::IROp_StoreAF>(CN)->Value;
      const auto ValSlot = TryResolveRegSlot(IR, AfNode);
      if (LastFlagRecIdx) {
        const size_t TargetIdx = (LastFlagWasNarrowSubNZCV && LastPlainSubRecIdx.has_value())
                                     ? *LastPlainSubRecIdx
                                     : *LastFlagRecIdx;
        if (TargetIdx < Records.size()) {
          auto& Rec = Records[TargetIdx];
          if (Rec.Op == static_cast<uint8_t>(Cir3Op::Add) ||
              Rec.Op == static_cast<uint8_t>(Cir3Op::Sub) ||
              Rec.Op == static_cast<uint8_t>(Cir3Op::AdcSbb)) {
            if (PendingAfHelper && ValSlot && *ValSlot == PendingAfHelper->Slot) {
              PendingAfHelper.reset();
              Rec.FlagsMode |= kCir3FlagWriteAF;
              break;
            }
            if (!PendingAfHelper && ValSlot && *ValSlot == Rec.Src &&
                (Rec.FlagsMode & kCir3FlagImmMode) != 0u && (Rec.Imm & 0x10u) == 0u) {
              Rec.FlagsMode |= kCir3FlagWriteAF;
              break;
            }
          }
        }
      }
      // Fallback per C1 W201: emit standalone OP_STORE_AF=25u (imm or reg, masked to 0x10).
      // H1 W373: if PendingAfHelper was deferred lazily, materialize it now so slot 17
      // is actually defined (fixes UNDEF_TEMP st=18 on sbb8/sbb16 & busybox idx 390..434).
      if (PendingAfHelper && ValSlot && *ValSlot == PendingAfHelper->Slot) {
        const auto H = *PendingAfHelper;
        PendingAfHelper.reset();
        if (H.IsNot) {
          if (auto E = Emit(Cir3Op::Not, 4u, H.Slot, H.Src1, 0u, 0u, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "StoreAF");
          }
        } else {
          if (auto E = Emit(Cir3Op::Xor, 4u, H.Slot, H.Src1, H.Src2, 0u, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "StoreAF");
          }
        }
      }
      if (const auto C = TryResolveInlineConst(IR, AfNode, Input.EntryRIP)) {
        if (auto E = Emit(Cir3Op::StoreAf, 1u, 0u, 0u, 0u, kCir3FlagImmMode, (*C) & 0x10u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "StoreAF");
        }
      } else if (ValSlot) {
        if (auto E = Emit(Cir3Op::StoreAf, 1u, 0u, *ValSlot, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "StoreAF");
        }
      } else {
        return Reject(Input.EntryRIP, "store_af_operand", "StoreAF");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_STOREPF: {
      const auto PfNode = IR.GetOp<FEXCore::IR::IROp_StorePF>(CN)->Value;
      const auto ValSlot = TryResolveRegSlot(IR, PfNode);
      if (LastFlagRecIdx && *LastFlagRecIdx < Records.size() && ValSlot) {
        const Cir3Op LastOp = static_cast<Cir3Op>(Records[*LastFlagRecIdx].Op);
        const bool SupportsWritePF =
            (LastOp == Cir3Op::Add || LastOp == Cir3Op::Sub ||
             LastOp == Cir3Op::And || LastOp == Cir3Op::Or || LastOp == Cir3Op::Xor ||
             LastOp == Cir3Op::Shl || LastOp == Cir3Op::Shr || LastOp == Cir3Op::Sar ||
             LastOp == Cir3Op::AdcSbb || LastOp == Cir3Op::ShiftNzcv);
        if (SupportsWritePF && LastFlagDstSlot && *ValSlot == *LastFlagDstSlot) {
          Records[*LastFlagRecIdx].FlagsMode |= kCir3FlagWritePF;
          break;
        }
        // H1 W373: if LastFlagRecIdx is a DiscardDst Add/Sub/AdcSbb that already folded
        // kCir3FlagWriteAF without kCir3FlagWritePF (e.g., narrow add8/sub8), fold PF
        // onto it atomically so PF+AF are emitted together with af_raw=(a^b)&0x10.
        if (!LastFlagDstSlot &&
            (Records[*LastFlagRecIdx].Op == static_cast<uint8_t>(Cir3Op::Add) ||
             Records[*LastFlagRecIdx].Op == static_cast<uint8_t>(Cir3Op::Sub) ||
             Records[*LastFlagRecIdx].Op == static_cast<uint8_t>(Cir3Op::AdcSbb)) &&
            (Records[*LastFlagRecIdx].FlagsMode & kCir3FlagWriteAF) != 0u &&
            (Records[*LastFlagRecIdx].FlagsMode & kCir3FlagWritePF) == 0u &&
            (Records[*LastFlagRecIdx].FlagsMode & kCir3FlagDiscardDst) != 0u) {
          Records[*LastFlagRecIdx].FlagsMode |= kCir3FlagWritePF;
          break;
        }
        if (LastFlagWasNarrowSubNZCV && LastPlainSubRecIdx && LastPlainSubDstSlot &&
            *ValSlot == *LastPlainSubDstSlot) {
          Records[*LastPlainSubRecIdx].FlagsMode |= kCir3FlagWritePF;
          break;
        }
        if (Records[*LastFlagRecIdx].Op == static_cast<uint8_t>(Cir3Op::Sub) &&
            (Records[*LastFlagRecIdx].FlagsMode & kCir3FlagImmMode) != 0u &&
            Records[*LastFlagRecIdx].Imm == 0ULL &&
            Records[*LastFlagRecIdx].Src == *ValSlot) {
          // FEX idiom for `test`: `r16 = And(a, b); SubNZCV(r16, 0); StorePF(r16)`.
          Records[*LastFlagRecIdx].FlagsMode |= kCir3FlagWritePF;
          break;
        }
        if (LastFlagWasNarrowTestNZ && *LastFlagRecIdx >= 2u &&
            Records[*LastFlagRecIdx - 2u].Op == static_cast<uint8_t>(Cir3Op::And) &&
            Records[*LastFlagRecIdx - 2u].Dst == kCir3ScratchSlotA &&
            (*ValSlot == kCir3ScratchSlotA ||
             ((Records[*LastFlagRecIdx - 2u].FlagsMode & kCir3FlagImmMode) == 0u &&
              Records[*LastFlagRecIdx - 2u].Src == *ValSlot &&
              Records[*LastFlagRecIdx - 2u].Src2 == *ValSlot))) {
          // FEX idiom for narrow `test reg8, reg8`: unshifted AND in slot 62 holds exact low-8 parity.
          Records[*LastFlagRecIdx - 2u].FlagsMode |= kCir3FlagWritePF;
          break;
        }
      }
      // Fallback per C1 W190: emit standalone OP_STORE_PF=20u (imm or reg).
      if (const auto C = TryResolveInlineConst(IR, PfNode, Input.EntryRIP)) {
        if (auto E = Emit(Cir3Op::StorePf, 1u, 0u, 0u, 0u, kCir3FlagImmMode, (*C) & 0xffu); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "StorePF");
        }
      } else if (ValSlot) {
        if (auto E = Emit(Cir3Op::StorePf, 1u, 0u, *ValSlot, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "StorePF");
        }
      } else {
        return Reject(Input.EntryRIP, "store_pf_mismatch", "StorePF");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_STORENZCV: {
      const auto ValNode = IR.GetOp<FEXCore::IR::IROp_StoreNZCV>(CN)->Value;
      if (const auto C = TryResolveInlineConst(IR, ValNode, Input.EntryRIP)) {
        if (auto E = Emit(Cir3Op::StoreNzcv, 4u, 0u, 0u, 0u, kCir3FlagImmMode, (*C) & 0xffffffffULL); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "StoreNZCV");
        }
      } else if (const auto ValSlot = TryResolveRegSlot(IR, ValNode)) {
        // H1 W372: drop matching exit RectifyCarryInvert(true) triplet after OP_ADCWITHFLAGS
        // (AdcSbb=28u already writes architectural x86 CF, not ARM-inverted CF).
        if (PendingAdcExitCarryInvert && Records.size() >= 2u) {
          const auto& R0 = Records[Records.size() - 2u];
          const auto& R1 = Records[Records.size() - 1u];
          if (R0.Op == static_cast<uint8_t>(Cir3Op::LoadNzcv) &&
              R1.Op == static_cast<uint8_t>(Cir3Op::Xor) &&
              (R1.FlagsMode & kCir3FlagImmMode) != 0u &&
              R1.Imm == kCarryInvertMask &&
              R1.Src == R0.Dst &&
              R1.Dst == *ValSlot) {
            Records.resize(Records.size() - 2u);
            PendingAdcExitCarryInvert = false;
            LastFlagRecIdx.reset();
            LastFlagDstSlot.reset();
            LastPlainSubRecIdx.reset();
            LastPlainSubDstSlot.reset();
            break;
          }
        }
        if (Records.size() >= 3u) {
          const auto& R0 = Records[Records.size() - 3u];
          const auto& R1 = Records[Records.size() - 2u];
          const auto& R2 = Records[Records.size() - 1u];
          if (R0.Op == static_cast<uint8_t>(Cir3Op::CarryInvert) &&
              R1.Op == static_cast<uint8_t>(Cir3Op::LoadNzcv) &&
              R2.Op == static_cast<uint8_t>(Cir3Op::Xor) &&
              (R2.FlagsMode & kCir3FlagImmMode) != 0u &&
              R2.Imm == kCarryInvertMask &&
              R2.Src == R1.Dst &&
              R2.Dst == *ValSlot) {
            Records.resize(Records.size() - 3u);
            PendingAdcExitCarryInvert = false;
            LastFlagRecIdx.reset();
            LastFlagDstSlot.reset();
            LastPlainSubRecIdx.reset();
            LastPlainSubDstSlot.reset();
            break;
          }
        }
        if (auto E = Emit(Cir3Op::StoreNzcv, 4u, 0u, *ValSlot, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "StoreNZCV");
        }
      } else {
        return Reject(Input.EntryRIP, "store_nzcv_operand", "StoreNZCV");
      }
      PendingAdcExitCarryInvert = false;
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      LastFlagWasAddOrAnd = false;
      LastFlagWasNarrowSubNZCV = false;
      LastFlagWasNarrowTestNZ = false;
      break;
    }
    case FEXCore::IR::IROps::OP_JUMP: {
      if (!AllowMultiBlock) return Reject(Input.EntryRIP, "unsupported_ir_op", "Jump");
      const auto* J = IR.GetOp<FEXCore::IR::IROp_Jump>(CN);
      const auto TIdx = FindBlockIdx(J->TargetBlock.ID().Value);
      if (!TIdx) return Reject(Input.EntryRIP, "jump_bad_target", "Jump");
      TermKind = static_cast<uint8_t>(Cir3TermKind::StraightLine);
      B.EdgeFlags = kCir4EdgeFtInternal;
      FallthroughRIP = *TIdx; TakenRIP = 0u; SawTerm = true;
      break;
    }
    case FEXCore::IR::IROps::OP_CONDJUMP: {
      const auto* CJ = IR.GetOp<FEXCore::IR::IROp_CondJump>(CN);
      std::optional<uint8_t> Jcc;
      bool IsTempPred = false;
      if (CJ->FromNZCV && CJ->Cmp1.IsInvalid() && CJ->Cmp2.IsInvalid()) {
        Jcc = MapCondClassToX86Jcc(CJ->Cond);
      } else if (AllowMultiBlock && !CJ->FromNZCV && !CJ->Cmp1.IsInvalid() && !CJ->Cmp2.IsInvalid()) {
        // Exact BranchOps.cpp:255-280 lowering for FEX cbz/cbnz/tbz/tbnz CondJump.
        // Mark trailing predicate record with kCir4EdgeTempPred (0x04) so C1 W183
        // evaluates it strictly locally without mutating live guest NZCV/PF/AF.
        const auto CmpReg = TryResolveRegSlot(IR, CJ->Cmp1);
        const auto CmpConst = TryResolveInlineConst(IR, CJ->Cmp2, Input.EntryRIP);
        const auto CmpReg2 = CmpConst ? std::optional<uint8_t>{} : TryResolveRegSlot(IR, CJ->Cmp2);
        const auto CW = AluSizeToWidth(CJ->CompareSize);
        if (!CmpReg || (!CmpConst && !CmpReg2) || !CW) {
          return Reject(Input.EntryRIP, "condjump_non_nzcv", "CondJump");
        }
        const uint8_t BaseFlags = static_cast<uint8_t>(kCir3FlagWriteNZCV | kCir3FlagDiscardDst);
        if (CmpConst && (CJ->Cond == FEXCore::IR::CondClass::EQ || CJ->Cond == FEXCore::IR::CondClass::NEQ) && *CmpConst == 0u) {
          if (auto E = Emit(Cir3Op::And, *CW, 0u, *CmpReg, *CmpReg, BaseFlags, 0u); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "CondJump");
          }
          Jcc = (CJ->Cond == FEXCore::IR::CondClass::EQ) ? uint8_t{4u} : uint8_t{5u};
          IsTempPred = true;
        } else if (CmpConst && (CJ->Cond == FEXCore::IR::CondClass::TSTZ || CJ->Cond == FEXCore::IR::CondClass::TSTNZ) && *CmpConst < 64u) {
          if (auto E = Emit(Cir3Op::And, 8u, 0u, *CmpReg, 0u, static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode), 1ULL << *CmpConst); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "CondJump");
          }
          Jcc = (CJ->Cond == FEXCore::IR::CondClass::TSTZ) ? uint8_t{4u} : uint8_t{5u};
          IsTempPred = true;
        } else if (const auto MappedJcc = static_cast<uint8_t>(CJ->Cond) < 16u ? MapCondClassToX86Jcc(CJ->Cond) : std::optional<uint8_t>{};
                   MappedJcc && *MappedJcc != 10u && *MappedJcc != 11u) {
          // Non-mutating CIR4 temp_pred (0x04) for both reg-imm and reg-reg OP_SUB comparisons.
          if (CmpConst) {
            if (auto E = Emit(Cir3Op::Sub, *CW, 0u, *CmpReg, 0u,
                              static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode), (*CmpConst) & WidthMask(*CW)); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), "CondJump");
            }
          } else {
            if (auto E = Emit(Cir3Op::Sub, *CW, 0u, *CmpReg, *CmpReg2, BaseFlags, 0u); !E.empty()) {
              return Reject(Input.EntryRIP, std::move(E), "CondJump");
            }
          }
          Jcc = *MappedJcc;
          IsTempPred = true;
        } else {
          return Reject(Input.EntryRIP, "condjump_non_nzcv", "CondJump");
        }
      } else {
        return Reject(Input.EntryRIP, "condjump_non_nzcv", "CondJump");
      }
      if (!Jcc && CJ->FromNZCV && CJ->Cond == FEXCore::IR::CondClass::AL) {
        const auto PickId = CJ->TrueBlock.ID().Value;
        const auto TargetIdx = FindBlockIdx(PickId);
        if (AllowMultiBlock && TargetIdx) {
          TermKind = static_cast<uint8_t>(Cir3TermKind::StraightLine);
          B.EdgeFlags = kCir4EdgeFtInternal;
          FallthroughRIP = *TargetIdx; TakenRIP = 0u; SawTerm = true;
          break;
        }
        std::optional<FEXCore::IR::Ref> PickNode;
        for (auto [BN, BHeader] : IR.GetBlocks()) {
          if (BHeader && BHeader->C<FEXCore::IR::IROp_CodeBlock>()->ID == PickId) { PickNode = BN; break; }
        }
        if (!PickNode) return Reject(Input.EntryRIP, "condjump_bad_target", "CondJump");
        const auto ExitR = TryParseExitStubBlock(IR, *PickNode, Input.EntryRIP, GuestInsns);
        if (!ExitR) return Reject(Input.EntryRIP, "condjump_non_stub_target", "CondJump");
        TermKind = static_cast<uint8_t>(Cir3TermKind::DirectJmp);
        FallthroughRIP = Input.EntryRIP + Input.GuestCodeBytes; TakenRIP = *ExitR; SawTerm = true;
        break;
      }
      if (!Jcc) return Reject(Input.EntryRIP, "condjump_bad_cond", "CondJump");
      if (AllowMultiBlock) {
        const auto TIdx = FindBlockIdx(CJ->TrueBlock.ID().Value);
        const auto FIdx = FindBlockIdx(CJ->FalseBlock.ID().Value);
        if (!TIdx || !FIdx) return Reject(Input.EntryRIP, "condjump_bad_target", "CondJump");
        TermKind = static_cast<uint8_t>(Cir3TermKind::DirectJcc);
        CondKind = *Jcc;
        B.EdgeFlags = static_cast<uint8_t>(kCir4EdgeFtInternal | kCir4EdgeTkInternal | (IsTempPred ? kCir4EdgeTempPred : 0u));
        FallthroughRIP = *FIdx; TakenRIP = *TIdx; SawTerm = true;
        break;
      }
      if (Blocks.size() != 3u) return Reject(Input.EntryRIP, "condjump_bad_block_count", "CondJump");
      const auto TN = FindBlock(CJ->TrueBlock.ID().Value);
      const auto FN = FindBlock(CJ->FalseBlock.ID().Value);
      if (!TN || !FN || *TN == Blocks[0].Node || *FN == Blocks[0].Node) return Reject(Input.EntryRIP, "condjump_bad_target", "CondJump");
      const auto TR = TryParseExitStubBlock(IR, *TN, Input.EntryRIP, GuestInsns);
      const auto FR = TryParseExitStubBlock(IR, *FN, Input.EntryRIP, GuestInsns);
      if (!TR || !FR) return Reject(Input.EntryRIP, "condjump_non_stub_target", "CondJump");
      TermKind = static_cast<uint8_t>(Cir3TermKind::DirectJcc);
      CondKind = *Jcc; TakenRIP = *TR; FallthroughRIP = *FR; SawTerm = true;
      break;
    }
    case FEXCore::IR::IROps::OP_EXITFUNCTION: {
      if (!AllowMultiBlock && Blocks.size() != 1u) return Reject(Input.EntryRIP, "exit_in_multiblock", "ExitFunction");
      const auto* E = IR.GetOp<FEXCore::IR::IROp_ExitFunction>(CN);
      if (!AllowMultiBlock) {
        if (E->PatchSiteAddress != 0 || E->PatchSiteSize != 0 || !E->CallReturnBlock.IsInvalid()) {
          return Reject(Input.EntryRIP, "patchable_exit_unsupported", "ExitFunction");
        }
        if (E->Hint != FEXCore::IR::BranchHint::Call && !E->CallReturnAddress.IsInvalid()) {
          return Reject(Input.EntryRIP, "patchable_exit_unsupported", "ExitFunction");
        }
      }
      if (E->Hint == FEXCore::IR::BranchHint::Call) {
        const auto Target = TryResolveInlineConst(IR, E->NewRIP, Input.EntryRIP);
        if (!Target || !IsCanonicalRIP(*Target) || !LastPush || !LastPush->IsCallRetAddr ||
            Records.size() < 2u || LastPush->SubRecIdx >= Records.size() ||
            LastPush->RecIdx + 1u != LastPush->SubRecIdx ||
            TotalStores == 0u || TotalStores > kCir3MaxStores) {
          return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
        }
        std::vector<Cir3Record> SavedTail;
        bool TailOk = true;
        for (size_t k = LastPush->SubRecIdx + 1u; k < Records.size(); ++k) {
          const auto OpK = static_cast<Cir3Op>(Records[k].Op);
          const bool WritesGpr = (OpK == Cir3Op::LoadNzcv || OpK == Cir3Op::LoadPf ||
                                  OpK == Cir3Op::LoadAf || OpK == Cir3Op::Xor);
          const bool ReadsSrc = (OpK == Cir3Op::Xor || OpK == Cir3Op::StoreNzcv ||
                                 OpK == Cir3Op::StorePf || OpK == Cir3Op::StoreAf);
          if ((WritesGpr && Records[k].Dst == kGuestRspSlot) ||
              (ReadsSrc && Records[k].Src == kGuestRspSlot)) {
            TailOk = false;
            break;
          }
          if (OpK == Cir3Op::StoreDf || OpK == Cir3Op::CarryInvert ||
              OpK == Cir3Op::LoadNzcv || OpK == Cir3Op::LoadPf || OpK == Cir3Op::LoadAf ||
              OpK == Cir3Op::StoreNzcv || OpK == Cir3Op::StorePf || OpK == Cir3Op::StoreAf ||
              (OpK == Cir3Op::Xor && (Records[k].FlagsMode & kCir3FlagImmMode) != 0u &&
               Records[k].Imm == kCarryInvertMask)) {
            SavedTail.push_back(Records[k]);
          } else {
            TailOk = false;
            break;
          }
        }
        if (!TailOk) {
          return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
        }
        // Fold the trailing Push(ret_addr) + Exit(Call) into native term_kind=3 (CallRel).
        const uint64_t RetAddr = LastPush->RetAddr;
        Records.resize(LastPush->RecIdx); // drop explicit STORE+SUB; CallRel performs push+rsp-=8!
        for (const auto& R : SavedTail) Records.push_back(R);
        if (!IsCanonicalRIP(RetAddr)) return Reject(Input.EntryRIP, "non_canonical_ret_addr", "ExitFunction");
        if (PendingStoreRip) {
          if (!PendingStoreRip->ConstRip || *PendingStoreRip->ConstRip != *Target) {
            return Reject(Input.EntryRIP, "mismatched_store_rip", "ExitFunction");
          }
          PendingStoreRip.reset();
        }
        TermKind = static_cast<uint8_t>(Cir3TermKind::CallRel);
        B.HasCallStore = true;
        FallthroughRIP = RetAddr;
        TakenRIP = *Target;
        SawTerm = true;
        break;
      }
      if (E->Hint == FEXCore::IR::BranchHint::Return) {
        const auto RipSlot = TryResolveRegSlot(IR, E->NewRIP);
        if (!RipSlot || !LastPop || *RipSlot != LastPop->OutSlot ||
            Records.size() < 2u || LastPop->AddRecIdx >= Records.size() ||
            LastPop->AddRecIdx != LastPop->LoadRecIdx + (LastPop->IsPopTwo ? 2u : 1u)) {
          return Reject(Input.EntryRIP, "unsupported_ret_exit", "ExitFunction");
        }
        // H1 W387: preserve pure flag/DF tail ops (StoreDf, CarryInvert, LoadNzcv/Xor/StoreNzcv,
        // StorePf, StoreAf) emitted between Pop(ret_rip) and Exit(Return) — unlocks adc64/adc32
        // and all 57 CarryInvert/StoreNzcv-terminated arithmetic chains!
        std::vector<Cir3Record> SavedTail;
        bool TailOk = true;
        for (size_t k = LastPop->AddRecIdx + 1u; k < Records.size(); ++k) {
          const auto OpK = static_cast<Cir3Op>(Records[k].Op);
          const bool WritesGpr = (OpK == Cir3Op::LoadNzcv || OpK == Cir3Op::LoadPf ||
                                  OpK == Cir3Op::LoadAf || OpK == Cir3Op::Xor);
          const bool ReadsSrc = (OpK == Cir3Op::Xor || OpK == Cir3Op::StoreNzcv ||
                                 OpK == Cir3Op::StorePf || OpK == Cir3Op::StoreAf);
          if ((WritesGpr && (Records[k].Dst == kGuestRspSlot || Records[k].Dst == *RipSlot)) ||
              (ReadsSrc && (Records[k].Src == kGuestRspSlot || Records[k].Src == *RipSlot))) {
            TailOk = false;
            break;
          }
          if (OpK == Cir3Op::StoreDf || OpK == Cir3Op::CarryInvert ||
              OpK == Cir3Op::LoadNzcv || OpK == Cir3Op::LoadPf || OpK == Cir3Op::LoadAf ||
              OpK == Cir3Op::StoreNzcv || OpK == Cir3Op::StorePf || OpK == Cir3Op::StoreAf ||
              (OpK == Cir3Op::Xor && (Records[k].FlagsMode & kCir3FlagImmMode) != 0u &&
               Records[k].Imm == kCarryInvertMask)) {
            SavedTail.push_back(Records[k]);
          } else {
            TailOk = false;
            break;
          }
        }
        if (!TailOk) {
          return Reject(Input.EntryRIP, "unsupported_ret_exit", "ExitFunction");
        }
        if (!LastPop->IsPopTwo) {
          Records.resize(LastPop->LoadRecIdx);
        } else {
          if (Records.size() < 3u || LastPop->LoadRecIdx >= Records.size()) {
            return Reject(Input.EntryRIP, "unsupported_ret_exit", "ExitFunction");
          }
          const Cir3Record FirstPop = Records[LastPop->LoadRecIdx];
          if (FirstPop.Op != static_cast<uint8_t>(Cir3Op::Load) ||
              FirstPop.Width != 8u || FirstPop.Dst != LastPop->PopTwoOut1 ||
              FirstPop.Src != kGuestRspSlot || FirstPop.Src2 != 0u ||
              FirstPop.FlagsMode != 0u || FirstPop.Imm != 0u) {
            return Reject(Input.EntryRIP, "unsupported_ret_exit", "ExitFunction");
          }
          Records.resize(LastPop->LoadRecIdx);
          Records.push_back(FirstPop);
          Records.push_back(Cir3Record{static_cast<uint8_t>(Cir3Op::Add), 8u, kGuestRspSlot,
                                       kGuestRspSlot, 0u, kCir3FlagImmMode, 0u, 8ULL});
        }
        for (const auto& R : SavedTail) Records.push_back(R);
        if (PendingStoreRip) {
          if (!PendingStoreRip->RegSlot || *PendingStoreRip->RegSlot != *RipSlot) {
            return Reject(Input.EntryRIP, "mismatched_store_rip", "ExitFunction");
          }
          PendingStoreRip.reset();
        }
        TermKind = static_cast<uint8_t>(Cir3TermKind::Ret);
        B.HasLoadOrRet = true;
        FallthroughRIP = 0u;
        TakenRIP = 0u;
        SawTerm = true;
        break;
      }
      const auto Resolved = TryResolveInlineConst(IR, E->NewRIP, Input.EntryRIP);
      if (!Resolved) {
        const auto TargetSlot = TryResolveRegSlot(IR, E->NewRIP);
        if (!TargetSlot || *TargetSlot > kCir3MaxTempSlot || !UseTemp(*TargetSlot)) {
          return Reject(Input.EntryRIP, "indirect_exit_rip", "ExitFunction");
        }
        if (PendingStoreRip) {
          if (!PendingStoreRip->RegSlot || *PendingStoreRip->RegSlot != *TargetSlot) {
            return Reject(Input.EntryRIP, "mismatched_store_rip", "ExitFunction");
          }
          PendingStoreRip.reset();
        }
        TermKind = static_cast<uint8_t>(Cir3TermKind::IndirectJmp);
        CondKind = *TargetSlot;
        FallthroughRIP = 0u;
        TakenRIP = 0u;
        SawTerm = true;
        break;
      }
      if (!IsCanonicalRIP(*Resolved)) return Reject(Input.EntryRIP, "indirect_exit_rip", "ExitFunction");
      if (PendingStoreRip) {
        if (!PendingStoreRip->ConstRip || *PendingStoreRip->ConstRip != *Resolved) {
          return Reject(Input.EntryRIP, "mismatched_store_rip", "ExitFunction");
        }
        PendingStoreRip.reset();
      }
      if (AllowMultiBlock) {
        TermKind = static_cast<uint8_t>(Cir3TermKind::DirectJmp);
        FallthroughRIP = 0u; TakenRIP = *Resolved;
      } else {
        const uint64_t ExpFt = Input.EntryRIP + Input.GuestCodeBytes;
        if (Input.GuestCodeBytes > 0u && *Resolved != ExpFt) {
          TermKind = static_cast<uint8_t>(Cir3TermKind::DirectJmp);
          FallthroughRIP = ExpFt; TakenRIP = *Resolved;
        } else {
          TermKind = static_cast<uint8_t>(Cir3TermKind::StraightLine);
          FallthroughRIP = *Resolved; TakenRIP = 0u;
        }
      }
      SawTerm = true;
      break;
    }
    case FEXCore::IR::IROps::OP_VMOV: {
      // H1 W403 / C1 W249@02e6e1f9: strict FPRFixed 128-bit vector move (zero flags).
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", "VMov");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VMov>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, V->Source);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VMov");
      if (auto E = Emit(Cir3Op::VecMov, 16u, *Dst, *Src, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VMov");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VXOR:
    case FEXCore::IR::IROps::OP_VAND:
    case FEXCore::IR::IROps::OP_VOR: {
      // H1 W403 / C1 W249@98cdd124: strict FPRFixed 128-bit bitwise vector ALU (zero flags).
      const char* OpName = (IROp->Op == FEXCore::IR::IROps::OP_VXOR) ? "VXor"
                         : (IROp->Op == FEXCore::IR::IROps::OP_VAND) ? "VAnd" : "VOr";
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", OpName);
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      FEXCore::IR::OrderedNodeWrapper V1{}, V2{};
      Cir3Op OutOp = Cir3Op::VecXor;
      if (IROp->Op == FEXCore::IR::IROps::OP_VXOR) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VXor>(CN);
        V1 = V->Vector1; V2 = V->Vector2; OutOp = Cir3Op::VecXor;
      } else if (IROp->Op == FEXCore::IR::IROps::OP_VAND) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VAnd>(CN);
        V1 = V->Vector1; V2 = V->Vector2; OutOp = Cir3Op::VecAnd;
      } else {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VOr>(CN);
        V1 = V->Vector1; V2 = V->Vector2; OutOp = Cir3Op::VecOr;
      }
      const auto Src1 = FprSlotForReg(IR, V1);
      const auto Src2 = FprSlotForReg(IR, V2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(OutOp, 16u, *Dst, *Src1, *Src2, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VCASTFROMGPR: {
      // H1 W403 / C1 W250@96a64c73: movq/movd xmm(FPRFixed), r64/r32 (zero-extends upper lane(s)).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u} : uint8_t{0u};
      if (EW == 0u || (IROp->Size != FEXCore::IR::OpSize::i128Bit &&
                       IROp->Size != FEXCore::IR::OpSize::i64Bit &&
                       IROp->Size != FEXCore::IR::OpSize::i32Bit)) {
        return Reject(Input.EntryRIP, "unsupported_vec_cast_width", "VCastFromGPR");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VCastFromGPR>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = TryResolveRegSlot(IR, V->Src);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VCastFromGPR");
      if (auto E = Emit(Cir3Op::VecFromGpr, EW, *Dst, *Src, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VCastFromGPR");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VEXTRACTTOGPR:
    case FEXCore::IR::IROps::OP_WASMVEXTRACTTOGPR: {
      // H1 W403 / C1 W250@96a64c73: lane 0 (w=4|8) -> VecToGpr=50u.
      // C3 W240 / C1 W256@4d9f06eb: w=1|2 or lane>0 -> VecExtractElem=53u (zero-extends to GPR).
      const bool IsWasmExt = (IROp->Op == FEXCore::IR::IROps::OP_WASMVEXTRACTTOGPR);
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      const FEXCore::IR::OpSize VecSz = IsWasmExt ? IR.GetOp<FEXCore::IR::IROp_WasmVExtractToGPR>(CN)->VectorSize
                                                  : IROp->Size;
      const uint8_t Idx = IsWasmExt ? IR.GetOp<FEXCore::IR::IROp_WasmVExtractToGPR>(CN)->Index
                                    : IR.GetOp<FEXCore::IR::IROp_VExtractToGPR>(CN)->Index;
      const auto VecNode = IsWasmExt ? IR.GetOp<FEXCore::IR::IROp_WasmVExtractToGPR>(CN)->Vector
                                     : IR.GetOp<FEXCore::IR::IROp_VExtractToGPR>(CN)->Vector;
      const char* OpName = IsWasmExt ? "WasmVExtractToGPR" : "VExtractToGPR";
      if (EW == 0u || Idx >= (16u / EW) ||
          (VecSz != FEXCore::IR::OpSize::i128Bit &&
           VecSz != FEXCore::IR::OpSize::i64Bit &&
           VecSz != FEXCore::IR::OpSize::i32Bit)) {
        return Reject(Input.EntryRIP, "unsupported_vec_extract", OpName);
      }
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, VecNode);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (Idx == 0u && (EW == 4u || EW == 8u)) {
        if (auto E = Emit(Cir3Op::VecToGpr, EW, *Dst, *Src, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
      } else {
        if (auto E = Emit(Cir3Op::VecExtractElem, EW, *Dst, *Src, 0u, 0u, Idx); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VINSGPR: {
      // C3 W240 / C1 W256@4d9f06eb: insert GPR lane into 128-bit vector -> VecInsertElem=54u.
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VInsGPR>(CN);
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (EW == 0u || IROp->Size != FEXCore::IR::OpSize::i128Bit || V->DestIdx >= (16u / EW)) {
        return Reject(Input.EntryRIP, "unsupported_vec_insert", "VInsGPR");
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto SrcVec = FprSlotForReg(IR, V->DestVector);
      const auto SrcGpr = TryResolveRegSlot(IR, V->Src);
      if (!Dst || !SrcVec || !SrcGpr) {
        return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VInsGPR");
      }
      if (auto E = Emit(Cir3Op::VecInsertElem, EW, *Dst, *SrcVec, *SrcGpr, 0u, V->DestIdx); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VInsGPR");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VZIP:
    case FEXCore::IR::IROps::OP_VZIP2: {
      // H1 W405 / C1 W252@5e9805b7: 128-bit interleave lo/hi lanes (w=1|2|4|8B, vec 0..17, zero flags).
      const bool IsHi = (IROp->Op == FEXCore::IR::IROps::OP_VZIP2);
      const char* OpName = IsHi ? "VZip2" : "VZip";
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_zip", OpName);
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto VecLo = IsHi ? IR.GetOp<FEXCore::IR::IROp_VZip2>(CN)->VectorLower
                              : IR.GetOp<FEXCore::IR::IROp_VZip>(CN)->VectorLower;
      const auto VecHi = IsHi ? IR.GetOp<FEXCore::IR::IROp_VZip2>(CN)->VectorUpper
                              : IR.GetOp<FEXCore::IR::IROp_VZip>(CN)->VectorUpper;
      const auto Src1 = FprSlotForReg(IR, VecLo);
      const auto Src2 = FprSlotForReg(IR, VecHi);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(IsHi ? Cir3Op::VecZipHi : Cir3Op::VecZipLo, EW, *Dst, *Src1, *Src2, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VCMPEQ: {
      // H3 W361 / W412 / VectorCompareOps.cpp:171-220,276: w=1 keeps VecCmpEqB(55u); w=2|4|8 -> VecAluExt(70u, fm=7).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_cmpeq", "VCmpEq");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VCMPEQ>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, V->Vector1);
      const auto Src2 = FprSlotForReg(IR, V->Vector2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VCmpEq");
      if (EW == 1u) {
        if (auto E = Emit(Cir3Op::VecCmpEqB, 16u, *Dst, *Src1, *Src2, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "VCmpEq");
        }
      } else {
        if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src1, *Src2, 7u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "VCmpEq");
        }
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VCMPGT: {
      // H3 W412 / VectorCompareOps.cpp:171-220,277: signed lane a > b -> VecAluExt(70u, fm=8).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_cmpgt", "VCmpGt");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VCMPGT>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, V->Vector1);
      const auto Src2 = FprSlotForReg(IR, V->Vector2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VCmpGt");
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src1, *Src2, 8u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VCmpGt");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VCMPGTZ:
    case FEXCore::IR::IROps::OP_VCMPLTZ: {
      // H3 W412 / VectorCompareOps.cpp:229-286: signed lane > 0 / < 0 -> VecAluExt(70u, fm=9/10).
      const bool IsGt = (IROp->Op == FEXCore::IR::IROps::OP_VCMPGTZ);
      const char* OpName = IsGt ? "VCmpGtZ" : "VCmpLtZ";
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_cmpz", OpName);
      }
      const auto Vec = IsGt ? IR.GetOp<FEXCore::IR::IROp_VCMPGTZ>(CN)->Vector
                            : IR.GetOp<FEXCore::IR::IROp_VCMPLTZ>(CN)->Vector;
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, Vec);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src, 0u, IsGt ? 9u : 10u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VORN: {
      // H3 W412 / VectorOps.cpp:465-475: 128-bit Vector1 | ~Vector2 -> VecAluExt(70u, fm=11).
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", "VOrn");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VOrn>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, V->Vector1);
      const auto Src2 = FprSlotForReg(IR, V->Vector2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VOrn");
      if (auto E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src1, *Src2, 11u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VOrn");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VNOT: {
      // H3 W412 / VectorOps.cpp:477-498: 128-bit ~Vector -> VecAluExt(70u, fm=12).
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", "VNot");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VNot>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, V->Vector);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VNot");
      if (auto E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src, 0u, 12u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VNot");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VNEG:
    case FEXCore::IR::IROps::OP_VABS: {
      // H3 W412 / VectorUnaryOps.cpp:78-129: 128-bit wrapping lane neg/abs -> VecAluExt(70u, fm=13/14).
      const bool IsNeg = (IROp->Op == FEXCore::IR::IROps::OP_VNEG);
      const char* OpName = IsNeg ? "VNeg" : "VAbs";
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_unary", OpName);
      }
      const auto Vec = IsNeg ? IR.GetOp<FEXCore::IR::IROp_VNeg>(CN)->Vector
                             : IR.GetOp<FEXCore::IR::IROp_VAbs>(CN)->Vector;
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, Vec);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src, 0u, IsNeg ? 13u : 14u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VBSL: {
      // H3 W412 / VectorOps.cpp:500-516: 128-bit (True & Mask) | (False & ~Mask) -> VecBsl(73u).
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", "VBSL");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VBSL>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto MaskS = FprSlotForReg(IR, V->VectorMask);
      const auto TrueS = FprSlotForReg(IR, V->VectorTrue);
      const auto FalseS = FprSlotForReg(IR, V->VectorFalse);
      if (!Dst || !MaskS || !TrueS || !FalseS) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VBSL");
      if (auto E = Emit(Cir3Op::VecBsl, 16u, *Dst, *TrueS, *FalseS, 0u, 0u, static_cast<uint16_t>(*MaskS)); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VBSL");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VDUPELEMENT: {
      // H3 W412 / VectorMoveOps.cpp:378-412: 128-bit lane broadcast -> VecElem(74u, fm=0).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VDupElement>(CN);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u || V->Index >= (16u / EW)) {
        return Reject(Input.EntryRIP, "unsupported_vec_dup_elem", "VDupElement");
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, V->Vector);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VDupElement");
      if (auto E = Emit(Cir3Op::VecElem, EW, *Dst, *Src, 0u, 0u, V->Index, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VDupElement");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VINSELEMENT: {
      // H3 W412 / VectorMoveOps.cpp:308-376: 128-bit lane insert -> VecElem(74u, fm=1).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VInsElement>(CN);
      const uint32_t NLanes = (EW != 0u) ? (16u / EW) : 0u;
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u || V->DestIdx >= NLanes || V->SrcIdx >= NLanes) {
        return Reject(Input.EntryRIP, "unsupported_vec_ins_elem", "VInsElement");
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto DstVec = FprSlotForReg(IR, V->DestVector);
      const auto SrcVec = FprSlotForReg(IR, V->SrcVector);
      if (!Dst || !DstVec || !SrcVec) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VInsElement");
      if (auto E = Emit(Cir3Op::VecElem, EW, *Dst, *DstVec, *SrcVec, 1u, V->DestIdx, static_cast<uint16_t>(V->SrcIdx)); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VInsElement");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VECTORIMM: {
      // H3 W412 / VectorOps.cpp:84-115,344-350: 128-bit repeated imm -> Const(ScratchA) + VecAluExt(VDUP_GPR).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VectorImm>(CN);
      const uint32_t EBits = static_cast<uint32_t>(EW) * 8u;
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u || V->ShiftAmount >= EBits) {
        return Reject(Input.EntryRIP, "unsupported_vector_imm", "VectorImm");
      }
      uint64_t Elem = 0u;
      if (V->Do64BitExpansion) {
        if (EW != 8u) return Reject(Input.EntryRIP, "unsupported_vector_imm", "VectorImm");
        for (uint32_t Bit = 0u; Bit < 8u; ++Bit) {
          if ((V->Immediate >> Bit) & 1u) Elem |= (uint64_t{0xffu} << (Bit * 8u));
        }
        Elem <<= V->ShiftAmount;
      } else {
        Elem = static_cast<uint64_t>(V->Immediate) << V->ShiftAmount;
        if (EBits < 64u) Elem &= (uint64_t{1u} << EBits) - 1u;
      }
      uint64_t Pattern64 = 0u;
      for (uint32_t i = 0u; i < (8u / EW); ++i) Pattern64 |= (Elem << (i * EBits));
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!Dst) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VectorImm");
      if (auto E = Emit(Cir3Op::Const, 8u, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, Pattern64); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VectorImm");
      }
      if (auto E = Emit(Cir3Op::VecAluExt, 8u, *Dst, kCir3ScratchSlotA, 0u, 6u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VectorImm");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSIGNBITMASK: {
      // H3 W361 + W420 / VectorBitMaskOps.cpp:42-100: 128-bit 1/2/4/8B lane bitmask -> VecPmovmskb (56u, fm=0..3).
      const auto* M = IR.GetOp<FEXCore::IR::IROp_VSignBitMask>(CN);
      uint8_t Fm = 0xffu;
      if (M->LaneSize == FEXCore::IR::OpSize::i8Bit) Fm = 0u;
      else if (M->LaneSize == FEXCore::IR::OpSize::i16Bit) Fm = 1u;
      else if (M->LaneSize == FEXCore::IR::OpSize::i32Bit) Fm = 2u;
      else if (M->LaneSize == FEXCore::IR::OpSize::i64Bit) Fm = 3u;
      if (IROp->Size != FEXCore::IR::OpSize::i32Bit ||
          M->VectorSize != FEXCore::IR::OpSize::i128Bit || Fm == 0xffu) {
        return Reject(Input.EntryRIP, "unsupported_vec_signbitmask", "VSignBitMask");
      }
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, M->Vector);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VSignBitMask");
      if (auto E = Emit(Cir3Op::VecPmovmskb, 4u, *Dst, *Src, 0u, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VSignBitMask");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VANDN: {
      // H3 W411 / VectorOps.cpp:426-441: 128-bit Vector1 & ~Vector2 -> VecAluExt (70u, fm=0).
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", "VAndn");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VAndn>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, V->Vector1);
      const auto Src2 = FprSlotForReg(IR, V->Vector2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VAndn");
      if (auto E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src1, *Src2, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VAndn");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VUMIN:
    case FEXCore::IR::IROps::OP_VUMAX:
    case FEXCore::IR::IROps::OP_VSMIN:
    case FEXCore::IR::IROps::OP_VSMAX: {
      // H3 W411 / VectorMinMaxOps.cpp:251-258: 128-bit lane min/max -> VecAluExt (70u, fm=1..4).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_minmax", "VMinMax");
      }
      uint8_t Fm = 1u;
      FEXCore::IR::OrderedNodeWrapper V1 {}, V2 {};
      const char* OpName = "VUMin";
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_VUMIN: {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUMin>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 1u; OpName = "VUMin"; break;
      }
      case FEXCore::IR::IROps::OP_VUMAX: {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUMax>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 2u; OpName = "VUMax"; break;
      }
      case FEXCore::IR::IROps::OP_VSMIN: {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSMin>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 3u; OpName = "VSMin"; break;
      }
      case FEXCore::IR::IROps::OP_VSMAX: {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSMax>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 4u; OpName = "VSMax"; break;
      }
      default: break;
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, V1);
      const auto Src2 = FprSlotForReg(IR, V2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src1, *Src2, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VCMPEQZ: {
      // H3 W411 / VectorCompareOps.cpp:229-279: 128-bit lane == 0 -> VecAluExt (70u, fm=5).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_cmpeqz", "VCmpEqZ");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VCMPEQZ>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, V->Vector);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VCmpEqZ");
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src, 0u, 5u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VCmpEqZ");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VDUPFROMGPR: {
      // H3 W411 / VectorMoveOps.cpp:244-258: 128-bit splat GPR lane -> VecAluExt (70u, fm=6).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_dup", "VDupFromGPR");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VDupFromGPR>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = TryResolveRegSlot(IR, V->Src);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VDupFromGPR");
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src, 0u, 6u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VDupFromGPR");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSHLI:
    case FEXCore::IR::IROps::OP_VUSHRI:
    case FEXCore::IR::IROps::OP_VSSHRI: {
      // H3 W411 / VectorShiftOps.cpp:114-190: 128-bit immediate lane shift -> VecShiftI (71u).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_shift_i", "VShiftI");
      }
      uint8_t Kind = 0u;
      uint32_t BitShift = 0u;
      FEXCore::IR::OrderedNodeWrapper Vec {};
      const char* OpName = "VShlI";
      if (IROp->Op == FEXCore::IR::IROps::OP_VSHLI) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VShlI>(CN); Vec = V->Vector; BitShift = V->BitShift; Kind = 0u; OpName = "VShlI";
      } else if (IROp->Op == FEXCore::IR::IROps::OP_VUSHRI) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUShrI>(CN); Vec = V->Vector; BitShift = V->BitShift; Kind = 1u; OpName = "VUShrI";
      } else {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSShrI>(CN); Vec = V->Vector; BitShift = V->BitShift; Kind = 2u; OpName = "VSShrI";
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, Vec);
      if (!Dst || !Src || BitShift > 255u) return Reject(Input.EntryRIP, "unsupported_vec_shift_i", OpName);
      if (auto E = Emit(Cir3Op::VecShiftI, EW, *Dst, *Src, 0u, Kind, BitShift); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VEXTR: {
      // H3 W411 / VectorShuffleOps.cpp:195-225: 128-bit extract [Upper, Lower] -> VecExtr (72u).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VExtr>(CN);
      const uint32_t MaxIdx = (EW == 1u) ? 32u : (EW != 0u ? (16u / EW) : 0u);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u || V->Index >= MaxIdx) {
        return Reject(Input.EntryRIP, "unsupported_vec_extr", "VExtr");
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto SrcUpper = FprSlotForReg(IR, V->VectorUpper);
      const auto SrcLower = FprSlotForReg(IR, V->VectorLower);
      if (!Dst || !SrcUpper || !SrcLower) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VExtr");
      if (auto E = Emit(Cir3Op::VecExtr, EW, *Dst, *SrcUpper, *SrcLower, 0u, V->Index); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VExtr");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VUNZIP:
    case FEXCore::IR::IROps::OP_VUNZIP2:
    case FEXCore::IR::IROps::OP_VTRN:
    case FEXCore::IR::IROps::OP_VTRN2: {
      // H3 W413 / VectorShuffleOps.cpp:129-138,331-336: 128-bit unzip/trn -> VecAluExt(70u, fm=15..18).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_unzip_trn", "VUnzipTrn");
      }
      uint8_t Fm = 15u;
      FEXCore::IR::OrderedNodeWrapper Lo {}, Hi {};
      const char* OpName = "VUnZip";
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_VUNZIP: {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUnZip>(CN); Lo = V->VectorLower; Hi = V->VectorUpper; Fm = 15u; OpName = "VUnZip"; break;
      }
      case FEXCore::IR::IROps::OP_VUNZIP2: {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUnZip2>(CN); Lo = V->VectorLower; Hi = V->VectorUpper; Fm = 16u; OpName = "VUnZip2"; break;
      }
      case FEXCore::IR::IROps::OP_VTRN: {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VTrn>(CN); Lo = V->VectorLower; Hi = V->VectorUpper; Fm = 17u; OpName = "VTrn"; break;
      }
      case FEXCore::IR::IROps::OP_VTRN2: {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VTrn2>(CN); Lo = V->VectorLower; Hi = V->VectorUpper; Fm = 18u; OpName = "VTrn2"; break;
      }
      default: break;
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, Lo);
      const auto Src2 = FprSlotForReg(IR, Hi);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src1, *Src2, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VMUL: {
      // H3 W413 / VectorMultiplyOps.cpp:64-115: 128-bit wrapping lane mul -> VecAluExt(70u, fm=19).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_mul", "VMul");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VMul>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, V->Vector1);
      const auto Src2 = FprSlotForReg(IR, V->Vector2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VMul");
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src1, *Src2, 19u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VMul");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VUQADD:
    case FEXCore::IR::IROps::OP_VUQSUB:
    case FEXCore::IR::IROps::OP_VSQADD:
    case FEXCore::IR::IROps::OP_VSQSUB: {
      // H3 W413 / VectorSaturatingOps.cpp:378-386: 128-bit saturating add/sub -> VecAluExt(70u, fm=20..23).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_sat", "VSat");
      }
      uint8_t Fm = 20u;
      FEXCore::IR::OrderedNodeWrapper V1 {}, V2 {};
      const char* OpName = "VUQAdd";
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_VUQADD: {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUQAdd>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 20u; OpName = "VUQAdd"; break;
      }
      case FEXCore::IR::IROps::OP_VUQSUB: {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUQSub>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 21u; OpName = "VUQSub"; break;
      }
      case FEXCore::IR::IROps::OP_VSQADD: {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSQAdd>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 22u; OpName = "VSQAdd"; break;
      }
      case FEXCore::IR::IROps::OP_VSQSUB: {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSQSub>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 23u; OpName = "VSQSub"; break;
      }
      default: break;
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, V1);
      const auto Src2 = FprSlotForReg(IR, V2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src1, *Src2, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VUSHL:
    case FEXCore::IR::IROps::OP_VUSHR:
    case FEXCore::IR::IROps::OP_VSSHR: {
      // H3 W413 / VectorVariableShiftOps.cpp:120-195: 128-bit RangeCheck variable shift -> VecAluExt(70u, fm=24..26).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_var_shift", "VVarShift");
      }
      uint8_t Fm = 24u;
      bool RangeCheck = false;
      FEXCore::IR::OrderedNodeWrapper Vec {}, ShVec {};
      const char* OpName = "VUShl";
      if (IROp->Op == FEXCore::IR::IROps::OP_VUSHL) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUShl>(CN); Vec = V->Vector; ShVec = V->ShiftVector; RangeCheck = V->RangeCheck; Fm = 24u; OpName = "VUShl";
      } else if (IROp->Op == FEXCore::IR::IROps::OP_VUSHR) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUShr>(CN); Vec = V->Vector; ShVec = V->ShiftVector; RangeCheck = V->RangeCheck; Fm = 25u; OpName = "VUShr";
      } else {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSShr>(CN); Vec = V->Vector; ShVec = V->ShiftVector; RangeCheck = V->RangeCheck; Fm = 26u; OpName = "VSShr";
      }
      if (!RangeCheck) return Reject(Input.EntryRIP, "unchecked_vec_var_shift", OpName);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, Vec);
      const auto Src2 = FprSlotForReg(IR, ShVec);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src1, *Src2, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_WASMVPSHUFB:
    case FEXCore::IR::IROps::OP_VTBL1: {
      // H3 W414 / VectorShuffleOps.cpp:235-287: PSHUFB(fm=27) masks 0x8f; VTBL1(fm=28) checks idx < 16.
      const bool IsPShufB = (IROp->Op == FEXCore::IR::IROps::OP_WASMVPSHUFB);
      const char* OpName = IsPShufB ? "WasmVPShufB" : "VTBL1";
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_shufb", OpName);
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Tbl = IsPShufB ? IR.GetOp<FEXCore::IR::IROp_WasmVPShufB>(CN)->VectorTable
                                : IR.GetOp<FEXCore::IR::IROp_VTBL1>(CN)->VectorTable;
      const auto Idx = IsPShufB ? IR.GetOp<FEXCore::IR::IROp_WasmVPShufB>(CN)->VectorIndices
                                : IR.GetOp<FEXCore::IR::IROp_VTBL1>(CN)->VectorIndices;
      const auto Src1 = FprSlotForReg(IR, Tbl);
      const auto Src2 = FprSlotForReg(IR, Idx);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src1, *Src2, IsPShufB ? 27u : 28u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VUSHLSWIDE:
    case FEXCore::IR::IROps::OP_VUSHRSWIDE:
    case FEXCore::IR::IROps::OP_VSSHRSWIDE: {
      // H3 W414 / VectorScalarShiftOps.cpp:96-163: 64-bit scalar shift count -> VecAluExt(70u, fm=29..31).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_scalar_shift", "VScalarShift");
      }
      uint8_t Fm = 29u;
      FEXCore::IR::OrderedNodeWrapper Vec {}, ShSc {};
      const char* OpName = "VUShlSWide";
      if (IROp->Op == FEXCore::IR::IROps::OP_VUSHLSWIDE) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUShlSWide>(CN); Vec = V->Vector; ShSc = V->ShiftScalar; Fm = 29u; OpName = "VUShlSWide";
      } else if (IROp->Op == FEXCore::IR::IROps::OP_VUSHRSWIDE) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUShrSWide>(CN); Vec = V->Vector; ShSc = V->ShiftScalar; Fm = 30u; OpName = "VUShrSWide";
      } else {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSShrSWide>(CN); Vec = V->Vector; ShSc = V->ShiftScalar; Fm = 31u; OpName = "VSShrSWide";
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, Vec);
      const auto Src2 = FprSlotForReg(IR, ShSc);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src1, *Src2, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSQXTNPAIR:
    case FEXCore::IR::IROps::OP_VSQXTUNPAIR:
    case FEXCore::IR::IROps::OP_VUQXTNPAIR: {
      // H3 W414 / VectorNarrowOps.cpp:77-175: pair narrow -> VecAluExt(70u, fm=32..34).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_narrow", "VNarrowPair");
      }
      uint8_t Fm = 32u;
      FEXCore::IR::OrderedNodeWrapper Lo {}, Hi {};
      const char* OpName = "VSQXTNPair";
      if (IROp->Op == FEXCore::IR::IROps::OP_VSQXTNPAIR) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSQXTNPair>(CN); Lo = V->VectorLower; Hi = V->VectorUpper; Fm = 32u; OpName = "VSQXTNPair";
      } else if (IROp->Op == FEXCore::IR::IROps::OP_VSQXTUNPAIR) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSQXTUNPair>(CN); Lo = V->VectorLower; Hi = V->VectorUpper; Fm = 33u; OpName = "VSQXTUNPair";
      } else {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUQXTNPair>(CN); Lo = V->VectorLower; Hi = V->VectorUpper; Fm = 34u; OpName = "VUQXTNPair";
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, Lo);
      const auto Src2 = FprSlotForReg(IR, Hi);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src1, *Src2, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_WASMVPMULHRSW: {
      // H3 W422 / VectorMultiplyOps.cpp -> VecAluExt(70u, fm=92), w=16, zero flags.
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_pmulhrsw", "WasmVPMulHRSW");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_WasmVPMulHRSW>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, V->Vector1);
      const auto Src2 = FprSlotForReg(IR, V->Vector2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "WasmVPMulHRSW");
      if (auto E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src1, *Src2, 92u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmVPMulHRSW");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_WASMVHORIZONTALSATWORD: {
      // H3 W422 / VectorSaturatingOps.cpp -> VecAluExt(70u, fm=93 PHADDSW / fm=94 PHSUBSW), w=16, zero flags.
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_hsatword", "WasmVHorizontalSatWord");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_WasmVHorizontalSatWord>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, V->Vector1);
      const auto Src2 = FprSlotForReg(IR, V->Vector2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "WasmVHorizontalSatWord");
      const uint8_t Fm = V->Subtract ? uint8_t{94u} : uint8_t{93u};
      if (auto E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src1, *Src2, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmVHorizontalSatWord");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSMULH:
    case FEXCore::IR::IROps::OP_VUMULH: {
      // H3 W414 / VectorMultiplyHighOps.cpp:115-158: high mul -> VecAluExt(70u, fm=35/36).
      const bool Signed = (IROp->Op == FEXCore::IR::IROps::OP_VSMULH);
      const char* OpName = Signed ? "VSMulH" : "VUMulH";
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_mulh", OpName);
      }
      const auto V1 = Signed ? IR.GetOp<FEXCore::IR::IROp_VSMulH>(CN)->Vector1
                             : IR.GetOp<FEXCore::IR::IROp_VUMulH>(CN)->Vector1;
      const auto V2 = Signed ? IR.GetOp<FEXCore::IR::IROp_VSMulH>(CN)->Vector2
                             : IR.GetOp<FEXCore::IR::IROp_VUMulH>(CN)->Vector2;
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, V1);
      const auto Src2 = FprSlotForReg(IR, V2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src1, *Src2, Signed ? 35u : 36u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VURAVG: {
      // H3 W414 / VectorAverageOps.cpp:29-82: unsigned rounding avg -> VecAluExt(70u, fm=37).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_avg", "VURAvg");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VURAvg>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, V->Vector1);
      const auto Src2 = FprSlotForReg(IR, V->Vector2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VURAvg");
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src1, *Src2, 37u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VURAvg");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VREV32:
    case FEXCore::IR::IROps::OP_VREV64: {
      // H3 W414 / VectorShuffleOps.cpp:141-148,337-338: reverse within 4B/8B -> VecAluExt(70u, fm=38/39).
      const bool Is64 = (IROp->Op == FEXCore::IR::IROps::OP_VREV64);
      const char* OpName = Is64 ? "VRev64" : "VRev32";
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (Is64 && IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_rev", OpName);
      }
      const auto Vec = Is64 ? IR.GetOp<FEXCore::IR::IROp_VRev64>(CN)->Vector
                            : IR.GetOp<FEXCore::IR::IROp_VRev32>(CN)->Vector;
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, Vec);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src, 0u, Is64 ? 39u : 38u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSXTL:
    case FEXCore::IR::IROps::OP_VSXTL2:
    case FEXCore::IR::IROps::OP_VUXTL:
    case FEXCore::IR::IROps::OP_VUXTL2: {
      // H3 W415 / VectorWidenOps.cpp:101-128: sign/zero widen lo/hi half -> VecAluExt(70u, fm=40..43).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_widen", "VXTL");
      }
      uint8_t Fm = 40u;
      FEXCore::IR::OrderedNodeWrapper Vec {};
      const char* OpName = "VSXTL";
      if (IROp->Op == FEXCore::IR::IROps::OP_VSXTL) { Vec = IR.GetOp<FEXCore::IR::IROp_VSXTL>(CN)->Vector; Fm = 40u; OpName = "VSXTL"; }
      else if (IROp->Op == FEXCore::IR::IROps::OP_VSXTL2) { Vec = IR.GetOp<FEXCore::IR::IROp_VSXTL2>(CN)->Vector; Fm = 41u; OpName = "VSXTL2"; }
      else if (IROp->Op == FEXCore::IR::IROps::OP_VUXTL) { Vec = IR.GetOp<FEXCore::IR::IROp_VUXTL>(CN)->Vector; Fm = 42u; OpName = "VUXTL"; }
      else { Vec = IR.GetOp<FEXCore::IR::IROp_VUXTL2>(CN)->Vector; Fm = 43u; OpName = "VUXTL2"; }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, Vec);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src, 0u, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSMULL:
    case FEXCore::IR::IROps::OP_VSMULL2:
    case FEXCore::IR::IROps::OP_VUMULL:
    case FEXCore::IR::IROps::OP_VUMULL2:
    case FEXCore::IR::IROps::OP_VUABDL:
    case FEXCore::IR::IROps::OP_VUABDL2: {
      // H3 W415 / VectorWidenMultiplyOps.cpp:130-137 & VectorAbsoluteDifferenceOps.cpp:99-104.
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_widen_bin", "VWidenBin");
      }
      uint8_t Fm = 44u;
      FEXCore::IR::OrderedNodeWrapper V1 {}, V2 {};
      const char* OpName = "VSMull";
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_VSMULL: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSMull>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 44u; OpName = "VSMull"; break; }
      case FEXCore::IR::IROps::OP_VSMULL2: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSMull2>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 45u; OpName = "VSMull2"; break; }
      case FEXCore::IR::IROps::OP_VUMULL: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VUMull>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 46u; OpName = "VUMull"; break; }
      case FEXCore::IR::IROps::OP_VUMULL2: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VUMull2>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 47u; OpName = "VUMull2"; break; }
      case FEXCore::IR::IROps::OP_VUABDL: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VUABDL>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 48u; OpName = "VUABDL"; break; }
      case FEXCore::IR::IROps::OP_VUABDL2: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VUABDL2>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 49u; OpName = "VUABDL2"; break; }
      default: break;
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, V1);
      const auto Src2 = FprSlotForReg(IR, V2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src1, *Src2, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSADDLP:
    case FEXCore::IR::IROps::OP_VSADALP:
    case FEXCore::IR::IROps::OP_VUADALP: {
      // H3 W415 / VectorPairwiseLongOps.cpp:99-105 -> VecAluExt(70u, fm=50..52).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u ||
          (IROp->Op == FEXCore::IR::IROps::OP_VUADALP && EW != 8u)) {
        return Reject(Input.EntryRIP, "unsupported_vec_pairwise_long", "VPairwiseLong");
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (IROp->Op == FEXCore::IR::IROps::OP_VSADDLP) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSAddLP>(CN);
        const auto Src = FprSlotForReg(IR, V->Vector);
        if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VSAddLP");
        if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src, 0u, 50u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "VSAddLP");
        }
      } else {
        const bool IsU = (IROp->Op == FEXCore::IR::IROps::OP_VUADALP);
        const auto Vec = IsU ? IR.GetOp<FEXCore::IR::IROp_VUAdALP>(CN)->Vector : IR.GetOp<FEXCore::IR::IROp_VSAdALP>(CN)->Vector;
        const auto Acc = IsU ? IR.GetOp<FEXCore::IR::IROp_VUAdALP>(CN)->Acc : IR.GetOp<FEXCore::IR::IROp_VSAdALP>(CN)->Acc;
        const auto Src1 = FprSlotForReg(IR, Vec);
        const auto Src2 = FprSlotForReg(IR, Acc);
        const char* OpName = IsU ? "VUAdALP" : "VSAdALP";
        if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
        if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src1, *Src2, IsU ? 52u : 51u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VUCMPGT: {
      // H3 W415 / VectorUnsignedCompareOps.cpp:50-70 -> VecAluExt(70u, fm=53).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_ucmpgt", "VUCMPGT");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VUCMPGT>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, V->Vector1);
      const auto Src2 = FprSlotForReg(IR, V->Vector2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VUCMPGT");
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src1, *Src2, 53u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VUCMPGT");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VADDV:
    case FEXCore::IR::IROps::OP_VUMINV:
    case FEXCore::IR::IROps::OP_VUMAXV:
    case FEXCore::IR::IROps::OP_VPOPCOUNT: {
      // H3 W415 / VectorReductionOps.cpp:224-231 -> VecAluExt(70u, fm=54..57).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u ||
          (IROp->Op == FEXCore::IR::IROps::OP_VPOPCOUNT && EW != 1u)) {
        return Reject(Input.EntryRIP, "unsupported_vec_reduction", "VReduction");
      }
      uint8_t Fm = 54u;
      FEXCore::IR::OrderedNodeWrapper Vec {};
      const char* OpName = "VAddV";
      if (IROp->Op == FEXCore::IR::IROps::OP_VADDV) { Vec = IR.GetOp<FEXCore::IR::IROp_VAddV>(CN)->Vector; Fm = 54u; OpName = "VAddV"; }
      else if (IROp->Op == FEXCore::IR::IROps::OP_VUMINV) { Vec = IR.GetOp<FEXCore::IR::IROp_VUMinV>(CN)->Vector; Fm = 55u; OpName = "VUMinV"; }
      else if (IROp->Op == FEXCore::IR::IROps::OP_VUMAXV) { Vec = IR.GetOp<FEXCore::IR::IROp_VUMaxV>(CN)->Vector; Fm = 56u; OpName = "VUMaxV"; }
      else { Vec = IR.GetOp<FEXCore::IR::IROp_VPopcount>(CN)->Vector; Fm = 57u; OpName = "VPopcount"; }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, Vec);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src, 0u, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSDOT4:
    case FEXCore::IR::IROps::OP_VUSDOT4: {
      // H3 W420 / VectorDotOps.cpp:75-105 -> VecBsl(73u, fm=9|10, rsv=Acc), w=16, zero flags.
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || IROp->ElementSize != FEXCore::IR::OpSize::i32Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_dot", "VDot4");
      }
      const bool IsU = (IROp->Op == FEXCore::IR::IROps::OP_VUSDOT4);
      const auto V1 = IsU ? IR.GetOp<FEXCore::IR::IROp_VUSDot4>(CN)->Vector1 : IR.GetOp<FEXCore::IR::IROp_VSDot4>(CN)->Vector1;
      const auto V2 = IsU ? IR.GetOp<FEXCore::IR::IROp_VUSDot4>(CN)->Vector2 : IR.GetOp<FEXCore::IR::IROp_VSDot4>(CN)->Vector2;
      const auto Acc = IsU ? IR.GetOp<FEXCore::IR::IROp_VUSDot4>(CN)->Acc : IR.GetOp<FEXCore::IR::IROp_VSDot4>(CN)->Acc;
      const char* OpName = IsU ? "VUSDot4" : "VSDot4";
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto S1 = FprSlotForReg(IR, V1);
      const auto S2 = FprSlotForReg(IR, V2);
      const auto SAcc = FprSlotForReg(IR, Acc);
      if (!Dst || !S1 || !S2 || !SAcc) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecBsl, 16u, *Dst, *S1, *S2, IsU ? 10u : 9u, 0u, *SAcc); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VBROADCASTFROMMEM:
    case FEXCore::IR::IROps::OP_WASMVBROADCASTFROMMEM: {
      // H3 W420 / VectorBroadcastOps.cpp:91-150 -> VecLoad(EW) + optional VecElem(dup lane 0).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i128Bit) ? uint8_t{16u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit)  ? uint8_t{8u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit)  ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit)  ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)   ? uint8_t{1u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_broadcast", "VBroadcastFromMem");
      }
      const auto Addr = (IROp->Op == FEXCore::IR::IROps::OP_VBROADCASTFROMMEM)
                      ? IR.GetOp<FEXCore::IR::IROp_VBroadcastFromMem>(CN)->Address
                      : IR.GetOp<FEXCore::IR::IROp_WasmVBroadcastFromMem>(CN)->Address;
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Base = TryResolveRegSlot(IR, Addr);
      if (!Dst || !Base) return Reject(Input.EntryRIP, "unsupported_vec_broadcast", "VBroadcastFromMem");
      if (auto E = Emit(Cir3Op::VecLoad, EW, *Dst, *Base, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VBroadcastFromMem");
      }
      if (EW < 16u) {
        if (auto E = Emit(Cir3Op::VecElem, EW, *Dst, *Dst, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "VBroadcastFromMem");
        }
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VLOADNONTEMPORAL:
    case FEXCore::IR::IROps::OP_WASMVLOADNONTEMPORAL: {
      // H3 W420/W421 / VectorMemoryTransferOps.cpp & NonTemporalMemoryOps.cpp -> VecLoad(16u).
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_nt_load", "VLoadNonTemporal");
      }
      const bool IsW = (IROp->Op == FEXCore::IR::IROps::OP_WASMVLOADNONTEMPORAL);
      const auto Addr = IsW ? IR.GetOp<FEXCore::IR::IROp_WasmVLoadNonTemporal>(CN)->Addr
                            : IR.GetOp<FEXCore::IR::IROp_VLoadNonTemporal>(CN)->Addr;
      const int64_t Off = IsW ? static_cast<int64_t>(IR.GetOp<FEXCore::IR::IROp_WasmVLoadNonTemporal>(CN)->Offset)
                              : static_cast<int64_t>(IR.GetOp<FEXCore::IR::IROp_VLoadNonTemporal>(CN)->Offset);
      if (IsW) {
        const auto ReqAlign = IR.GetOp<FEXCore::IR::IROp_WasmVLoadNonTemporal>(CN)->RequiredAlignment;
        if (ReqAlign != 16u && ReqAlign != 32u) {
          return Reject(Input.EntryRIP, "unsupported_vec_nt_load_align", "WasmVLoadNonTemporal");
        }
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Base = TryResolveRegSlot(IR, Addr);
      if (!Dst || !Base) return Reject(Input.EntryRIP, "unsupported_vec_nt_load", "VLoadNonTemporal");
      const uint8_t Fm = (Off != 0) ? kCir3FlagImmMode : uint8_t{0u};
      const uint64_t Imm = static_cast<uint64_t>(Off);
      if (auto E = Emit(Cir3Op::VecLoad, 16u, *Dst, *Base, 0u, Fm, Imm); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VLoadNonTemporal");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSTORENONTEMPORAL: {
      // H3 W421 / VectorNonTemporalOps.cpp -> VecStore(16u).
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_nt_store", "VStoreNonTemporal");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VStoreNonTemporal>(CN);
      const auto Base = TryResolveRegSlot(IR, V->Addr);
      const auto Val = FprSlotForReg(IR, V->Value);
      if (!Base || !Val) return Reject(Input.EntryRIP, "unsupported_vec_nt_store", "VStoreNonTemporal");
      const uint8_t Fm = (V->Offset != 0) ? kCir3FlagImmMode : uint8_t{0u};
      const uint64_t Imm = static_cast<uint64_t>(static_cast<int64_t>(V->Offset));
      if (auto E = Emit(Cir3Op::VecStore, 16u, 0u, *Base, *Val, Fm, Imm); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VStoreNonTemporal");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSTORENONTEMPORALPAIR: {
      // H3 W421 / VectorNonTemporalOps.cpp -> two VecStore(16u) records.
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VStoreNonTemporalPair>(CN);
      const auto Base = TryResolveRegSlot(IR, V->Addr);
      const auto ValLo = FprSlotForReg(IR, V->ValueLow);
      const auto ValHi = FprSlotForReg(IR, V->ValueHigh);
      if (!Base || !ValLo || !ValHi) {
        return Reject(Input.EntryRIP, "unsupported_vec_nt_store_pair", "VStoreNonTemporalPair");
      }
      const int64_t OffLo = static_cast<int64_t>(V->Offset);
      const int64_t OffHi = OffLo + 16;
      const uint8_t FmLo = (OffLo != 0) ? kCir3FlagImmMode : uint8_t{0u};
      const uint8_t FmHi = (OffHi != 0) ? kCir3FlagImmMode : uint8_t{0u};
      if (auto E = Emit(Cir3Op::VecStore, 16u, 0u, *Base, *ValLo, FmLo, static_cast<uint64_t>(OffLo)); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VStoreNonTemporalPair");
      }
      if (auto E = Emit(Cir3Op::VecStore, 16u, 0u, *Base, *ValHi, FmHi, static_cast<uint64_t>(OffHi)); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VStoreNonTemporalPair");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_RBIT: {
      // H3 W421 / MoveOps.cpp:183-215 -> Cir3Op::Crc32 (75u) with fm=1, zero flags.
      const auto* R = IR.GetOp<FEXCore::IR::IROp_Rbit>(CN);
      const uint8_t W = (IROp->Size == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                      : (IROp->Size == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (W == 0u || !Dst) return Reject(Input.EntryRIP, "unsupported_rbit", "Rbit");
      auto Src = TryResolveRegSlot(IR, R->Src);
      if (!Src) {
        const auto C = TryResolveInlineConst(IR, R->Src, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "unsupported_rbit_src", "Rbit");
        if (auto E = Emit(Cir3Op::Const, W, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask(W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Rbit");
        }
        Src = kCir3ScratchSlotA;
      }
      if (auto E = Emit(Cir3Op::Crc32, W, *Dst, *Src, 0u, 1u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Rbit");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_CASPAIR: {
      // H3 W421 / AtomicPairOps.cpp -> 2-record Cir3Op::CasPair (76u), zero flags.
      const auto* P = IR.GetOp<FEXCore::IR::IROp_CASPair>(CN);
      const uint8_t W = (IROp->Size == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                      : (IROp->Size == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (W == 0u || IROp->Size != IROp->ElementSize) {
        return Reject(Input.EntryRIP, "unsupported_caspair_width", "CASPair");
      }
      const auto Base = TryResolveRegSlot(IR, P->Addr);
      const auto OutLo = SlotForPhysReg(FEXCore::IR::PhysicalRegister(P->OutLo));
      const auto OutHi = SlotForPhysReg(FEXCore::IR::PhysicalRegister(P->OutHi));
      if (!Base || !OutLo || !OutHi || *OutLo == *OutHi) {
        return Reject(Input.EntryRIP, "unsupported_caspair_operand", "CASPair");
      }
      if (!UseTemp(*Base)) return Reject(Input.EntryRIP, "undef_temp_base", "CASPair");
      auto DesLo = TryResolveRegSlot(IR, P->DesiredLo);
      if (DesLo) {
        if (!UseTemp(*DesLo)) return Reject(Input.EntryRIP, "undef_temp_des_lo", "CASPair");
      } else {
        const auto C = TryResolveInlineConst(IR, P->DesiredLo, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "unsupported_caspair_desired", "CASPair");
        if (auto E = Emit(Cir3Op::Const, W, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask(W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "CASPair");
        }
        DesLo = kCir3ScratchSlotA;
      }
      auto DesHi = TryResolveRegSlot(IR, P->DesiredHi);
      if (DesHi) {
        if (!UseTemp(*DesHi)) return Reject(Input.EntryRIP, "undef_temp_des_hi", "CASPair");
      } else {
        const auto C = TryResolveInlineConst(IR, P->DesiredHi, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "unsupported_caspair_desired", "CASPair");
        if (auto E = Emit(Cir3Op::Const, W, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask(W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "CASPair");
        }
        DesHi = kCir3ScratchSlotB;
      }
      if (TotalStores + 2u > kCir3MaxStores) return Reject(Input.EntryRIP, "multiple_stores_unsupported", "CASPair");
      if (Records.size() >= kCir3MaxRecords) return Reject(Input.EntryRIP, "record_count_overflow", "CASPair");
      Cir3Record Stage;
      Stage.Op = static_cast<uint8_t>(Cir3Op::CasPair);
      Stage.Width = W;
      Stage.Dst = 0u;
      Stage.Src = *DesLo;
      Stage.Src2 = *DesHi;
      Stage.FlagsMode = 0u;
      Stage.Reserved = 0u;
      Stage.Imm = 0u;
      Records.push_back(Stage);
      LastLoadRecIdx.reset();
      LastLoadDstSlot.reset();
      auto ExpLo = TryResolveRegSlot(IR, P->ExpectedLo);
      if (ExpLo) {
        if (!UseTemp(*ExpLo)) return Reject(Input.EntryRIP, "undef_temp_exp_lo", "CASPair");
      } else {
        const auto C = TryResolveInlineConst(IR, P->ExpectedLo, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "unsupported_caspair_expected", "CASPair");
        if (auto E = Emit(Cir3Op::Const, W, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask(W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "CASPair");
        }
        ExpLo = kCir3ScratchSlotA;
      }
      auto ExpHi = TryResolveRegSlot(IR, P->ExpectedHi);
      if (ExpHi) {
        if (!UseTemp(*ExpHi)) return Reject(Input.EntryRIP, "undef_temp_exp_hi", "CASPair");
      } else {
        const auto C = TryResolveInlineConst(IR, P->ExpectedHi, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "unsupported_caspair_expected", "CASPair");
        if (auto E = Emit(Cir3Op::Const, W, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask(W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "CASPair");
        }
        ExpHi = kCir3ScratchSlotB;
      }
      if (PendingAfHelper &&
          (*OutLo == PendingAfHelper->Src1 || *OutHi == PendingAfHelper->Src1 ||
           (!PendingAfHelper->IsNot && (*OutLo == PendingAfHelper->Src2 || *OutHi == PendingAfHelper->Src2)))) {
        if (Records.size() + 1u >= kCir3MaxRecords) return Reject(Input.EntryRIP, "record_count_overflow", "CASPair");
        const auto H = *PendingAfHelper;
        PendingAfHelper.reset();
        if (H.IsNot) {
          Records.push_back(Cir3Record{static_cast<uint8_t>(Cir3Op::Not), 4u, H.Slot, H.Src1, 0u, 0u, 0u, 0u});
        } else {
          Records.push_back(Cir3Record{static_cast<uint8_t>(Cir3Op::Xor), 4u, H.Slot, H.Src1, H.Src2, 0u, 0u, 0u});
        }
        if (IsTempSlot(H.Slot)) DefinedTempMask |= TempBit(H.Slot);
        InvalidateWrittenSlot(H.Slot);
      }
      if (Records.size() >= kCir3MaxRecords) return Reject(Input.EntryRIP, "record_count_overflow", "CASPair");
      Cir3Record Exec;
      Exec.Op = static_cast<uint8_t>(Cir3Op::CasPair);
      Exec.Width = W;
      Exec.Dst = *OutLo;
      Exec.Src = *Base;
      Exec.Src2 = *OutHi;
      Exec.FlagsMode = 1u;
      Exec.Reserved = static_cast<uint16_t>((static_cast<uint16_t>(*ExpLo) << 8) | static_cast<uint16_t>(*ExpHi));
      Exec.Imm = 0u;
      Records.push_back(Exec);
      if (AllowMultiBlock) B.HasLoadOrRet = true;
      SawStore = true;
      TotalStores += 2u;
      if (IsTempSlot(*OutLo)) DefinedTempMask |= TempBit(*OutLo);
      if (IsTempSlot(*OutHi)) DefinedTempMask |= TempBit(*OutHi);
      InvalidateWrittenSlot(*OutLo);
      InvalidateWrittenSlot(*OutHi);
      LastLoadRecIdx.reset();
      LastLoadDstSlot.reset();
      break;
    }
    case FEXCore::IR::IROps::OP_WASMVLOADCONTEXTELEMENT: {
      // H3 W425 / VectorMemoryElementOps.cpp:161-225 -> LoadCtxField (fm=1..5) + VecInsertElem (0 new wire opcodes).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_load_ctx_elem", "WasmVLoadContextElement");
      }
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmVLoadContextElement>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto SrcV = FprSlotForReg(IR, P->DstSrc);
      const auto IdxC = TryResolveInlineConst(IR, P->ContextIndex, Input.EntryRIP);
      if (!Dst || !SrcV || !IdxC || P->Lane >= (16u / EW)) {
        return Reject(Input.EntryRIP, "unsupported_vec_load_ctx_elem", "WasmVLoadContextElement");
      }
      if (P->Stride == 0u || *IdxC > UINT64_MAX / static_cast<uint64_t>(P->Stride)) {
        return Reject(Input.EntryRIP, "ctx_offset_overflow", "WasmVLoadContextElement");
      }
      const uint64_t CtxOff = (*IdxC) * static_cast<uint64_t>(P->Stride);
      uint8_t Fm = 0xffu;
      uint8_t FieldW = EW;
      bool MaskByte = false;
      if (EW == 8u && CtxOff == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.fs_cached))) {
        Fm = 1u;
      } else if (EW == 8u && CtxOff == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.gs_cached))) {
        Fm = 2u;
      } else if (EW == 4u && CtxOff == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr))) {
        Fm = 3u;
      } else if (EW == 2u && CtxOff == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.FCW))) {
        Fm = 4u;
      } else if (EW == 1u && CtxOff == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.AbridgedFTW))) {
        Fm = 5u; FieldW = 2u; MaskByte = true;
      } else {
        return Reject(Input.EntryRIP, "unsupported_vec_load_ctx_elem_offset", "WasmVLoadContextElement");
      }
      if (auto E = Emit(Cir3Op::LoadCtxField, FieldW, kCir3ScratchSlotA, 0u, 0u, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmVLoadContextElement");
      }
      if (MaskByte) {
        if (auto E = Emit(Cir3Op::And, 4u, kCir3ScratchSlotA, kCir3ScratchSlotA, 0u, kCir3FlagImmMode, 0xffu); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "WasmVLoadContextElement");
        }
      }
      if (*SrcV != *Dst) {
        if (auto E = Emit(Cir3Op::VecMov, 16u, *Dst, *SrcV, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "WasmVLoadContextElement");
        }
      }
      if (auto E = Emit(Cir3Op::VecInsertElem, EW, *Dst, *Dst, kCir3ScratchSlotA, 0u, P->Lane); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "WasmVLoadContextElement");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VLOADVECTORELEMENT:
    case FEXCore::IR::IROps::OP_WASMVLOADVECTORELEMENT: {
      // H3 W420 / VectorMemoryElementOps.cpp:159-235 -> Load(EW) + optional VecMov + VecInsertElem.
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_load_elem", "VLoadVectorElement");
      }
      const bool IsW = (IROp->Op == FEXCore::IR::IROps::OP_WASMVLOADVECTORELEMENT);
      const auto DstSrc = IsW ? IR.GetOp<FEXCore::IR::IROp_WasmVLoadVectorElement>(CN)->DstSrc : IR.GetOp<FEXCore::IR::IROp_VLoadVectorElement>(CN)->DstSrc;
      const auto Addr   = IsW ? IR.GetOp<FEXCore::IR::IROp_WasmVLoadVectorElement>(CN)->Addr   : IR.GetOp<FEXCore::IR::IROp_VLoadVectorElement>(CN)->Addr;
      const uint8_t Idx = IsW ? IR.GetOp<FEXCore::IR::IROp_WasmVLoadVectorElement>(CN)->Index  : IR.GetOp<FEXCore::IR::IROp_VLoadVectorElement>(CN)->Index;
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto SrcV = FprSlotForReg(IR, DstSrc);
      const auto Base = TryResolveRegSlot(IR, Addr);
      if (!Dst || !SrcV || !Base || Idx >= (16u / EW)) {
        return Reject(Input.EntryRIP, "unsupported_vec_load_elem", "VLoadVectorElement");
      }
      if (auto E = Emit(Cir3Op::Load, EW, kCir3ScratchSlotA, *Base, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VLoadVectorElement");
      }
      if (*SrcV != *Dst) {
        if (auto E = Emit(Cir3Op::VecMov, 16u, *Dst, *SrcV, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "VLoadVectorElement");
        }
      }
      if (auto E = Emit(Cir3Op::VecInsertElem, EW, *Dst, *Dst, kCir3ScratchSlotA, 0u, Idx); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VLoadVectorElement");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSTOREVECTORELEMENT: {
      // H3 W420 / VectorMemoryElementOps.cpp:238-265 -> VecExtractElem + Store(EW).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_store_elem", "VStoreVectorElement");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VStoreVectorElement>(CN);
      const auto SrcV = FprSlotForReg(IR, V->Value);
      const auto Base = TryResolveRegSlot(IR, V->Addr);
      if (!SrcV || !Base || V->Index >= (16u / EW)) {
        return Reject(Input.EntryRIP, "unsupported_vec_store_elem", "VStoreVectorElement");
      }
      if (auto E = Emit(Cir3Op::VecExtractElem, EW, kCir3ScratchSlotA, *SrcV, 0u, 0u, V->Index); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VStoreVectorElement");
      }
      if (auto E = Emit(Cir3Op::Store, EW, 0u, *Base, kCir3ScratchSlotA, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VStoreVectorElement");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSHA1H: {
      // H3 W418 / SHA1Ops.cpp:204-218 -> VecAluExt(70u, fm=86), w=4, zero flags.
      if (IROp->Size != FEXCore::IR::OpSize::i32Bit) return Reject(Input.EntryRIP, "unsupported_sha", "VSha1H");
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha1H>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, V->Src);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VSha1H");
      if (auto E = Emit(Cir3Op::VecAluExt, 4u, *Dst, *Src, 0u, 86u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VSha1H");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSHA1SU1:
    case FEXCore::IR::IROps::OP_VSHA256U0:
    case FEXCore::IR::IROps::OP_VSHA256U1: {
      // H3 W418 / SHA1Ops.cpp:220-255 & SHA256Ops.cpp:308-375 -> VecAluExt(70u, fm=87..89), w=16.
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) return Reject(Input.EntryRIP, "unsupported_sha", "VShaBin");
      uint8_t Fm = 87u;
      FEXCore::IR::OrderedNodeWrapper S1 {}, S2 {};
      const char* OpName = "VSha1SU1";
      if (IROp->Op == FEXCore::IR::IROps::OP_VSHA1SU1) { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha1SU1>(CN); S1 = V->Src1; S2 = V->Src2; Fm = 87u; OpName = "VSha1SU1"; }
      else if (IROp->Op == FEXCore::IR::IROps::OP_VSHA256U0) { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha256U0>(CN); S1 = V->Src1; S2 = V->Src2; Fm = 88u; OpName = "VSha256U0"; }
      else { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha256U1>(CN); S1 = V->Src1; S2 = V->Src2; Fm = 89u; OpName = "VSha256U1"; }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, S1);
      const auto Src2 = FprSlotForReg(IR, S2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src1, *Src2, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSHA1C:
    case FEXCore::IR::IROps::OP_VSHA1P:
    case FEXCore::IR::IROps::OP_VSHA1M:
    case FEXCore::IR::IROps::OP_VSHA256H:
    case FEXCore::IR::IROps::OP_VSHA256H2:
    case FEXCore::IR::IROps::OP_WASMSHA256RNDS2:
    case FEXCore::IR::IROps::OP_VTBL2:
    case FEXCore::IR::IROps::OP_VTBX1: {
      // H3 W418 / 3-vec ops via VecBsl(73u, fm=1..8, rsv=src3), w=16, zero flags.
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) return Reject(Input.EntryRIP, "unsupported_vec_tri", "VTri");
      uint8_t Fm = 1u;
      FEXCore::IR::OrderedNodeWrapper S1 {}, S2 {}, S3 {};
      const char* OpName = "VTri";
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_VSHA1C:          { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha1C>(CN); S1 = V->Src1; S2 = V->Src2; S3 = V->Src3; Fm = 1u; OpName = "VSha1C"; break; }
      case FEXCore::IR::IROps::OP_VSHA1P:          { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha1P>(CN); S1 = V->Src1; S2 = V->Src2; S3 = V->Src3; Fm = 2u; OpName = "VSha1P"; break; }
      case FEXCore::IR::IROps::OP_VSHA1M:          { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha1M>(CN); S1 = V->Src1; S2 = V->Src2; S3 = V->Src3; Fm = 3u; OpName = "VSha1M"; break; }
      case FEXCore::IR::IROps::OP_VSHA256H:        { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha256H>(CN); S1 = V->Src1; S2 = V->Src2; S3 = V->Src3; Fm = 4u; OpName = "VSha256H"; break; }
      case FEXCore::IR::IROps::OP_VSHA256H2:       { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha256H2>(CN); S1 = V->Src1; S2 = V->Src2; S3 = V->Src3; Fm = 5u; OpName = "VSha256H2"; break; }
      case FEXCore::IR::IROps::OP_WASMSHA256RNDS2: { const auto* V = IR.GetOp<FEXCore::IR::IROp_WasmSHA256RNDS2>(CN); S1 = V->CDGH; S2 = V->ABEF; S3 = V->WK; Fm = 6u; OpName = "WasmSHA256RNDS2"; break; }
      case FEXCore::IR::IROps::OP_VTBL2:           { const auto* V = IR.GetOp<FEXCore::IR::IROp_VTBL2>(CN); S1 = V->VectorTable1; S2 = V->VectorTable2; S3 = V->VectorIndices; Fm = 7u; OpName = "VTBL2"; break; }
      default:                                     { const auto* V = IR.GetOp<FEXCore::IR::IROp_VTBX1>(CN); S1 = V->VectorSrcDst; S2 = V->VectorTable; S3 = V->VectorIndices; Fm = 8u; OpName = "VTBX1"; break; }
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, S1);
      const auto Src2 = FprSlotForReg(IR, S2);
      const auto Src3 = FprSlotForReg(IR, S3);
      if (!Dst || !Src1 || !Src2 || !Src3) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecBsl, 16u, *Dst, *Src1, *Src2, Fm, 0u, *Src3); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VAESIMC: {
      // H3 W417 / AESCryptoOps.cpp:195-206 -> VecAluExt(70u, fm=64), zero flags.
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) return Reject(Input.EntryRIP, "unsupported_vaes", "VAESImc");
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VAESImc>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, V->Vector);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VAESImc");
      if (auto E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src, 0u, 64u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VAESImc");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VAESENC:
    case FEXCore::IR::IROps::OP_VAESENCLAST:
    case FEXCore::IR::IROps::OP_VAESDEC:
    case FEXCore::IR::IROps::OP_VAESDECLAST: {
      // H3 W417 / AESCryptoOps.cpp:209-269 -> VecAluExt(70u, fm=65..68), zero flags.
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) return Reject(Input.EntryRIP, "unsupported_vaes", "VAES");
      uint8_t Fm = 65u;
      FEXCore::IR::OrderedNodeWrapper State {}, Key {};
      const char* OpName = "VAESEnc";
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_VAESENC:     { const auto* V = IR.GetOp<FEXCore::IR::IROp_VAESEnc>(CN); State = V->State; Key = V->Key; Fm = 65u; OpName = "VAESEnc"; break; }
      case FEXCore::IR::IROps::OP_VAESENCLAST: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VAESEncLast>(CN); State = V->State; Key = V->Key; Fm = 66u; OpName = "VAESEncLast"; break; }
      case FEXCore::IR::IROps::OP_VAESDEC:     { const auto* V = IR.GetOp<FEXCore::IR::IROp_VAESDec>(CN); State = V->State; Key = V->Key; Fm = 67u; OpName = "VAESDec"; break; }
      default:                                 { const auto* V = IR.GetOp<FEXCore::IR::IROp_VAESDecLast>(CN); State = V->State; Key = V->Key; Fm = 68u; OpName = "VAESDecLast"; break; }
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, State);
      const auto Src2 = FprSlotForReg(IR, Key);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src1, *Src2, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VAESKEYGENASSIST: {
      // H3 W417 / AESCryptoOps.cpp:271-301 -> VecShiftI(71u, fm=11, imm=RCON), zero flags.
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) return Reject(Input.EntryRIP, "unsupported_vaes", "VAESKeyGenAssist");
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VAESKeyGenAssist>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, V->Src);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VAESKeyGenAssist");
      if (auto E = Emit(Cir3Op::VecShiftI, 16u, *Dst, *Src, 0u, 11u, V->RCON); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VAESKeyGenAssist");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VLOADTWOGPRS: {
      // H3 W417 / VectorFromGPROps.cpp:22-40 -> VecAluExt(70u, fm=69), zero flags.
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || IROp->ElementSize != FEXCore::IR::OpSize::i64Bit) {
        return Reject(Input.EntryRIP, "unsupported_vloadtwogprs", "VLoadTwoGPRs");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VLoadTwoGPRs>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!Dst) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VLoadTwoGPRs");
      auto Lo = TryResolveRegSlot(IR, V->Lower);
      if (!Lo) {
        const auto C = TryResolveInlineConst(IR, V->Lower, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "unsupported_vloadtwogprs_lo", "VLoadTwoGPRs");
        if (auto E = Emit(Cir3Op::Const, 8u, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, *C); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "VLoadTwoGPRs");
        }
        Lo = kCir3ScratchSlotA;
      }
      auto Hi = TryResolveRegSlot(IR, V->Upper);
      if (!Hi) {
        const auto C = TryResolveInlineConst(IR, V->Upper, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "unsupported_vloadtwogprs_hi", "VLoadTwoGPRs");
        if (auto E = Emit(Cir3Op::Const, 8u, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, *C); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "VLoadTwoGPRs");
        }
        Hi = kCir3ScratchSlotB;
      }
      if (auto E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Lo, *Hi, 69u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VLoadTwoGPRs");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_NZCVSELECTV: {
      // H3 W417 / VectorConditionalOps.cpp:46-65 -> VecAluExt(70u, fm=70+jcc), zero flags.
      const uint8_t W = static_cast<uint8_t>(IROp->Size);
      const auto* Sel = IR.GetOp<FEXCore::IR::IROp_NZCVSelectV>(CN);
      const auto Jcc = MapCondClassToX86Jcc(Sel->Cond);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto SrcT = FprSlotForReg(IR, Sel->TrueVal);
      const auto SrcF = FprSlotForReg(IR, Sel->FalseVal);
      if ((W != 4u && W != 8u && W != 16u) || !Jcc || !Dst || !SrcT || !SrcF) {
        return Reject(Input.EntryRIP, "unsupported_nzcvselectv", "NZCVSelectV");
      }
      if (auto E = Emit(Cir3Op::VecAluExt, W, *Dst, *SrcT, *SrcF, static_cast<uint8_t>(70u + *Jcc), 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "NZCVSelectV");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_CRC32: {
      // H3 W416 / ChecksumOps.cpp:50-80 -> Cir3Op::Crc32 (75u), zero flags.
      const auto* Crc = IR.GetOp<FEXCore::IR::IROp_CRC32>(CN);
      const auto SW = MemSizeToWidth(Crc->SrcSize);
      const auto Dst = SlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (IROp->Size != FEXCore::IR::OpSize::i32Bit || !SW || !Dst) {
        return Reject(Input.EntryRIP, "unsupported_crc32", "CRC32");
      }
      auto Src1 = TryResolveRegSlot(IR, Crc->Src1);
      if (!Src1) {
        const auto C1 = TryResolveInlineConst(IR, Crc->Src1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_crc32_src1", "CRC32");
        if (auto E = Emit(Cir3Op::Const, 4u, kCir3ScratchSlotA, 0u, 0u, kCir3FlagImmMode, (*C1) & 0xffff'ffffULL); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "CRC32");
        }
        Src1 = kCir3ScratchSlotA;
      }
      auto Src2 = TryResolveRegSlot(IR, Crc->Src2);
      if (!Src2) {
        const auto C2 = TryResolveInlineConst(IR, Crc->Src2, Input.EntryRIP);
        if (!C2) return Reject(Input.EntryRIP, "unsupported_crc32_src2", "CRC32");
        const uint8_t CW = (*SW < 4u) ? uint8_t{4u} : *SW;
        if (auto E = Emit(Cir3Op::Const, CW, kCir3ScratchSlotB, 0u, 0u, kCir3FlagImmMode, (*C2) & WidthMask(*SW)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "CRC32");
        }
        Src2 = kCir3ScratchSlotB;
      }
      if (auto E = Emit(Cir3Op::Crc32, *SW, *Dst, *Src1, *Src2, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "CRC32");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_PCLMUL: {
      // H3 W416 / ChecksumCarrylessOps.cpp:25-70 -> VecAluExt(70u, fm=60..63), zero flags.
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_pclmul", "PCLMUL");
      }
      const auto* Pm = IR.GetOp<FEXCore::IR::IROp_PCLMUL>(CN);
      const uint8_t Fm = static_cast<uint8_t>(60u | (Pm->Selector & 1u) | (((Pm->Selector >> 4) & 1u) << 1));
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, Pm->Src1);
      const auto Src2 = FprSlotForReg(IR, Pm->Src2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "PCLMUL");
      if (auto E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src1, *Src2, Fm, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "PCLMUL");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VADDP: {
      // H3 W416 / VectorPairwiseOps.cpp:52-80 -> VecAluExt(70u, fm=58), zero flags.
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_pairwise", "VAddP");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VAddP>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src1 = FprSlotForReg(IR, V->VectorLower);
      const auto Src2 = FprSlotForReg(IR, V->VectorUpper);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VAddP");
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src1, *Src2, 58u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VAddP");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSQXTN: {
      // H3 W416 / VectorNarrowOps.cpp:99-130 -> VecAluExt(70u, fm=59), zero flags.
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_narrow", "VSQXTN");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VSQXTN>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, V->Vector);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VSQXTN");
      if (auto E = Emit(Cir3Op::VecAluExt, EW, *Dst, *Src, 0u, 59u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "VSQXTN");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VUSHRNI:
    case FEXCore::IR::IROps::OP_VRSHRN:
    case FEXCore::IR::IROps::OP_VUSHRNI2:
    case FEXCore::IR::IROps::OP_VRSHRNPAIR: {
      // H3 W416 / VectorNarrowShiftOps.cpp & VectorRoundedNarrowOps.cpp -> VecShiftI(71u, fm=3..6).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_narrow_shift", "VNarrowShift");
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!Dst) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", "VNarrowShift");
      if (IROp->Op == FEXCore::IR::IROps::OP_VUSHRNI || IROp->Op == FEXCore::IR::IROps::OP_VRSHRN) {
        const bool IsRound = (IROp->Op == FEXCore::IR::IROps::OP_VRSHRN);
        const auto Vec = IsRound ? IR.GetOp<FEXCore::IR::IROp_VRSHRN>(CN)->Vector : IR.GetOp<FEXCore::IR::IROp_VUShrNI>(CN)->Vector;
        const uint8_t Sh = IsRound ? IR.GetOp<FEXCore::IR::IROp_VRSHRN>(CN)->BitShift : IR.GetOp<FEXCore::IR::IROp_VUShrNI>(CN)->BitShift;
        const auto Src = FprSlotForReg(IR, Vec);
        if (!Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", IsRound ? "VRSHRN" : "VUShrNI");
        if (auto E = Emit(Cir3Op::VecShiftI, EW, *Dst, *Src, 0u, IsRound ? 5u : 3u, Sh); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), IsRound ? "VRSHRN" : "VUShrNI");
        }
      } else {
        const bool IsRound = (IROp->Op == FEXCore::IR::IROps::OP_VRSHRNPAIR);
        const auto VL = IsRound ? IR.GetOp<FEXCore::IR::IROp_VRSHRNPair>(CN)->VectorLower : IR.GetOp<FEXCore::IR::IROp_VUShrNI2>(CN)->VectorLower;
        const auto VU = IsRound ? IR.GetOp<FEXCore::IR::IROp_VRSHRNPair>(CN)->VectorUpper : IR.GetOp<FEXCore::IR::IROp_VUShrNI2>(CN)->VectorUpper;
        const uint8_t Sh = IsRound ? IR.GetOp<FEXCore::IR::IROp_VRSHRNPair>(CN)->BitShift : IR.GetOp<FEXCore::IR::IROp_VUShrNI2>(CN)->BitShift;
        const auto Src1 = FprSlotForReg(IR, VL);
        const auto Src2 = FprSlotForReg(IR, VU);
        if (!Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", IsRound ? "VRSHRNPair" : "VUShrNI2");
        if (auto E = Emit(Cir3Op::VecShiftI, EW, *Dst, *Src1, *Src2, IsRound ? 6u : 4u, Sh); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), IsRound ? "VRSHRNPair" : "VUShrNI2");
        }
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSRSHR:
    case FEXCore::IR::IROps::OP_VSQSHL: {
      // H3 W416 / VectorSaturatingShiftOps.cpp:170-208 -> VecShiftI(71u, fm=7..8).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_sat_shift", "VSatShift");
      }
      const bool IsSqshl = (IROp->Op == FEXCore::IR::IROps::OP_VSQSHL);
      const auto Vec = IsSqshl ? IR.GetOp<FEXCore::IR::IROp_VSQSHL>(CN)->Vector : IR.GetOp<FEXCore::IR::IROp_VSRSHR>(CN)->Vector;
      const uint8_t Sh = IsSqshl ? IR.GetOp<FEXCore::IR::IROp_VSQSHL>(CN)->BitShift : IR.GetOp<FEXCore::IR::IROp_VSRSHR>(CN)->BitShift;
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, Vec);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", IsSqshl ? "VSQSHL" : "VSRSHR");
      if (auto E = Emit(Cir3Op::VecShiftI, EW, *Dst, *Src, 0u, IsSqshl ? 8u : 7u, Sh); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), IsSqshl ? "VSQSHL" : "VSRSHR");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VSSHLL:
    case FEXCore::IR::IROps::OP_VSSHLL2: {
      // H3 W416 / VectorSignedWidenShiftOps.cpp:52-88 -> VecShiftI(71u, fm=9..10).
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_widen_shift", "VSSHLL");
      }
      const bool IsHigh = (IROp->Op == FEXCore::IR::IROps::OP_VSSHLL2);
      const auto Vec = IsHigh ? IR.GetOp<FEXCore::IR::IROp_VSSHLL2>(CN)->Vector : IR.GetOp<FEXCore::IR::IROp_VSSHLL>(CN)->Vector;
      const uint8_t Sh = IsHigh ? IR.GetOp<FEXCore::IR::IROp_VSSHLL2>(CN)->BitShift : IR.GetOp<FEXCore::IR::IROp_VSSHLL>(CN)->BitShift;
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Src = FprSlotForReg(IR, Vec);
      if (!Dst || !Src) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", IsHigh ? "VSSHLL2" : "VSSHLL");
      if (auto E = Emit(Cir3Op::VecShiftI, EW, *Dst, *Src, 0u, IsHigh ? 10u : 9u, Sh); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), IsHigh ? "VSSHLL2" : "VSSHLL");
      }
      break;
    }
    case FEXCore::IR::IROps::OP_VADD:
    case FEXCore::IR::IROps::OP_VSUB: {
      // H3 W361 / VectorOps.cpp:362-400: 128-bit wrapping lane add/sub -> VecAddI (57u) / VecSubI (58u).
      const bool IsSub = (IROp->Op == FEXCore::IR::IROps::OP_VSUB);
      const char* OpName = IsSub ? "VSub" : "VAdd";
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i8Bit)  ? uint8_t{1u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i16Bit) ? uint8_t{2u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || EW == 0u) {
        return Reject(Input.EntryRIP, "unsupported_vec_arith", OpName);
      }
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      const auto Vec1 = IsSub ? IR.GetOp<FEXCore::IR::IROp_VSub>(CN)->Vector1
                              : IR.GetOp<FEXCore::IR::IROp_VAdd>(CN)->Vector1;
      const auto Vec2 = IsSub ? IR.GetOp<FEXCore::IR::IROp_VSub>(CN)->Vector2
                              : IR.GetOp<FEXCore::IR::IROp_VAdd>(CN)->Vector2;
      const auto Src1 = FprSlotForReg(IR, Vec1);
      const auto Src2 = FprSlotForReg(IR, Vec2);
      if (!Dst || !Src1 || !Src2) return Reject(Input.EntryRIP, "non_fprfixed_vec_op", OpName);
      if (auto E = Emit(IsSub ? Cir3Op::VecSubI : Cir3Op::VecAddI, EW, *Dst, *Src1, *Src2, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }
    case FEXCore::IR::IROps::OP_LOADNAMEDVECTORCONSTANT: {
      // H1 W406 + H3 W418b: lower NAMED_VECTOR_ZERO -> VecXor(dst,dst,dst) and any
      // pool entry < NAMED_VECTOR_CONST_POOL_MAX -> VecAluExt fm=90 (lo64) [+ fm=91 (hi64)].
      const auto* L = IR.GetOp<FEXCore::IR::IROp_LoadNamedVectorConstant>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!Dst || (IROp->Size != FEXCore::IR::OpSize::i128Bit &&
                   IROp->Size != FEXCore::IR::OpSize::i64Bit &&
                   IROp->Size != FEXCore::IR::OpSize::i32Bit)) {
        return Reject(Input.EntryRIP, "unsupported_named_vec_const", "LoadNamedVectorConstant");
      }
      if (L->Constant == FEXCore::IR::NamedVectorConstant::NAMED_VECTOR_ZERO) {
        if (auto E = Emit(Cir3Op::VecXor, 16u, *Dst, *Dst, *Dst, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "LoadNamedVectorConstant");
        }
        break;
      }
      const uint32_t Idx = static_cast<uint32_t>(L->Constant);
      if (Input.NamedVectorConstants == nullptr ||
          Idx >= static_cast<uint32_t>(FEXCore::IR::NamedVectorConstant::NAMED_VECTOR_CONST_POOL_MAX)) {
        return Reject(Input.EntryRIP, "unsupported_named_vec_const", "LoadNamedVectorConstant");
      }
      const auto* Table = static_cast<const uint8_t*>(Input.NamedVectorConstants);
      uint64_t Lo = 0u, Hi = 0u;
      std::memcpy(&Lo, Table + static_cast<size_t>(Idx) * 16u, 8u);
      std::memcpy(&Hi, Table + static_cast<size_t>(Idx) * 16u + 8u, 8u);
      if (IROp->Size == FEXCore::IR::OpSize::i32Bit) { Lo &= 0xffff'ffffULL; Hi = 0ULL; }
      else if (IROp->Size == FEXCore::IR::OpSize::i64Bit) { Hi = 0ULL; }
      if (auto E = Emit(Cir3Op::VecAluExt, 8u, *Dst, 0u, 0u, 90u, Lo); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "LoadNamedVectorConstant");
      }
      if (Hi != 0ULL) {
        if (auto E = Emit(Cir3Op::VecAluExt, 8u, *Dst, 0u, 0u, 91u, Hi); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "LoadNamedVectorConstant");
        }
      }
      break;
    }
    case FEXCore::IR::IROps::OP_LOADNAMEDVECTORINDEXEDCONSTANT: {
      const auto* L = IR.GetOp<FEXCore::IR::IROp_LoadNamedVectorIndexedConstant>(CN);
      const auto Dst = FprSlotForPhysReg(FEXCore::IR::PhysicalRegister(CN));
      if (!Dst || (IROp->Size != FEXCore::IR::OpSize::i64Bit && IROp->Size != FEXCore::IR::OpSize::i128Bit)) {
        return Reject(Input.EntryRIP, "unsupported_indexed_vec_const", "LoadNamedVectorIndexedConstant");
      }
      const auto Table = FEXCore::CPU::CPUBackend::GetIndexedVectorConstantData(L->Constant);
      const std::size_t RegBytes = static_cast<std::uint8_t>(IROp->Size);
      if (L->Index % RegBytes != 0 || L->Index > Table.size() || RegBytes > Table.size() - L->Index) {
        return Reject(Input.EntryRIP, "oob_indexed_vec_const", "LoadNamedVectorIndexedConstant");
      }
      uint64_t Lo = 0u, Hi = 0u;
      std::memcpy(&Lo, Table.data() + L->Index, 8u);
      if (RegBytes == 16u) {
        std::memcpy(&Hi, Table.data() + L->Index + 8u, 8u);
      }
      if (Lo == 0u && Hi == 0u) {
        if (auto E = Emit(Cir3Op::VecXor, 16u, *Dst, *Dst, *Dst, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "LoadNamedVectorIndexedConstant");
        }
      } else {
        if (auto E = Emit(Cir3Op::VecAluExt, 8u, *Dst, 0u, 0u, 90u, Lo); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "LoadNamedVectorIndexedConstant");
        }
        if (Hi != 0u) {
          if (auto E = Emit(Cir3Op::VecAluExt, 8u, *Dst, 0u, 0u, 91u, Hi); !E.empty()) {
            return Reject(Input.EntryRIP, std::move(E), "LoadNamedVectorIndexedConstant");
          }
        }
      }
      break;
    }
    default:
      return Reject(Input.EntryRIP, "unsupported_ir_op", std::string(FEXCore::IR::GetName(IROp->Op)));
    }
  }

  if (PendingAfHelper) return Reject(Input.EntryRIP, "dangling_af_helper");
  if (PendingStoreRip) return Reject(Input.EntryRIP, "dangling_store_rip");
  if (CarryInvertReg.has_value()) return Reject(Input.EntryRIP, "dangling_carry_invert");
  if (!SawTerm) return Reject(Input.EntryRIP, "missing_terminator");
  // H1 W366: conservative intra-block dead-flag & no-op copy pruning.
  // All flags are live at block exit so terminator/cross-block semantics are preserved.
  {
    bool LiveNzcv = true;
    bool LivePf = true;
    bool LiveAf = true;
    std::vector<uint8_t> Keep(B.Records.size(), 1u);
    size_t KeptCount = B.Records.size();
    // H1 W400: skip trailing CIR4 temp_pred record — C1 exec_cir4_multiblock evaluates it
    // strictly locally without writing guest NZCV, so it must NOT kill LiveNzcv for earlier ops!
    const size_t LivenessStart =
        ((B.EdgeFlags & kCir4EdgeTempPred) != 0u && !B.Records.empty())
            ? (B.Records.size() - 1u)
            : B.Records.size();
    for (size_t i = LivenessStart; i > 0u; --i) {
      Cir3Record& R = B.Records[i - 1u];
      const Cir3Op Op = static_cast<Cir3Op>(R.Op);
      if (Op == Cir3Op::Copy && R.Width == 8u && R.Dst == R.Src && R.FlagsMode == 0u && R.Imm == 0u) {
        if (KeptCount > 1u || TermKind != static_cast<uint8_t>(Cir3TermKind::StraightLine)) {
          Keep[i - 1u] = 0u;
          --KeptCount;
        }
        continue;
      }
      if (Op == Cir3Op::StoreNzcv) {
        if (!LiveNzcv) {
          if (KeptCount > 1u || TermKind != static_cast<uint8_t>(Cir3TermKind::StraightLine)) {
            Keep[i - 1u] = 0u;
            --KeptCount;
          }
        } else {
          LiveNzcv = false;
        }
        continue;
      }
      if (Op == Cir3Op::StorePf) {
        if (!LivePf) {
          if (KeptCount > 1u || TermKind != static_cast<uint8_t>(Cir3TermKind::StraightLine)) {
            Keep[i - 1u] = 0u;
            --KeptCount;
          }
        } else {
          LivePf = false;
        }
        continue;
      }
      if (Op == Cir3Op::StoreAf) {
        if (!LiveAf) {
          if (KeptCount > 1u || TermKind != static_cast<uint8_t>(Cir3TermKind::StraightLine)) {
            Keep[i - 1u] = 0u;
            --KeptCount;
          }
        } else {
          LiveAf = false;
        }
        continue;
      }
      if (Op == Cir3Op::LoadNzcv) { LiveNzcv = true; continue; }
      if (Op == Cir3Op::LoadPf) { LivePf = true; continue; }
      if (Op == Cir3Op::LoadAf) { LiveAf = true; continue; }
      if (Op == Cir3Op::ShiftFlags) { LiveNzcv = true; LivePf = true; continue; }
      if (Op == Cir3Op::CondSubNZCV || Op == Cir3Op::CondAddNZCV) { LiveNzcv = true; continue; }
      if (Op == Cir3Op::RmifNzcv) { LiveNzcv = true; continue; }
      if (Op == Cir3Op::Select || Op == Cir3Op::SelectCc) { LiveNzcv = true; LivePf = true; continue; }
      if (Op == Cir3Op::VecAluExt && R.FlagsMode >= 70u && R.FlagsMode <= 85u) {
        if (R.FlagsMode == 80u || R.FlagsMode == 81u) {
          LivePf = true;
        } else {
          LiveNzcv = true;
        }
        continue;
      }
      if (Op == Cir3Op::AdcSbb) { LiveNzcv = true; } // reads CF before writing
      if (Op == Cir3Op::ShiftNzcv || Op == Cir3Op::BitTest || Op == Cir3Op::RotateFlags) {
        // Conditional/partial flag updates do not kill prior flag liveness.
        continue;
      }
      if (Op == Cir3Op::Add || Op == Cir3Op::Sub || Op == Cir3Op::And ||
          Op == Cir3Op::Or || Op == Cir3Op::Xor) {
        const bool IsAddSub = (Op == Cir3Op::Add || Op == Cir3Op::Sub);
        const bool HadWritePF = (R.FlagsMode & kCir3FlagWritePF) != 0u;
        const bool HadWriteAF = (R.FlagsMode & kCir3FlagWriteAF) != 0u;
        const bool KeepAF = HadWriteAF && LiveAf;
        if ((R.FlagsMode & kCir3FlagWriteNZCV) != 0u) {
          if (!LiveNzcv) R.FlagsMode &= static_cast<uint8_t>(~kCir3FlagWriteNZCV);
          else LiveNzcv = false;
        }
        // H3 W439: AF is stored as (af_raw ^ pf_raw) & 0x10u. While AF is live:
        // - Stripping WritePF removes af_raw ^= 0x10u compensation (and changes
        //   Add/Sub WriteAF from a^b to a^b^res^pf_raw).
        // - WritePF without WriteAF reads prior pf_raw for bit-4 compensation.
        // - Add/Sub WriteAF without WritePF reads prior pf_raw.
        const bool KeepPF = HadWritePF && (LivePf || LiveAf);
        if (HadWritePF && !KeepPF) {
          R.FlagsMode &= static_cast<uint8_t>(~kCir3FlagWritePF);
        }
        if (HadWriteAF && !KeepAF) {
          R.FlagsMode &= static_cast<uint8_t>(~kCir3FlagWriteAF);
        }
        if (KeepPF) {
          LivePf = (LiveAf && !KeepAF);
        }
        if (KeepAF) {
          LiveAf = false;
          if (IsAddSub && !KeepPF) {
            LivePf = true;
          }
        }
        if ((R.FlagsMode & kCir3FlagDiscardDst) != 0u &&
            (R.FlagsMode & (kCir3FlagWriteNZCV | kCir3FlagWritePF | kCir3FlagWriteAF)) == 0u) {
          if (KeptCount > 1u || TermKind != static_cast<uint8_t>(Cir3TermKind::StraightLine)) {
            Keep[i - 1u] = 0u;
            --KeptCount;
          }
        }
      }
    }
    if (KeptCount < B.Records.size()) {
      std::vector<Cir3Record> Compact;
      Compact.reserve(KeptCount);
      for (size_t i = 0u; i < B.Records.size(); ++i) {
        if (Keep[i]) Compact.push_back(B.Records[i]);
      }
      B.Records.swap(Compact);
    }
  }
  B.TermKind = TermKind;
  B.CondKind = CondKind;
  B.FtTarget = FallthroughRIP;
  B.TkTarget = TakenRIP;
  B.SawTerm = SawTerm;
  return std::nullopt;
  }; // end LowerBlock

  // Fast compact CIR3 path for 1-block and 3-block (CondJump + 2 exit stubs).
  if (Blocks.size() == 1u || Blocks.size() == 3u) {
    LoweredBlock B0;
    if (auto Err = LowerBlock(0u, false, B0); !Err.has_value()) {
      const uint32_t EffInsns = (Input.ExpectedGuestInsns > 0u) ? Input.ExpectedGuestInsns : B0.GuestInsns;
      if (EffInsns < kCir3MinGuestInsns || EffInsns > kCir3MaxGuestInsns) return Reject(Input.EntryRIP, "guest_insn_count_invalid");
      if (B0.TermKind == static_cast<uint8_t>(Cir3TermKind::StraightLine) && B0.Records.empty()) return Reject(Input.EntryRIP, "empty_straightline_region");
      const uint32_t RecCount = static_cast<uint32_t>(B0.Records.size());
      const uint32_t TotalBytes = static_cast<uint32_t>(kCir3HeaderBytes + kCir3RecordBytes * RecCount);
      std::vector<uint8_t> Bytes;
      Bytes.reserve(TotalBytes);
      for (uint8_t M : kCir3Magic) AppendU8(Bytes, M);
      AppendU32LE(Bytes, TotalBytes);
      AppendU64LE(Bytes, Input.EntryRIP);
      AppendU64LE(Bytes, B0.FtTarget);
      AppendU64LE(Bytes, B0.TkTarget);
      AppendU8(Bytes, B0.TermKind);
      AppendU8(Bytes, B0.CondKind);
      AppendU16LE(Bytes, static_cast<uint16_t>(EffInsns));
      AppendU32LE(Bytes, RecCount);
      for (const auto& R : B0.Records) {
        AppendU8(Bytes, R.Op); AppendU8(Bytes, R.Width); AppendU8(Bytes, R.Dst);
        AppendU8(Bytes, R.Src); AppendU8(Bytes, R.Src2); AppendU8(Bytes, R.FlagsMode);
        AppendU16LE(Bytes, R.Reserved); AppendU64LE(Bytes, R.Imm);
      }
      ColdIR2BExportResult Out;
      Out.Success = true;
      Out.EntryRIP = Input.EntryRIP;
      Out.FallthroughRIP = B0.FtTarget;
      Out.TakenRIP = B0.TkTarget;
      Out.TermKind = B0.TermKind;
      Out.CondKind = B0.CondKind;
      Out.GuestInsns = static_cast<uint16_t>(EffInsns);
      Out.RecordCount = RecCount;
      Out.Cir3Bytes = std::move(Bytes);
      return Out;
    } else if (Blocks.size() == 1u) {
      return *Err;
    }
    // Blocks.size() == 3u fell out of compact stub path -> try CIR4 below.
  }

  // ===== CIR4 multi-block export (2..8 blocks, <= 128 recs, <= 2088 B) =====
  const size_t NB = Blocks.size();
  std::vector<LoweredBlock> LB(NB);
  uint32_t TotalRecs = 0u;
  uint32_t TotalGuestInsns = 0u;
  for (size_t i = 0; i < NB; ++i) {
    if (auto Err = LowerBlock(i, true, LB[i])) {
      return *Err;
    }
    // Prefer exact per-block instruction count from FrontendDecoder::GetDecodedBlockInfo()
    // when matched uniquely by EntryRIP + CodeBlock::GuestEntryOffset across real
    // GuestBlockBoundary blocks (synthetic exit stubs leave GuestEntryOffset == 0).
    if (!Input.BlockGuestInsns.empty() && Blocks[i].GuestBlockBoundary) {
      const uint64_t BlkPC = Input.EntryRIP + static_cast<uint64_t>(Blocks[i].GuestEntryOffset);
      uint32_t DupCount = 0u;
      for (size_t j = 0; j < NB; ++j) {
        if (Blocks[j].GuestBlockBoundary && Blocks[j].GuestEntryOffset == Blocks[i].GuestEntryOffset) ++DupCount;
      }
      if (DupCount == 1u) {
        uint32_t MatchCount = 0u;
        uint32_t ExactInsns = 0u;
        for (const auto& [PC, N] : Input.BlockGuestInsns) {
          if (PC == BlkPC) { ++MatchCount; ExactInsns = N; }
        }
        if (MatchCount == 1u && ExactInsns > 0u) {
          LB[i].GuestInsns = ExactInsns;
        }
      }
    }
    if (LB[i].GuestInsns > kCir3MaxGuestInsns || (!LB[i].Records.empty() && LB[i].GuestInsns == 0u)) {
      return Reject(Input.EntryRIP, "cir4_block_guest_insns_invalid");
    }
    TotalRecs += static_cast<uint32_t>(LB[i].Records.size());
    TotalGuestInsns += LB[i].GuestInsns;
  }
  if (TotalRecs > kCir3MaxRecords) return Reject(Input.EntryRIP, "record_count_overflow");
  if (TotalGuestInsns < kCir3MinGuestInsns) return Reject(Input.EntryRIP, "guest_insn_count_invalid");
  const size_t TotalBytes = kCir4HeaderBytes + NB * kCir4BlockBytes + TotalRecs * kCir3RecordBytes;
  if (TotalBytes > kCir4MaxBytes) return Reject(Input.EntryRIP, "cir4_byte_size_overflow");

  // Must-def fixed-point matching ColdIR2BExecute.c:688-728.
  std::vector<uint64_t> InDef(NB, 0u);
  std::vector<uint8_t> Reach(NB, 0u);
  std::vector<uint8_t> MayStoreIn(NB, 0u);
  Reach[0] = 1u;
  bool Changed = true;
  auto SuccsOf = [&](size_t b, std::vector<size_t>& Out) {
    Out.clear();
    const auto& B = LB[b];
    if ((B.TermKind == static_cast<uint8_t>(Cir3TermKind::StraightLine) ||
         B.TermKind == static_cast<uint8_t>(Cir3TermKind::DirectJcc)) &&
        (B.EdgeFlags & kCir4EdgeFtInternal) != 0u) Out.push_back(static_cast<size_t>(B.FtTarget));
    if ((B.TermKind == static_cast<uint8_t>(Cir3TermKind::DirectJmp) ||
         B.TermKind == static_cast<uint8_t>(Cir3TermKind::DirectJcc)) &&
        (B.EdgeFlags & kCir4EdgeTkInternal) != 0u) Out.push_back(static_cast<size_t>(B.TkTarget));
  };
  std::vector<size_t> Succs;
  while (Changed) {
    Changed = false;
    for (size_t b = 0; b < NB; ++b) {
      if (!Reach[b]) continue;
      const uint64_t OutB = InDef[b] | LB[b].LocalDefMask;
      const uint8_t StoreOut = static_cast<uint8_t>(MayStoreIn[b] | (LB[b].SawStore ? 1u : 0u));
      SuccsOf(b, Succs);
      for (size_t s : Succs) {
        if (!Reach[s]) { Reach[s] = 1u; InDef[s] = OutB; Changed = true; }
        else {
          const uint64_t Next = InDef[s] & OutB;
          if (Next != InDef[s]) { InDef[s] = Next; Changed = true; }
        }
        if (StoreOut && !MayStoreIn[s]) { MayStoreIn[s] = 1u; Changed = true; }
      }
    }
  }
  for (size_t b = 0; b < NB; ++b) {
    if (!Reach[b]) continue;
    if ((LB[b].UpwardUseMask & ~InDef[b]) != 0u) return Reject(Input.EntryRIP, "cir4_undef_cross_block_temp");
    (void)MayStoreIn[b]; // Runtime Phase 2 shadow store-to-load forwarding handles exact match / rejects partial overlap.
  }

  // Detect cycle & compute max dynamic stores on acyclic paths.
  std::vector<uint8_t> Color(NB, 0u);
  bool HasCycle = false;
  auto Dfs = [&](auto& Self, size_t u) -> void {
    Color[u] = 1u;
    std::vector<size_t> S; SuccsOf(u, S);
    for (size_t v : S) {
      if (Color[v] == 1u) { HasCycle = true; return; }
      if (Color[v] == 0u) Self(Self, v);
      if (HasCycle) return;
    }
    Color[u] = 2u;
  };
  Dfs(Dfs, 0u);
  if (HasCycle && Input.SkipCyclic) {
    ColdIR2BExportResult Out = Reject(Input.EntryRIP, "cyclic_region_skipped");
    Out.IsCyclic = true;
    return Out;
  }
  if (!HasCycle) {
    // Reject acyclic paths exceeding kCir3MaxStores statically.
    std::vector<uint32_t> MaxSt(NB, 0u);
    auto CheckSt = [&](auto& Self, size_t u, uint32_t Cur) -> bool {
      const uint32_t Next = Cur + LB[u].StoreCount;
      if (Next > kCir3MaxStores) return false;
      if (Next <= MaxSt[u] && MaxSt[u] != 0u) return true;
      MaxSt[u] = Next;
      std::vector<size_t> S; SuccsOf(u, S);
      for (size_t v : S) if (!Self(Self, v, Next)) return false;
      return true;
    };
    if (!CheckSt(CheckSt, 0u, 0u)) return Reject(Input.EntryRIP, "multiple_stores_unsupported");
  }
  const uint8_t MaxSteps = HasCycle ? kCir4MaxSteps : static_cast<uint8_t>(NB);

  std::vector<uint8_t> Bytes;
  Bytes.reserve(TotalBytes);
  for (uint8_t M : kCir4Magic) AppendU8(Bytes, M);
  AppendU32LE(Bytes, static_cast<uint32_t>(TotalBytes));
  AppendU64LE(Bytes, Input.EntryRIP);
  AppendU8(Bytes, static_cast<uint8_t>(NB));
  AppendU8(Bytes, MaxSteps);
  AppendU8(Bytes, kCir4HdrFlagSafePred);
  AppendU8(Bytes, 0u);
  AppendU32LE(Bytes, TotalRecs);

  uint16_t RecCursor = 0u;
  for (size_t b = 0; b < NB; ++b) {
    const auto& B = LB[b];
    const uint16_t RC = static_cast<uint16_t>(B.Records.size());
    AppendU16LE(Bytes, RecCursor);
    AppendU16LE(Bytes, RC);
    AppendU8(Bytes, B.TermKind);
    AppendU8(Bytes, B.CondKind);
    AppendU8(Bytes, B.EdgeFlags);
    AppendU8(Bytes, static_cast<uint8_t>(B.GuestInsns));
    AppendU64LE(Bytes, B.FtTarget);
    AppendU64LE(Bytes, B.TkTarget);
    RecCursor = static_cast<uint16_t>(RecCursor + RC);
  }
  for (size_t b = 0; b < NB; ++b) {
    for (const auto& R : LB[b].Records) {
      AppendU8(Bytes, R.Op); AppendU8(Bytes, R.Width); AppendU8(Bytes, R.Dst);
      AppendU8(Bytes, R.Src); AppendU8(Bytes, R.Src2); AppendU8(Bytes, R.FlagsMode);
      AppendU16LE(Bytes, R.Reserved); AppendU64LE(Bytes, R.Imm);
    }
  }

  ColdIR2BExportResult Out;
  Out.Success = true;
  Out.IsCyclic = HasCycle;
  Out.EntryRIP = Input.EntryRIP;
  Out.FallthroughRIP = LB[0].FtTarget;
  Out.TakenRIP = LB[0].TkTarget;
  Out.TermKind = LB[0].TermKind;
  Out.CondKind = LB[0].CondKind;
  Out.GuestInsns = static_cast<uint16_t>(TotalGuestInsns);
  Out.RecordCount = TotalRecs;
  Out.Cir3Bytes = std::move(Bytes);
  return Out;
}

} // namespace Wafex::ColdIR

#endif // WAFEX_ENABLE_COLD_IR3
