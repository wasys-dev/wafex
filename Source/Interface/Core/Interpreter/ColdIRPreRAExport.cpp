// SPDX-License-Identifier: MIT
#include "ColdIRPreRAExport.h"

#include <FEXCore/Core/CoreState.h>
#include "Interface/IR/IR.h"
#include "Interface/IR/IntrusiveIRList.h"
#include "Interface/IR/RegisterAllocationData.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace Wafex::ColdIR {
namespace {

constexpr uint32_t kGuestGPRCount = 16u;
static_assert(offsetof(FEXCore::Core::CpuStateFrame, State.rip) == 24u);
static_assert(offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]) == 32u);
static_assert(sizeof(FEXCore::Core::CPUState::gregs[0]) == 8u);
static_assert(kCir3TempSlotBase == 16u && kCir3MaxTempSlot == 63u);

void AppendU8(std::vector<uint8_t>& Out, uint8_t V) { Out.push_back(V); }
void AppendU16LE(std::vector<uint8_t>& Out, uint16_t V) {
  Out.push_back(static_cast<uint8_t>(V & 0xffu));
  Out.push_back(static_cast<uint8_t>((V >> 8) & 0xffu));
}
void AppendU32LE(std::vector<uint8_t>& Out, uint32_t V) {
  for (unsigned i = 0; i < 4u; ++i) Out.push_back(static_cast<uint8_t>((V >> (i * 8u)) & 0xffu));
}
void AppendU64LE(std::vector<uint8_t>& Out, uint64_t V) {
  for (unsigned i = 0; i < 8u; ++i) Out.push_back(static_cast<uint8_t>((V >> (i * 8u)) & 0xffu));
}

[[nodiscard]] bool IsCanonicalRIP(uint64_t RIP) noexcept {
  const uint64_t Top = RIP >> 47;
  return Top == 0u || Top == 0x1ffffu;
}

[[nodiscard]] uint64_t WidthMask(uint8_t W) noexcept {
  if (W == 4u) return 0xffff'ffffULL;
  return ~0ULL;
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

[[nodiscard]] std::optional<uint8_t> GuestGprFromCtxOffset(uint64_t Offset) noexcept {
  constexpr uint64_t kBase = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]);
  constexpr uint64_t kStride = sizeof(FEXCore::Core::CPUState::gregs[0]);
  if (Offset < kBase) return std::nullopt;
  const uint64_t Rel = Offset - kBase;
  if ((Rel % kStride) != 0u) return std::nullopt;
  const uint64_t Idx = Rel / kStride;
  if (Idx >= kGuestGPRCount) return std::nullopt;
  return static_cast<uint8_t>(Idx);
}

[[nodiscard]] ColdIR2BExportResult Reject(
    uint64_t EntryRIP,
    std::string Reason,
    std::string OpName = {}) {
  ColdIR2BExportResult Out;
  Out.Success = false;
  Out.EntryRIP = EntryRIP;
  Out.RejectReason = std::move(Reason);
  Out.RejectOpName = std::move(OpName);
  return Out;
}

[[nodiscard]] std::optional<uint64_t> TryResolveConst(
    const FEXCore::IR::IRListView& IR,
    FEXCore::IR::OrderedNodeWrapper Value,
    uint64_t EntryRIP) noexcept {
  if (Value.IsInvalid() || Value.IsImmediate()) return std::nullopt;
  const auto* H = IR.GetOp<FEXCore::IR::IROp_Header>(Value);
  if (!H) return std::nullopt;
  const auto W = AluSizeToWidth(H->Size);
  const uint64_t Mask = W ? WidthMask(*W) : ~0ULL;
  switch (H->Op) {
  case FEXCore::IR::IROps::OP_INLINECONSTANT:
    return static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_InlineConstant>(Value)->Constant) & Mask;
  case FEXCore::IR::IROps::OP_CONSTANT:
    return static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_Constant>(Value)->Constant) & Mask;
  case FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET:
    return (EntryRIP + static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_InlineEntrypointOffset>(Value)->Offset)) & Mask;
  case FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET:
    return (EntryRIP + static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_EntrypointOffset>(Value)->Offset)) & Mask;
  default:
    return std::nullopt;
  }
}

[[nodiscard]] bool IsTempSlot(uint8_t Slot) noexcept {
  return Slot >= kCir3TempSlotBase && Slot <= kCir3MaxTempSlot;
}

} // namespace

