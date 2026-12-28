// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/IR/IntrusiveIRList.h"
#include "Interface/IR/RegisterAllocationData.h"
#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace FEXCore::CPU {

// Observation only: these categories never authorize reuse.
enum class LinkedPCProofStatus : uint32_t {
  NotChecked = 0,
  Proven = 1,
  InvalidExtent = 2,
  NotSingleBlock = 3,
  UnsupportedIR = 4,
  UnsafeExit = 5,
};

// Observation only. These counts do not participate in the proof or codegen.
// [blocks, jumps, conditional jumps, exits, call exits, return exits].
inline std::array<uint32_t, 6> ObserveLinkedPCShape(const IR::IRListView& List,
                                                    uint32_t& FirstUnsupported) noexcept {
  using namespace IR;
  std::array<uint32_t, 6> Shape {};
  FirstUnsupported = 0;
  for (auto [Block, Header] : List.GetBlocks()) {
    if (!Header) continue;
    ++Shape[0];
    for (auto [Node, Op] : List.GetCode(Block)) {
      if (!Op) continue;
      switch (Op->Op) {
      case IROps::OP_JUMP: ++Shape[1]; continue;
      case IROps::OP_CONDJUMP: ++Shape[2]; continue;
      case IROps::OP_EXITFUNCTION: {
        ++Shape[3];
        const auto Hint = List.GetOp<IROp_ExitFunction>(Node)->Hint;
        if (Hint == BranchHint::Call) ++Shape[4];
        if (Hint == BranchHint::Return) ++Shape[5];
        continue;
      }
      // The opcode-level whitelist in ProveLinkedGuestPC. Operand failures
      // are reported by the proof itself for a single-block candidate.
      case IROps::OP_DUMMY: case IROps::OP_BEGINBLOCK: case IROps::OP_ENDBLOCK:
      case IROps::OP_CODEBLOCK: case IROps::OP_INVALIDATEFLAGS:
      case IROps::OP_GUESTOPCODE: case IROps::OP_LOADREGISTER: case IROps::OP_LOADCONTEXT:
      case IROps::OP_STOREREGISTER: case IROps::OP_STORECONTEXT: case IROps::OP_COPY:
      case IROps::OP_ADD: case IROps::OP_SUB: case IROps::OP_AND: case IROps::OP_OR:
      case IROps::OP_XOR: case IROps::OP_INLINEENTRYPOINTOFFSET:
        continue;
      default:
        if (!FirstUnsupported) FirstUnsupported = static_cast<uint32_t>(Op->Op) + 1;
        break;
      }
    }
  }
  return Shape;
}

