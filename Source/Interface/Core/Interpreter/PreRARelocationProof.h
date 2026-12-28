// SPDX-License-Identifier: MIT
#pragma once

#include "ColdIR2BExport.h"
#include "Interface/IR/IR.h"
#include "Interface/IR/IntrusiveIRList.h"
#include "Interface/IR/RegisterAllocationData.h"
#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace Wafex::ColdIR {

// Prove relocation on the same Pre-RA IR that produced Result. The caller
// must independently establish x86-64 mode and the exact immutable input.
// Only exit offsets may depend on the entry PC. This is not page authorization.
[[nodiscard]] inline uint32_t ProvePreRACir3Relocation(
    const FEXCore::IR::IRListView& IR, const ColdIR2BExportInput& Input,
    const ColdIR2BExportResult& Result, uint32_t& RejectReason, bool EnableX86_64Proof = false) noexcept {
  using namespace FEXCore::IR;
  // Diagnostic only: high 16 bits are the source line, low 16 the IR op.
  // It is never used as an authorization or relocation mask.
  RejectReason = 0u;
  uint32_t CurrentOp = 0u;
  auto Reject = [&](uint32_t Line) noexcept {
    RejectReason = (Line << 16u) | (CurrentOp & 0xffffu);
    return 0u;
  };
  constexpr uint64_t kUserLimit = 1ULL << 47;
  constexpr uint32_t kMaxSSA = 512u; // Same bound as ExportPreRAToCIR3.
  constexpr uint64_t kGprBase = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]);
  constexpr uint64_t kGprStride = sizeof(FEXCore::Core::CPUState::gregs[0]);
  constexpr uint64_t kRipOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);
  static_assert(kGprStride == 8u);
  if (!EnableX86_64Proof || IR.PostRA() || !IR.GetHeader() ||
      IR.GetHeader()->OriginalRIP != Input.EntryRIP || Input.EntryRIP == 0u ||
      Input.EntryRIP >= kUserLimit || Input.GuestCodeBytes == 0u ||
      Input.GuestCodeBytes > 4096u - (Input.EntryRIP & 4095u) ||
      Input.GuestCodeBytes > kUserLimit - Input.EntryRIP || Input.CodePageWritable ||
      Input.HasTrapFlag || !Result.Success || Result.IsCyclic ||
      Result.EntryRIP != Input.EntryRIP || Result.GuestInsns == 0u ||
      Result.GuestInsns > kCir3MaxGuestInsns ||
      (Input.ExpectedGuestInsns && Input.ExpectedGuestInsns != Result.GuestInsns) ||
      Result.RecordCount > kCir3MaxRecords ||
      Result.Cir3Bytes.size() != kCir3HeaderBytes + Result.RecordCount * kCir3RecordBytes) return Reject(__LINE__);

  const auto Kind = static_cast<Cir3TermKind>(Result.TermKind);
  if (Kind != Cir3TermKind::DirectJmp && Kind != Cir3TermKind::DirectJcc) return Reject(__LINE__);
  const bool Conditional = Kind == Cir3TermKind::DirectJcc;
  const auto& Bytes = Result.Cir3Bytes;
  auto ReadLE = [&](size_t At, unsigned Count) noexcept {
    uint64_t V = 0u;
    for (unsigned I = 0u; I < Count; ++I) V |= uint64_t{Bytes[At + I]} << (I * 8u);
    return V;
  };
  for (size_t I = 0u; I < sizeof(kCir3Magic); ++I) if (Bytes[I] != kCir3Magic[I]) return Reject(__LINE__);
  if (ReadLE(4u, 4u) != Bytes.size() || ReadLE(8u, 8u) != Input.EntryRIP ||
      ReadLE(16u, 8u) != Result.FallthroughRIP || ReadLE(24u, 8u) != Result.TakenRIP ||
      ReadLE(32u, 1u) != Result.TermKind || ReadLE(33u, 1u) != Result.CondKind ||
      ReadLE(34u, 2u) != Result.GuestInsns || ReadLE(36u, 4u) != Result.RecordCount ||
      (!Conditional && (Result.FallthroughRIP != 0u || Result.CondKind != 0u))) return Reject(__LINE__);

  // A second, wire-level fail-closed check. No literal or address records are
  // accepted. Immediate fields below are solely bitfield parameters, checked
  // again against the IR whitelist. The exporter remains responsible for lowering.
  uint64_t KnownSlots = (uint64_t{1} << 16u) - 1u;
  auto KnownSlot = [&](uint8_t S) noexcept { return S < 64u && (KnownSlots & (uint64_t{1} << S)); };
  auto DefineSlot = [&](uint8_t D) noexcept {
    if (D >= 64u) return false;
    KnownSlots |= uint64_t{1} << D;
    return true;
  };
  constexpr uint8_t kFlagWrites = kCir3FlagWriteNZCV | kCir3FlagWritePF | kCir3FlagWriteAF | kCir3FlagDiscardDst;
  for (uint32_t I = 0u; I < Result.RecordCount; ++I) {
    const size_t At = kCir3HeaderBytes + I * kCir3RecordBytes;
    const auto Op = static_cast<Cir3Op>(Bytes[At]);
    CurrentOp = 0x8000u | static_cast<uint32_t>(Op); // wire op, not an IR op
    const uint8_t W = Bytes[At + 1u], D = Bytes[At + 2u], S = Bytes[At + 3u];
    const uint8_t S2 = Bytes[At + 4u], Flags = Bytes[At + 5u];
    const uint64_t Imm = ReadLE(At + 8u, 8u);
    if ((W != 1u && W != 2u && W != 4u && W != 8u) || ReadLE(At + 6u, 2u) != 0u) return Reject(__LINE__);
    switch (Op) {
    case Cir3Op::Copy:
    case Cir3Op::Not:
      if (Flags || Imm || S2 || !KnownSlot(S) || !DefineSlot(D)) return Reject(__LINE__);
      break;
    case Cir3Op::Add: case Cir3Op::Sub: case Cir3Op::And: case Cir3Op::Or: case Cir3Op::Xor:
      if ((Flags & ~kFlagWrites) || Imm || !KnownSlot(S) || !KnownSlot(S2) ||
          (!(Flags & kCir3FlagDiscardDst) && !DefineSlot(D))) return Reject(__LINE__);
      break;
    case Cir3Op::Bfe: case Cir3Op::Bfi: {
      const uint64_t Width = Imm & 0xffu, Lsb = (Imm >> 8u) & 0xffu;
      if ((Flags & ~(kCir3FlagImmMode | kCir3FlagSignExtend)) || !(Flags & kCir3FlagImmMode) ||
          (Imm >> 16u) || !Width || Width + Lsb > uint64_t{W} * 8u || !KnownSlot(S) ||
          (Op == Cir3Op::Bfi && !KnownSlot(S2)) || (Op == Cir3Op::Bfe && S2) || !DefineSlot(D)) return Reject(__LINE__);
      break;
    }
    case Cir3Op::LoadNzcv: case Cir3Op::LoadPf: case Cir3Op::LoadAf:
      if (Flags || Imm || S || S2 || !DefineSlot(D)) return Reject(__LINE__);
      break;
    case Cir3Op::StoreNzcv: case Cir3Op::StorePf: case Cir3Op::StoreAf:
      if (Flags || Imm || S2 || !KnownSlot(S)) return Reject(__LINE__);
      break;
    case Cir3Op::CarryInvert:
      if (Flags || Imm || S || S2) return Reject(__LINE__);
      break;
    default: return Reject(__LINE__);
    }
  }

  CurrentOp = 0u;
  std::array<Ref, 3> Blocks{};
  std::array<uint32_t, 3> BlockIDs{};
  size_t BlockCount = 0u;
  for (auto [BN, BH] : IR.GetBlocks()) {
    if (!BH || BlockCount == Blocks.size()) return Reject(__LINE__);
    const auto* B = IR.GetOp<IROp_CodeBlock>(BN);
    if (!B || (BlockCount == 0u && B->GuestEntryOffset != 0u)) return Reject(__LINE__);
    Blocks[BlockCount] = BN;
    BlockIDs[BlockCount++] = IR.GetID(BN).Value;
  }
  if (BlockCount != (Conditional ? 3u : 1u)) return Reject(__LINE__);
  auto IsGprOffset = [&](uint64_t Offset) noexcept {
    return Offset >= kGprBase && Offset - kGprBase < 16u * kGprStride &&
           (Offset - kGprBase) % kGprStride == 0u;
  };
  auto Scalar = [](OpSize S) noexcept { return S == OpSize::i32Bit || S == OpSize::i64Bit; };
  auto FlagWidth = [](OpSize S) noexcept {
    return S == OpSize::i8Bit || S == OpSize::i16Bit || S == OpSize::i32Bit || S == OpSize::i64Bit;
  };
  auto CondCode = [](CondClass C) noexcept -> int {
    switch (C) {
    case CondClass::VS: return 0; case CondClass::VC: return 1;
    case CondClass::ULT: return 2; case CondClass::UGE: return 3;
    case CondClass::EQ: return 4; case CondClass::NEQ: return 5;
    case CondClass::ULE: return 6; case CondClass::UGT: return 7;
    case CondClass::MI: return 8; case CondClass::PL: return 9;
    case CondClass::SLT: return 12; case CondClass::SGE: return 13;
    case CondClass::SLE: return 14; case CondClass::SGT: return 15;
    default: return -1;
    }
  };
  std::array<uint64_t, kMaxSSA / 64u> Proven{};
  auto IsKnown = [&](OrderedNodeWrapper V) noexcept {
    if (V.IsInvalid() || V.IsImmediate() || V.HasKill()) return false;
    const uint32_t Id = IR.GetID(IR.GetNode(V)).Value;
    return Id < kMaxSSA && (Proven[Id >> 6u] & (uint64_t{1} << (Id & 63u))) != 0u;
  };
  auto Define = [&](Ref N) noexcept {
    const uint32_t Id = IR.GetID(N).Value;
    if (Id >= kMaxSSA) return false;
    Proven[Id >> 6u] |= uint64_t{1} << (Id & 63u);
    return true;
  };
  auto Binary = [&](Ref N, const auto* Op) noexcept {
    return IsKnown(Op->Src1) && IsKnown(Op->Src2) && Define(N);
  };
  auto IsOffsetNode = [&](OrderedNodeWrapper V, Ref N) noexcept {
    return N && !V.IsInvalid() && !V.IsImmediate() && !V.HasKill() && IR.GetNode(V) == N;
  };
  auto ResolveOffset = [&](int64_t Offset, uint64_t& Target) noexcept {
    if (Offset >= 0) {
      if (static_cast<uint64_t>(Offset) >= kUserLimit - Input.EntryRIP) return false;
      Target = Input.EntryRIP + static_cast<uint64_t>(Offset);
    } else {
      const uint64_t Magnitude = uint64_t{0} - static_cast<uint64_t>(Offset);
      if (Magnitude >= Input.EntryRIP) return false;
      Target = Input.EntryRIP - Magnitude;
    }
    return Target != 0u;
  };

  uint32_t GuestOps = 0u, LastGuestOffset = 0u, TrueID = 0u, FalseID = 0u;
  bool SawCond = false;
  for (size_t B = 0u; B < BlockCount; ++B) {
    Ref OffsetNode {};
    uint64_t OffsetTarget = 0u;
    bool SawTerm = false, SawRipStore = false;
    uint32_t Ops = 0u;
    for (auto [N, H] : IR.GetCode(Blocks[B])) {
      if (!H || ++Ops > kMaxSSA || IR.GetID(N).Value >= kMaxSSA) return Reject(__LINE__);
      const auto Op = H->Op;
      CurrentOp = static_cast<uint32_t>(Op);
      const bool Structural = Op == IROps::OP_DUMMY || Op == IROps::OP_BEGINBLOCK ||
                              Op == IROps::OP_ENDBLOCK || Op == IROps::OP_CODEBLOCK;
      if (Structural) continue;
      // FEX may flush flags after materializing the exit offset. Every data
      // operand below must still be proven without marking the offset known.
      if (SawTerm) return Reject(__LINE__);
      // Branch stubs may only contain their own offset and exit. They cannot
      // contribute dataflow, guest instructions, or side effects to the body.
      if (B != 0u && Op != IROps::OP_INLINEENTRYPOINTOFFSET && Op != IROps::OP_ENTRYPOINTOFFSET &&
          Op != IROps::OP_EXITFUNCTION) return Reject(__LINE__);
      switch (Op) {
      case IROps::OP_GUESTOPCODE: {
        const uint32_t Offset = IR.GetOp<IROp_GuestOpcode>(N)->GuestEntryOffset;
        if (B || GuestOps >= kCir3MaxGuestInsns || Offset >= Input.GuestCodeBytes ||
            (!GuestOps ? Offset != 0u : Offset <= LastGuestOffset)) return Reject(__LINE__);
        LastGuestOffset = Offset;
        ++GuestOps;
        break;
      }
      case IROps::OP_INVALIDATEFLAGS:
      case IROps::OP_CARRYINVERT:
        if (!GuestOps) return Reject(__LINE__);
        break;
      case IROps::OP_LOADREGISTER: {
        const auto* L = IR.GetOp<IROp_LoadRegister>(N);
        if (!GuestOps || !Scalar(H->Size) || L->Class != RegClass::GPR || L->Reg >= 16u || !Define(N)) return Reject(__LINE__);
        break;
      }
      case IROps::OP_LOADCONTEXT: {
        const auto* L = IR.GetOp<IROp_LoadContext>(N);
        if (!GuestOps || !Scalar(H->Size) || L->Class != RegClass::GPR ||
            !IsGprOffset(L->Offset) || !Define(N)) return Reject(__LINE__);
        break;
      }
      case IROps::OP_STOREREGISTER: {
        const PhysicalRegister D(N);
        if (!GuestOps || !Scalar(H->Size) || D.AsRegClass() != RegClass::GPRFixed || D.Reg >= 16u ||
            !IsKnown(IR.GetOp<IROp_StoreRegister>(N)->Value)) return Reject(__LINE__);
        break;
      }
      case IROps::OP_STORECONTEXT: {
        const auto* S = IR.GetOp<IROp_StoreContext>(N);
        if (!GuestOps || !Scalar(H->Size) || S->Class != RegClass::GPR) return Reject(__LINE__);
        if (S->Offset == kRipOffset) {
          if (H->Size != OpSize::i64Bit || SawRipStore || !IsOffsetNode(S->Value, OffsetNode)) return Reject(__LINE__);
          SawRipStore = true; // The exporter elides this only for the same exit target.
        } else if (!IsGprOffset(S->Offset) || !IsKnown(S->Value)) return Reject(__LINE__);
        break;
      }
      case IROps::OP_COPY:
        if (!GuestOps || !Scalar(H->Size) || !IsKnown(IR.GetOp<IROp_Copy>(N)->Source) || !Define(N)) return Reject(__LINE__);
        break;
      case IROps::OP_ADD:
        if (!Scalar(H->Size) || !Binary(N, IR.GetOp<IROp_Add>(N))) return Reject(__LINE__);
        break;
      case IROps::OP_SUB:
        if (!Scalar(H->Size) || !Binary(N, IR.GetOp<IROp_Sub>(N))) return Reject(__LINE__);
        break;
      case IROps::OP_AND:
        if (!Scalar(H->Size) || !Binary(N, IR.GetOp<IROp_And>(N))) return Reject(__LINE__);
        break;
      case IROps::OP_OR:
        if (!Scalar(H->Size) || !Binary(N, IR.GetOp<IROp_Or>(N))) return Reject(__LINE__);
        break;
      case IROps::OP_XOR:
        if (!Scalar(H->Size) || !Binary(N, IR.GetOp<IROp_Xor>(N))) return Reject(__LINE__);
        break;
      case IROps::OP_ADDWITHFLAGS:
        if (!Scalar(H->Size) || !Binary(N, IR.GetOp<IROp_AddWithFlags>(N))) return Reject(__LINE__);
        break;
      case IROps::OP_SUBWITHFLAGS:
        if (!Scalar(H->Size) || !Binary(N, IR.GetOp<IROp_SubWithFlags>(N))) return Reject(__LINE__);
        break;
      case IROps::OP_ANDWITHFLAGS:
        if (!Scalar(H->Size) || !Binary(N, IR.GetOp<IROp_AndWithFlags>(N))) return Reject(__LINE__);
        break;
      case IROps::OP_ADDNZCV: {
        const auto* P = IR.GetOp<IROp_AddNZCV>(N);
        if (!FlagWidth(H->Size) || !IsKnown(P->Src1) || !IsKnown(P->Src2)) return Reject(__LINE__);
        break;
      }
      case IROps::OP_SUBNZCV: {
        const auto* P = IR.GetOp<IROp_SubNZCV>(N);
        if (!FlagWidth(H->Size) || !IsKnown(P->Src1) || !IsKnown(P->Src2)) return Reject(__LINE__);
        break;
      }
      case IROps::OP_TESTNZ: {
        const auto* P = IR.GetOp<IROp_TestNZ>(N);
        if (!FlagWidth(H->Size) || !IsKnown(P->Src1) || !IsKnown(P->Src2)) return Reject(__LINE__);
        break;
      }
      case IROps::OP_LOADNZCV: case IROps::OP_LOADPF: case IROps::OP_LOADAF:
        // These operations read architectural flags, never a PC operand.
        if (!GuestOps || !Define(N)) return Reject(__LINE__);
        break;
      case IROps::OP_STORENZCV:
        if (!IsKnown(IR.GetOp<IROp_StoreNZCV>(N)->Value)) return Reject(__LINE__);
        break;
      case IROps::OP_STOREPF:
        if (!IsKnown(IR.GetOp<IROp_StorePF>(N)->Value)) return Reject(__LINE__);
        break;
      case IROps::OP_STOREAF:
        if (!IsKnown(IR.GetOp<IROp_StoreAF>(N)->Value)) return Reject(__LINE__);
        break;
      case IROps::OP_BFE:
        if (!Scalar(H->Size) || !IsKnown(IR.GetOp<IROp_Bfe>(N)->Src) || !Define(N)) return Reject(__LINE__);
        break;
      case IROps::OP_BFI: {
        const auto* P = IR.GetOp<IROp_Bfi>(N);
        if (!Scalar(H->Size) || !IsKnown(P->Dest) || !IsKnown(P->Src) || !Define(N)) return Reject(__LINE__);
        break;
      }
      case IROps::OP_INLINEENTRYPOINTOFFSET:
      case IROps::OP_ENTRYPOINTOFFSET: {
        if (!GuestOps || (Conditional && B == 0u) || H->Size != OpSize::i64Bit || OffsetNode) return Reject(__LINE__);
        const int64_t Offset = Op == IROps::OP_INLINEENTRYPOINTOFFSET
            ? IR.GetOp<IROp_InlineEntrypointOffset>(N)->Offset
            : IR.GetOp<IROp_EntrypointOffset>(N)->Offset;
        if (!ResolveOffset(Offset, OffsetTarget)) return Reject(__LINE__);
        OffsetNode = N; // Deliberately never marked as a proven data value.
        break;
      }
      case IROps::OP_CONDJUMP: {
        if (!Conditional || B != 0u || SawCond || OffsetNode || !GuestOps) return Reject(__LINE__);
        const auto* C = IR.GetOp<IROp_CondJump>(N);
        const int CC = CondCode(C->Cond);
        if (!C->FromNZCV || !C->Cmp1.IsInvalid() || !C->Cmp2.IsInvalid() || CC < 0 ||
            static_cast<unsigned>(CC) != Result.CondKind || C->TrueBlock.IsInvalid() ||
            C->FalseBlock.IsInvalid() || C->TrueBlock.IsImmediate() || C->FalseBlock.IsImmediate()) return Reject(__LINE__);
        TrueID = C->TrueBlock.ID().Value;
        FalseID = C->FalseBlock.ID().Value;
        if (TrueID == FalseID || !((TrueID == BlockIDs[1] && FalseID == BlockIDs[2]) ||
            (TrueID == BlockIDs[2] && FalseID == BlockIDs[1]))) return Reject(__LINE__);
        SawCond = SawTerm = true;
        break;
      }
      case IROps::OP_EXITFUNCTION: {
        if ((Conditional && B == 0u) || !OffsetNode) return Reject(__LINE__);
        const auto* E = IR.GetOp<IROp_ExitFunction>(N);
        if (E->Hint != BranchHint::None || E->PatchSiteAddress || E->PatchSiteSize ||
            !E->CallReturnAddress.IsInvalid() || !E->CallReturnBlock.IsInvalid() ||
            !IsOffsetNode(E->NewRIP, OffsetNode)) return Reject(__LINE__);
        const uint64_t Expected = !Conditional || BlockIDs[B] == TrueID ? Result.TakenRIP : Result.FallthroughRIP;
        if (OffsetTarget != Expected) return Reject(__LINE__);
        SawTerm = true;
        break;
      }
      default:
        // No constants (even numerically equal to a PC), memory, indirect
        // exits, PC-derived data, vector ops or unknown instructions.
        return Reject(__LINE__);
      }
    }
    if (!SawTerm || (B != 0u && !OffsetNode)) return Reject(__LINE__);
  }
  if (GuestOps != Result.GuestInsns || SawCond != Conditional) return Reject(__LINE__);
  // Entry and taken; conditional exits additionally relocate fallthrough.
  return Conditional ? 7u : 5u;
}

} // namespace Wafex::ColdIR