ColdIR2BExportResult ExportPreRAToCIR3(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input) {
  // Mandatory strict Pre-RA guard: NEVER accept or relabel Post-RA IR.
  if (IR.PostRA()) {
    return Reject(Input.EntryRIP, "expected_pre_ra_ir");
  }
  if (Input.EntryRIP == 0u || !IsCanonicalRIP(Input.EntryRIP)) {
    return Reject(Input.EntryRIP, "invalid_entry_rip");
  }
  if (Input.CodePageWritable) {
    return Reject(Input.EntryRIP, "writable_code_page");
  }
  if (Input.HasTrapFlag) {
    return Reject(Input.EntryRIP, "trap_flag_active");
  }

  std::vector<FEXCore::IR::Ref> Blocks;
  for (auto [BN, BH] : IR.GetBlocks()) {
    (void)BH;
    Blocks.push_back(BN);
  }
  if (Blocks.size() != 1u) {
    return Reject(Input.EntryRIP, "unsupported_block_count");
  }

  // Dedicated dynamic SSA temp-slot allocator strictly disjoint from guest GPRs 0..15.
  std::unordered_map<uint32_t, uint8_t> SsaToSlot;
  uint8_t NextTempSlot = kCir3TempSlotBase;
  auto AllocRawTemp = [&]() -> std::optional<uint8_t> {
    if (NextTempSlot > kCir3MaxTempSlot) return std::nullopt;
    return NextTempSlot++;
  };
  auto AllocSsaTemp = [&](FEXCore::IR::Ref Node) -> std::optional<uint8_t> {
    const uint32_t Id = IR.GetID(Node).Value;
    if (auto It = SsaToSlot.find(Id); It != SsaToSlot.end()) {
      return It->second;
    }
    const auto Slot = AllocRawTemp();
    if (!Slot) return std::nullopt;
    SsaToSlot.emplace(Id, *Slot);
    return Slot;
  };
  auto ResolveSsaSlot = [&](FEXCore::IR::OrderedNodeWrapper Value) -> std::optional<uint8_t> {
    if (Value.IsInvalid() || Value.IsImmediate()) return std::nullopt;
    const uint32_t Id = IR.GetID(IR.GetNode(Value)).Value;
    const auto It = SsaToSlot.find(Id);
    if (It == SsaToSlot.end() || !IsTempSlot(It->second)) return std::nullopt;
    return It->second;
  };

  std::vector<Cir3Record> Records;
  Records.reserve(16u);
  auto Emit = [&](Cir3Op Op, uint8_t Width, uint8_t Dst, uint8_t Src, uint8_t Src2,
                  uint8_t FlagsMode, uint64_t Imm) -> std::string {
    if (Op == Cir3Op::Load || Op == Cir3Op::Bfi) {
      if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_width";
    } else if (Width != 4u && Width != 8u) {
      return "invalid_width";
    }
    if (Dst > kCir3MaxTempSlot || Src > kCir3MaxTempSlot || Src2 > kCir3MaxTempSlot) return "slot_oob";
    if (Records.size() >= kCir3MaxRecords) return "record_count_overflow";
    Records.push_back(Cir3Record{static_cast<uint8_t>(Op), Width, Dst, Src, Src2, FlagsMode, 0u, Imm});
    return {};
  };

  auto EmitBinaryAlu = [&](FEXCore::IR::Ref CN, const FEXCore::IR::IROp_Header* IROp, Cir3Op Op,
                           FEXCore::IR::OrderedNodeWrapper S1,
                           FEXCore::IR::OrderedNodeWrapper S2) -> std::string {
    const auto W = AluSizeToWidth(IROp->Size);
    if (!W) return "unsupported_alu_width";
    const auto Dst = AllocSsaTemp(CN);
    if (!Dst) return "temp_slot_overflow";
    const bool Commutative = (Op == Cir3Op::Add || Op == Cir3Op::And || Op == Cir3Op::Or || Op == Cir3Op::Xor);
    const auto C1 = TryResolveConst(IR, S1, Input.EntryRIP);
    const auto C2 = TryResolveConst(IR, S2, Input.EntryRIP);
    if (C1 && C2) {
      const uint64_t A = (*C1) & WidthMask(*W);
      const uint64_t B = (*C2) & WidthMask(*W);
      uint64_t Folded = 0u;
      switch (Op) {
      case Cir3Op::Add: Folded = A + B; break;
      case Cir3Op::Sub: Folded = A - B; break;
      case Cir3Op::And: Folded = A & B; break;
      case Cir3Op::Or:  Folded = A | B; break;
      case Cir3Op::Xor: Folded = A ^ B; break;
      default: return "unsupported_alu_op";
      }
      return Emit(Cir3Op::Const, *W, *Dst, 0u, 0u, kCir3FlagImmMode, Folded & WidthMask(*W));
    }
    if (C2) {
      const auto Src1 = ResolveSsaSlot(S1);
      if (!Src1) return "undef_ssa_operand";
      return Emit(Op, *W, *Dst, *Src1, 0u, kCir3FlagImmMode, (*C2) & WidthMask(*W));
    }
    if (C1) {
      const auto Src2 = ResolveSsaSlot(S2);
      if (!Src2) return "undef_ssa_operand";
      if (Commutative) {
        return Emit(Op, *W, *Dst, *Src2, 0u, kCir3FlagImmMode, (*C1) & WidthMask(*W));
      }
      const auto Scratch = AllocRawTemp();
      if (!Scratch) return "temp_slot_overflow";
      if (auto E = Emit(Cir3Op::Const, *W, *Scratch, 0u, 0u, kCir3FlagImmMode, (*C1) & WidthMask(*W)); !E.empty()) {
        return E;
      }
      return Emit(Op, *W, *Dst, *Scratch, *Src2, 0u, 0u);
    }
    const auto Src1 = ResolveSsaSlot(S1);
    const auto Src2 = ResolveSsaSlot(S2);
    if (!Src1 || !Src2) return "undef_ssa_operand";
    return Emit(Op, *W, *Dst, *Src1, *Src2, 0u, 0u);
  };

  uint32_t GuestInsns = 0u;
  bool SawTerm = false;
  uint8_t TermKind = static_cast<uint8_t>(Cir3TermKind::StraightLine);
  uint64_t TakenRIP = 0u;
  std::optional<uint64_t> PendingStoreRip;

  for (auto [CN, IROp] : IR.GetCode(Blocks[0])) {
    if (!IROp) return Reject(Input.EntryRIP, "null_ir_op");
    if (SawTerm && IROp->Op != FEXCore::IR::IROps::OP_ENDBLOCK && IROp->Op != FEXCore::IR::IROps::OP_DUMMY) {
      return Reject(Input.EntryRIP, "op_after_terminator", std::string(FEXCore::IR::GetName(IROp->Op)));
    }

    switch (IROp->Op) {
    case FEXCore::IR::IROps::OP_DUMMY:
    case FEXCore::IR::IROps::OP_BEGINBLOCK:
    case FEXCore::IR::IROps::OP_ENDBLOCK:
    case FEXCore::IR::IROps::OP_CODEBLOCK:
    case FEXCore::IR::IROps::OP_INLINECONSTANT:
    case FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET:
    case FEXCore::IR::IROps::OP_CONSTANT:
    case FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET:
    case FEXCore::IR::IROps::OP_INVALIDATEFLAGS:
    case FEXCore::IR::IROps::OP_PREFETCH:
      // Constants and entrypoint offsets are resolved on demand by TryResolveConst
      // without consuming SSA temp slots or emitting dead Const records.
      break;

    case FEXCore::IR::IROps::OP_GUESTOPCODE:
      if (++GuestInsns > kCir3MaxGuestInsns) {
        return Reject(Input.EntryRIP, "guest_insn_count_overflow", "GuestOpcode");
      }
      break;

    case FEXCore::IR::IROps::OP_LOADREGISTER: {
      const auto* Load = IR.GetOp<FEXCore::IR::IROp_LoadRegister>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W || Load->Class != FEXCore::IR::RegClass::GPR || Load->Reg >= kGuestGPRCount) {
        return Reject(Input.EntryRIP, "unsupported_loadreg", "LoadRegister");
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "LoadRegister");
      if (auto E = Emit(Cir3Op::Copy, *W, *Dst, static_cast<uint8_t>(Load->Reg), 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "LoadRegister");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_LOADCONTEXT: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_LoadContext>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto GprIdx = GuestGprFromCtxOffset(static_cast<uint64_t>(P->Offset));
      if (!W || P->Class != FEXCore::IR::RegClass::GPR || !GprIdx) {
        return Reject(Input.EntryRIP, "unsupported_loadctx", "LoadContext");
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "LoadContext");
      if (auto E = Emit(Cir3Op::Copy, *W, *Dst, *GprIdx, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "LoadContext");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_STOREREGISTER: {
      const FEXCore::IR::PhysicalRegister DPR(CN);
      const auto* St = IR.GetOp<FEXCore::IR::IROp_StoreRegister>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W || DPR.AsRegClass() != FEXCore::IR::RegClass::GPRFixed || DPR.Reg >= kGuestGPRCount) {
        return Reject(Input.EntryRIP, "unsupported_storereg", "StoreRegister");
      }
      const uint8_t ArchDst = static_cast<uint8_t>(DPR.Reg);
      if (const auto C = TryResolveConst(IR, St->Value, Input.EntryRIP)) {
        if (auto E = Emit(Cir3Op::Const, *W, ArchDst, 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "StoreRegister");
        }
      } else {
        const auto Src = ResolveSsaSlot(St->Value);
        if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "StoreRegister");
        if (auto E = Emit(Cir3Op::Copy, *W, ArchDst, *Src, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "StoreRegister");
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_STORECONTEXT: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_StoreContext>(CN);
      constexpr uint64_t kRipOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);
      if (IROp->Size == FEXCore::IR::OpSize::i64Bit &&
          P->Class == FEXCore::IR::RegClass::GPR &&
          static_cast<uint64_t>(P->Offset) == kRipOffset) {
        const auto C = TryResolveConst(IR, P->Value, Input.EntryRIP);
        if (!C || !IsCanonicalRIP(*C)) {
          return Reject(Input.EntryRIP, "unsupported_store_rip", "StoreContext");
        }
        PendingStoreRip = *C;
        break;
      }
      const auto W = AluSizeToWidth(IROp->Size);
      const auto GprIdx = GuestGprFromCtxOffset(static_cast<uint64_t>(P->Offset));
      if (!W || P->Class != FEXCore::IR::RegClass::GPR || !GprIdx) {
        return Reject(Input.EntryRIP, "unsupported_ir_op", "StoreContext");
      }
      if (const auto C = TryResolveConst(IR, P->Value, Input.EntryRIP)) {
        if (auto E = Emit(Cir3Op::Const, *W, *GprIdx, 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "StoreContext");
        }
      } else {
        const auto Src = ResolveSsaSlot(P->Value);
        if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "StoreContext");
        if (auto E = Emit(Cir3Op::Copy, *W, *GprIdx, *Src, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "StoreContext");
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_COPY: {
      const auto* Cp = IR.GetOp<FEXCore::IR::IROp_Copy>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_copy_width", "Copy");
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Copy");
      if (const auto C = TryResolveConst(IR, Cp->Source, Input.EntryRIP)) {
        if (auto E = Emit(Cir3Op::Const, *W, *Dst, 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Copy");
        }
      } else {
        const auto Src = ResolveSsaSlot(Cp->Source);
        if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "Copy");
        if (auto E = Emit(Cir3Op::Copy, *W, *Dst, *Src, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Copy");
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_BFE: {
      const auto* Bfe = IR.GetOp<FEXCore::IR::IROp_Bfe>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W || Bfe->Width == 0u || static_cast<uint32_t>(Bfe->Width) + static_cast<uint32_t>(Bfe->lsb) > static_cast<uint32_t>(*W) * 8u) {
        return Reject(Input.EntryRIP, "unsupported_bfe", "Bfe");
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Bfe");
      const auto Src = ResolveSsaSlot(Bfe->Src);
      if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "Bfe");
      if (*W == 8u && Bfe->lsb == 0u && Bfe->Width == 32u) {
        if (auto E = Emit(Cir3Op::Copy, 4u, *Dst, *Src, 0u, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Bfe");
        }
      } else {
        const uint64_t Imm = static_cast<uint64_t>(Bfe->Width) | (static_cast<uint64_t>(Bfe->lsb) << 8);
        if (auto E = Emit(Cir3Op::Bfe, *W, *Dst, *Src, 0u, kCir3FlagImmMode, Imm); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Bfe");
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_BFI: {
      const auto* Bfi = IR.GetOp<FEXCore::IR::IROp_Bfi>(CN);
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W || static_cast<uint32_t>(Bfi->Width) + static_cast<uint32_t>(Bfi->lsb) > static_cast<uint32_t>(*W) * 8u) {
        return Reject(Input.EntryRIP, "unsupported_bfi", "Bfi");
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Bfi");
      std::optional<uint8_t> Base = ResolveSsaSlot(Bfi->Dest);
      if (!Base) {
        const auto C = TryResolveConst(IR, Bfi->Dest, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "undef_ssa_operand", "Bfi");
        Base = AllocRawTemp();
        if (!Base) return Reject(Input.EntryRIP, "temp_slot_overflow", "Bfi");
        if (auto E = Emit(Cir3Op::Const, (*W < 4u) ? uint8_t{4u} : *W, *Base, 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask((*W < 4u) ? uint8_t{4u} : *W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Bfi");
        }
      }
      std::optional<uint8_t> Ins = ResolveSsaSlot(Bfi->Src);
      if (!Ins) {
        const auto C = TryResolveConst(IR, Bfi->Src, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "undef_ssa_operand", "Bfi");
        Ins = AllocRawTemp();
        if (!Ins) return Reject(Input.EntryRIP, "temp_slot_overflow", "Bfi");
        if (auto E = Emit(Cir3Op::Const, (*W < 4u) ? uint8_t{4u} : *W, *Ins, 0u, 0u, kCir3FlagImmMode, (*C) & WidthMask((*W < 4u) ? uint8_t{4u} : *W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), "Bfi");
        }
      }
      const uint64_t Imm = static_cast<uint64_t>(Bfi->Width) | (static_cast<uint64_t>(Bfi->lsb) << 8);
      if (auto E = Emit(Cir3Op::Bfi, *W, *Dst, *Base, *Ins, kCir3FlagImmMode, Imm); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Bfi");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_NOT: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Not>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_not_width", "Not");
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Not");
      const auto Src = ResolveSsaSlot(P->Src);
      if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "Not");
      if (auto E = Emit(Cir3Op::Not, *W, *Dst, *Src, 0u, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Not");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_NEG: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Neg>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W || P->Cond != FEXCore::IR::CondClass::AL) {
        return Reject(Input.EntryRIP, "unsupported_neg", "Neg");
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Neg");
      const auto Src = ResolveSsaSlot(P->Src);
      if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "Neg");
      const auto Zero = AllocRawTemp();
      if (!Zero) return Reject(Input.EntryRIP, "temp_slot_overflow", "Neg");
      if (auto E = Emit(Cir3Op::Const, *W, *Zero, 0u, 0u, kCir3FlagImmMode, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Neg");
      }
      if (auto E = Emit(Cir3Op::Sub, *W, *Dst, *Zero, *Src, 0u, 0u); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Neg");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_LSHL:
    case FEXCore::IR::IROps::OP_LSHR:
    case FEXCore::IR::IROps::OP_ASHR: {
      Cir3Op ShOp = Cir3Op::Shl;
      FEXCore::IR::OrderedNodeWrapper S1 {}, S2 {};
      const char* OpName = "Lshl";
      if (IROp->Op == FEXCore::IR::IROps::OP_LSHL) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_Lshl>(CN);
        ShOp = Cir3Op::Shl; S1 = P->Src1; S2 = P->Src2; OpName = "Lshl";
      } else if (IROp->Op == FEXCore::IR::IROps::OP_LSHR) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_Lshr>(CN);
        ShOp = Cir3Op::Shr; S1 = P->Src1; S2 = P->Src2; OpName = "Lshr";
      } else {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_Ashr>(CN);
        ShOp = Cir3Op::Sar; S1 = P->Src1; S2 = P->Src2; OpName = "Ashr";
      }
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_shift_width", OpName);
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      std::optional<uint8_t> Src1 = ResolveSsaSlot(S1);
      if (!Src1) {
        const auto C1 = TryResolveConst(IR, S1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
        Src1 = AllocRawTemp();
        if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (auto E = Emit(Cir3Op::Const, *W, *Src1, 0u, 0u, kCir3FlagImmMode, (*C1) & WidthMask(*W)); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
      }
      const uint64_t ShiftMask = static_cast<uint64_t>(*W) * 8u - 1u;
      if (const auto C2 = TryResolveConst(IR, S2, Input.EntryRIP)) {
        if (auto E = Emit(ShOp, *W, *Dst, *Src1, 0u, kCir3FlagImmMode, (*C2) & ShiftMask); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
      } else {
        const auto Src2 = ResolveSsaSlot(S2);
        if (!Src2) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
        if (auto E = Emit(ShOp, *W, *Dst, *Src1, *Src2, 0u, 0u); !E.empty()) {
          return Reject(Input.EntryRIP, std::move(E), OpName);
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_LOADMEM:
    case FEXCore::IR::IROps::OP_LOADMEMTSO: {
      const bool IsTso = (IROp->Op == FEXCore::IR::IROps::OP_LOADMEMTSO);
      const char* OpName = IsTso ? "LoadMemTSO" : "LoadMem";
      FEXCore::IR::RegClass LoadClass {};
      FEXCore::IR::OrderedNodeWrapper LoadAddr {}, LoadOffset {};
      FEXCore::IR::MemOffsetType LoadOffsetType = FEXCore::IR::MemOffsetType::SXTX;
      uint8_t LoadOffsetScale = 0u;
      if (IsTso) {
        const auto* L = IR.GetOp<FEXCore::IR::IROp_LoadMemTSO>(CN);
        LoadClass = L->Class; LoadAddr = L->Addr; LoadOffset = L->Offset;
        LoadOffsetType = L->OffsetType; LoadOffsetScale = L->OffsetScale;
      } else {
        const auto* L = IR.GetOp<FEXCore::IR::IROp_LoadMem>(CN);
        LoadClass = L->Class; LoadAddr = L->Addr; LoadOffset = L->Offset;
        LoadOffsetType = L->OffsetType; LoadOffsetScale = L->OffsetScale;
      }
      if (LoadClass != FEXCore::IR::RegClass::GPR) {
        return Reject(Input.EntryRIP, "non_gpr_mem_load", OpName);
      }
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_load_width", OpName);
      if (!LoadOffset.IsInvalid() &&
          (LoadOffsetType != FEXCore::IR::MemOffsetType::SXTX || LoadOffsetScale != 1u)) {
        return Reject(Input.EntryRIP, "unsupported_mem_offset_mode", OpName);
      }
      const auto Base = ResolveSsaSlot(LoadAddr);
      if (!Base) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
      uint8_t Fm = 0u;
      uint64_t Imm = 0u;
      if (!LoadOffset.IsInvalid()) {
        const auto OffC = TryResolveConst(IR, LoadOffset, Input.EntryRIP);
        if (!OffC) return Reject(Input.EntryRIP, "dynamic_mem_offset_unsupported", OpName);
        Fm = kCir3FlagImmMode;
        Imm = *OffC;
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      if (auto E = Emit(Cir3Op::Load, *W, *Dst, *Base, 0u, Fm, Imm); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_ADD:
      if (auto E = EmitBinaryAlu(CN, IROp, Cir3Op::Add,
                                 IR.GetOp<FEXCore::IR::IROp_Add>(CN)->Src1,
                                 IR.GetOp<FEXCore::IR::IROp_Add>(CN)->Src2); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Add");
      }
      break;
    case FEXCore::IR::IROps::OP_SUB:
      if (auto E = EmitBinaryAlu(CN, IROp, Cir3Op::Sub,
                                 IR.GetOp<FEXCore::IR::IROp_Sub>(CN)->Src1,
                                 IR.GetOp<FEXCore::IR::IROp_Sub>(CN)->Src2); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Sub");
      }
      break;
    case FEXCore::IR::IROps::OP_AND:
      if (auto E = EmitBinaryAlu(CN, IROp, Cir3Op::And,
                                 IR.GetOp<FEXCore::IR::IROp_And>(CN)->Src1,
                                 IR.GetOp<FEXCore::IR::IROp_And>(CN)->Src2); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "And");
      }
      break;
    case FEXCore::IR::IROps::OP_OR:
      if (auto E = EmitBinaryAlu(CN, IROp, Cir3Op::Or,
                                 IR.GetOp<FEXCore::IR::IROp_Or>(CN)->Src1,
                                 IR.GetOp<FEXCore::IR::IROp_Or>(CN)->Src2); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Or");
      }
      break;
    case FEXCore::IR::IROps::OP_XOR:
      if (auto E = EmitBinaryAlu(CN, IROp, Cir3Op::Xor,
                                 IR.GetOp<FEXCore::IR::IROp_Xor>(CN)->Src1,
                                 IR.GetOp<FEXCore::IR::IROp_Xor>(CN)->Src2); !E.empty()) {
        return Reject(Input.EntryRIP, std::move(E), "Xor");
      }
      break;

    case FEXCore::IR::IROps::OP_EXITFUNCTION: {
      const auto* E = IR.GetOp<FEXCore::IR::IROp_ExitFunction>(CN);
      if (E->Hint != FEXCore::IR::BranchHint::None) {
        return Reject(Input.EntryRIP, "unsupported_exit_hint", "ExitFunction");
      }
      if (E->PatchSiteAddress != 0 || E->PatchSiteSize != 0 ||
          !E->CallReturnAddress.IsInvalid() || !E->CallReturnBlock.IsInvalid()) {
        return Reject(Input.EntryRIP, "patchable_exit_unsupported", "ExitFunction");
      }
      const auto Target = TryResolveConst(IR, E->NewRIP, Input.EntryRIP);
      if (!Target) {
        return Reject(Input.EntryRIP, "indirect_exit_unsupported", "ExitFunction");
      }
      if (!IsCanonicalRIP(*Target)) {
        return Reject(Input.EntryRIP, "non_canonical_exit_rip", "ExitFunction");
      }
      if (PendingStoreRip) {
        if (*PendingStoreRip != *Target) {
          return Reject(Input.EntryRIP, "mismatched_store_rip", "ExitFunction");
        }
        PendingStoreRip.reset();
      }
      TermKind = static_cast<uint8_t>(Cir3TermKind::DirectJmp);
      TakenRIP = *Target;
      SawTerm = true;
      break;
    }

    default:
      return Reject(Input.EntryRIP, "unsupported_ir_op", std::string(FEXCore::IR::GetName(IROp->Op)));
    }
  }

  if (PendingStoreRip) {
    return Reject(Input.EntryRIP, "dangling_store_rip");
  }
  if (!SawTerm) {
    return Reject(Input.EntryRIP, "missing_terminator");
  }
  const uint32_t EffInsns = (Input.ExpectedGuestInsns > 0u) ? Input.ExpectedGuestInsns : GuestInsns;
  if (EffInsns < kCir3MinGuestInsns || EffInsns > kCir3MaxGuestInsns) {
    return Reject(Input.EntryRIP, "guest_insn_count_invalid");
  }

  const uint32_t RecCount = static_cast<uint32_t>(Records.size());
  const uint32_t TotalBytes = static_cast<uint32_t>(kCir3HeaderBytes + kCir3RecordBytes * RecCount);
  std::vector<uint8_t> Bytes;
  Bytes.reserve(TotalBytes);
  for (uint8_t M : kCir3Magic) AppendU8(Bytes, M);
  AppendU32LE(Bytes, TotalBytes);
  AppendU64LE(Bytes, Input.EntryRIP);
  AppendU64LE(Bytes, 0u);
  AppendU64LE(Bytes, TakenRIP);
  AppendU8(Bytes, TermKind);
  AppendU8(Bytes, 0u);
  AppendU16LE(Bytes, static_cast<uint16_t>(EffInsns));
  AppendU32LE(Bytes, RecCount);
  for (const auto& R : Records) {
    AppendU8(Bytes, R.Op);
    AppendU8(Bytes, R.Width);
    AppendU8(Bytes, R.Dst);
    AppendU8(Bytes, R.Src);
    AppendU8(Bytes, R.Src2);
    AppendU8(Bytes, R.FlagsMode);
    AppendU16LE(Bytes, R.Reserved);
    AppendU64LE(Bytes, R.Imm);
  }

  ColdIR2BExportResult Out;
  Out.Success = true;
  Out.EntryRIP = Input.EntryRIP;
  Out.FallthroughRIP = 0u;
  Out.TakenRIP = TakenRIP;
  Out.TermKind = TermKind;
  Out.CondKind = 0u;
  Out.GuestInsns = static_cast<uint16_t>(EffInsns);
  Out.RecordCount = RecCount;
  Out.Cir3Bytes = std::move(Bytes);
  return Out;
}

} // namespace Wafex::ColdIR