// Proof for a single post-RA x86-64 block. An offset may only feed the
// terminal exit; all other values must originate in guest GPRs. This deliberately
// rejects constants, flags, memory, PC-as-data, spills and unknown operations.
// The caller must recheck the exact code bytes and page at the new entry.
[[nodiscard]] inline std::optional<int64_t> ProveLinkedGuestPC(
    const IR::IRListView& List, uint64_t Entry, uint32_t DecodedBytes,
    uint32_t DecodedInstructions, LinkedPCProofStatus* Status = nullptr,
    uint32_t* RejectedOp = nullptr) noexcept {
  uint32_t CurrentOp = 0;
  if (RejectedOp) *RejectedOp = 0;
  auto Reject = [&](LinkedPCProofStatus Reason) noexcept -> std::optional<int64_t> {
    if (Status) *Status = Reason;
    if (RejectedOp && (Reason == LinkedPCProofStatus::UnsupportedIR || Reason == LinkedPCProofStatus::UnsafeExit)) {
      *RejectedOp = CurrentOp;
    }
    return std::nullopt;
  };
  using namespace IR;
  constexpr uint64_t UserLimit = uint64_t{1} << 47;
  constexpr size_t MaxNodes = 4096;
  constexpr uint64_t GprBase = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]);
  constexpr uint64_t GprStride = sizeof(FEXCore::Core::CPUState::gregs[0]);
  static_assert(GprStride == 8);
  if (!List.PostRA() || !List.GetHeader() || List.GetHeader()->OriginalRIP != Entry ||
      Entry == 0 || Entry >= UserLimit || !DecodedBytes || !DecodedInstructions ||
      DecodedBytes > 4096 - (Entry & 4095) || DecodedBytes > UserLimit - Entry) {
    return Reject(LinkedPCProofStatus::InvalidExtent);
  }

  Ref Block {};
  for (auto [Node, Header] : List.GetBlocks()) {
    if (!Header || Block) return Reject(LinkedPCProofStatus::NotSingleBlock);
    const auto* B = List.GetOp<IROp_CodeBlock>(Node);
    if (!B || B->GuestEntryOffset != 0) return Reject(LinkedPCProofStatus::NotSingleBlock);
    Block = Node;
  }
  if (!Block) return Reject(LinkedPCProofStatus::NotSingleBlock);

  std::array<bool, MaxNodes> Known {};
  std::array<bool, 32> ScratchGpr {};
  auto Gpr = [](PhysicalRegister R) noexcept {
    return (R.AsRegClass() == RegClass::GPR && R.Reg < 31) ||
           (R.AsRegClass() == RegClass::GPRFixed && R.Reg < 16);
  };
  auto Scalar = [](OpSize S) noexcept { return S == OpSize::i32Bit || S == OpSize::i64Bit; };
  auto IsGprOffset = [&](uint64_t O) noexcept {
    return O >= GprBase && O - GprBase < 16 * GprStride && (O - GprBase) % GprStride == 0;
  };
  auto KnownValue = [&](OrderedNodeWrapper V) noexcept {
    if (V.IsInvalid()) return false;
    if (V.IsImmediate()) {
      const PhysicalRegister R(V);
      return Gpr(R) && (R.AsRegClass() == RegClass::GPRFixed || ScratchGpr[R.Reg]);
    }
    const uint32_t Id = List.GetID(List.GetNode(V)).Value;
    return Id < MaxNodes && Known[Id];
  };
  auto Define = [&](Ref N) noexcept {
    const uint32_t Id = List.GetID(N).Value;
    const PhysicalRegister R(N);
    if (Id >= MaxNodes || !Gpr(R)) return false;
    Known[Id] = true;
    if (R.AsRegClass() == RegClass::GPR) ScratchGpr[R.Reg] = true;
    return true;
  };

  uint32_t Markers = 0, LastOffset = 0;
  size_t Nodes = 0;
  Ref OffsetNode {};
  int64_t ExitOffset = 0;
  bool SawExit = false;
  for (auto [N, H] : List.GetCode(Block)) {
    CurrentOp = H ? static_cast<uint32_t>(H->Op) + 1 : 0;
    if (!H || ++Nodes > MaxNodes || List.GetID(N).Value >= MaxNodes ||
        (SawExit && H->Op != IROps::OP_ENDBLOCK && H->Op != IROps::OP_DUMMY)) return Reject(LinkedPCProofStatus::UnsupportedIR);
    switch (H->Op) {
    case IROps::OP_DUMMY:
    case IROps::OP_BEGINBLOCK:
    case IROps::OP_ENDBLOCK:
    case IROps::OP_CODEBLOCK:
    case IROps::OP_INVALIDATEFLAGS: // Liveness marker, emits no code.
      break;
    case IROps::OP_GUESTOPCODE: {
      const uint32_t O = List.GetOp<IROp_GuestOpcode>(N)->GuestEntryOffset;
      if (O >= DecodedBytes || (!Markers ? O != 0 : O <= LastOffset) || ++Markers > DecodedInstructions)
        return Reject(LinkedPCProofStatus::UnsupportedIR);
      LastOffset = O;
      break;
    }
    case IROps::OP_LOADREGISTER: {
      const auto* L = List.GetOp<IROp_LoadRegister>(N);
      if (!Markers || !Scalar(H->Size) || L->Class != RegClass::GPR || L->Reg >= 16 || !Define(N))
        return Reject(LinkedPCProofStatus::UnsupportedIR);
      break;
    }
    case IROps::OP_LOADCONTEXT: {
      const auto* L = List.GetOp<IROp_LoadContext>(N);
      if (!Markers || !Scalar(H->Size) || L->Class != RegClass::GPR || !IsGprOffset(L->Offset) || !Define(N))
        return Reject(LinkedPCProofStatus::UnsupportedIR);
      break;
    }
    case IROps::OP_STOREREGISTER: {
      const PhysicalRegister D(N);
      if (!Markers || !Scalar(H->Size) || D.AsRegClass() != RegClass::GPRFixed || D.Reg >= 16 ||
          !KnownValue(List.GetOp<IROp_StoreRegister>(N)->Value)) return Reject(LinkedPCProofStatus::UnsupportedIR);
      break;
    }
    case IROps::OP_STORECONTEXT: {
      const auto* S = List.GetOp<IROp_StoreContext>(N);
      if (!Markers || !Scalar(H->Size) || S->Class != RegClass::GPR ||
          !IsGprOffset(S->Offset) || !KnownValue(S->Value)) return Reject(LinkedPCProofStatus::UnsupportedIR);
      break;
    }
    case IROps::OP_COPY:
      if (!Markers || !Scalar(H->Size) || !KnownValue(List.GetOp<IROp_Copy>(N)->Source) || !Define(N))
        return Reject(LinkedPCProofStatus::UnsupportedIR);
      break;
    case IROps::OP_ADD: case IROps::OP_SUB: case IROps::OP_AND: case IROps::OP_OR: case IROps::OP_XOR: {
      // All these IR operations have the same two source fields, but use their
      // own generated types rather than relying on a shared struct layout.
      bool SourcesKnown = false;
      switch (H->Op) {
      case IROps::OP_ADD: { const auto* O = List.GetOp<IROp_Add>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
      case IROps::OP_SUB: { const auto* O = List.GetOp<IROp_Sub>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
      case IROps::OP_AND: { const auto* O = List.GetOp<IROp_And>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
      case IROps::OP_OR: { const auto* O = List.GetOp<IROp_Or>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
      case IROps::OP_XOR: { const auto* O = List.GetOp<IROp_Xor>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
      default: break;
      }
      if (!Markers || !Scalar(H->Size) || !SourcesKnown || !Define(N)) return Reject(LinkedPCProofStatus::UnsupportedIR);
      break;
    }
    case IROps::OP_INLINEENTRYPOINTOFFSET: {
      if (!Markers || OffsetNode || H->Size != OpSize::i64Bit) return Reject(LinkedPCProofStatus::UnsafeExit);
      ExitOffset = List.GetOp<IROp_InlineEntrypointOffset>(N)->Offset;
      // Restrict the target to the same page and avoid a self-loop. No
      // arithmetic on untrusted signed offsets until they have been bounded.
      if (!ExitOffset || ExitOffset < -4095 || ExitOffset > 4095 ||
          static_cast<int64_t>(Entry & 4095) + ExitOffset < 0 ||
          static_cast<int64_t>(Entry & 4095) + ExitOffset > 4095) return Reject(LinkedPCProofStatus::UnsafeExit);
      OffsetNode = N;
      break;
    }
    case IROps::OP_EXITFUNCTION: {
      const auto* E = List.GetOp<IROp_ExitFunction>(N);
      if (!OffsetNode || E->Hint != BranchHint::None || E->PatchSiteAddress || E->PatchSiteSize ||
          !E->CallReturnAddress.IsInvalid() || !E->CallReturnBlock.IsInvalid() ||
          E->NewRIP.IsInvalid() || E->NewRIP.IsImmediate() || List.GetNode(E->NewRIP) != OffsetNode)
        return Reject(LinkedPCProofStatus::UnsafeExit);
      SawExit = true;
      break;
    }
    default:
      return Reject(LinkedPCProofStatus::UnsupportedIR);
    }
  }
  if (!SawExit || Markers != DecodedInstructions) return Reject(LinkedPCProofStatus::UnsafeExit);
  if (Status) *Status = LinkedPCProofStatus::Proven;
  return ExitOffset;
}

} // namespace FEXCore::CPU
