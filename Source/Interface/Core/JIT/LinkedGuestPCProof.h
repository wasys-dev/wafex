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

// Recognize a deliberately small x86-64 language in which immediates are
// literals, never implicit PC values. No memory operands, address-size or
// segment prefixes, indirect branches, calls, or returns are admitted. The IR
// proof below must independently validate every use and every exit.
inline bool ProveLiteralInstructionBoundaries(const uint8_t* Code, uint32_t Bytes,
                                              uint32_t Instructions,
                                              std::array<bool, 4096>& Starts) noexcept {
  if (!Code || !Bytes || Bytes > Starts.size()) return false;
  uint32_t Pos = 0, Count = 0;
  auto Skip = [&](uint32_t N) noexcept {
    if (N > Bytes - Pos) return false;
    Pos += N;
    return true;
  };
  while (Pos < Bytes) {
    Starts[Pos] = true;
    ++Count;
    bool Rex = false, Wide = false;
    uint8_t Op = Code[Pos++];
    if ((Op & 0xf0) == 0x40) {
      Rex = true;
      Wide = (Op & 8) != 0;
      if (Pos == Bytes) return false;
      Op = Code[Pos++];
    }
    auto RegModRM = [&]() noexcept {
      if (Pos == Bytes || (Code[Pos] & 0xc0) != 0xc0) return false;
      ++Pos;
      return true;
    };
    if (Op >= 0xb8 && Op <= 0xbf) {
      // Only 32-bit immediates in this subset; no movabs.
      if (Wide || !Skip(4)) return false;
    } else if (Op == 0x81 || Op == 0x83) {
      if (Pos == Bytes) return false;
      const uint8_t Group = (Code[Pos] >> 3) & 7;
      if (!(Group == 0 || Group == 1 || Group == 4 || Group == 5 ||
            Group == 6 || Group == 7) || !RegModRM() || !Skip(Op == 0x81 ? 4 : 1)) return false;
    } else if (Op == 0x05 || Op == 0x0d || Op == 0x25 || Op == 0x2d ||
               Op == 0x35 || Op == 0x3d || Op == 0xa9) {
      if (!Skip(4)) return false;
    } else if (Op == 0x89 || Op == 0x8b || Op == 0x01 || Op == 0x03 ||
               Op == 0x09 || Op == 0x0b || Op == 0x21 || Op == 0x23 ||
               Op == 0x29 || Op == 0x2b || Op == 0x31 || Op == 0x33 ||
               Op == 0x39 || Op == 0x3b || Op == 0x85) {
      if (!RegModRM()) return false;
    } else if (!Rex && Op == 0x90) {
      // NOP
    } else if (!Rex && ((Op >= 0x70 && Op <= 0x7f) || Op == 0xeb)) {
      if (!Skip(1)) return false;
    } else if (!Rex && Op == 0xe9) {
      if (!Skip(4)) return false;
    } else if (!Rex && Op == 0x0f) {
      if (Pos == Bytes || Code[Pos] < 0x80 || Code[Pos] > 0x8f) return false;
      ++Pos;
      if (!Skip(4)) return false;
    } else {
      return false;
    }
  }
  return Count == Instructions;
}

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
      case IROps::OP_INLINECONSTANT: case IROps::OP_CONSTANT:
      case IROps::OP_GUESTOPCODE: case IROps::OP_LOADREGISTER: case IROps::OP_LOADCONTEXT:
      case IROps::OP_STOREREGISTER: case IROps::OP_STORECONTEXT: case IROps::OP_COPY:
      case IROps::OP_ADD: case IROps::OP_SUB: case IROps::OP_AND: case IROps::OP_OR:
      case IROps::OP_XOR: case IROps::OP_INLINEENTRYPOINTOFFSET:
      case IROps::OP_ADDWITHFLAGS: case IROps::OP_SUBWITHFLAGS: case IROps::OP_ANDWITHFLAGS:
      case IROps::OP_ADDNZCV: case IROps::OP_SUBNZCV: case IROps::OP_TESTNZ: case IROps::OP_TESTZ:
      case IROps::OP_LOADNZCV: case IROps::OP_STORENZCV: case IROps::OP_LOADPF: case IROps::OP_STOREPF:
      case IROps::OP_LOADAF: case IROps::OP_STOREAF: case IROps::OP_CARRYINVERT: case IROps::OP_RMIFNZCV:
      case IROps::OP_NZCVSELECT: case IROps::OP_NOT: case IROps::OP_BFE: case IROps::OP_SBFE: case IROps::OP_BFI:
        continue;
      default:
        if (!FirstUnsupported) FirstUnsupported = static_cast<uint32_t>(Op->Op) + 1;
        break;
      }
    }
  }
  return Shape;
}

// Proof for post-RA x86-64 blocks. Offsets may only feed terminal exits;
// other values must originate in guest GPRs, flags or independently verified
// literal instructions. No memory, PC-as-data, spills or unknown operations
// are accepted.
// Multi-block graphs have one entry and only forward internal edges. The
// caller must recheck the exact code bytes and page at the new entry.
[[nodiscard]] inline std::optional<int64_t> ProveLinkedGuestPC(
    const IR::IRListView& List, uint64_t Entry, uint32_t DecodedBytes,
    uint32_t DecodedInstructions, LinkedPCProofStatus* Status = nullptr,
    uint32_t* RejectedOp = nullptr, int64_t* MinExit = nullptr, int64_t* MaxExit = nullptr,
    const uint8_t* Code = nullptr) noexcept {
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

  constexpr size_t MaxBlocks = 64;
  std::array<Ref, MaxBlocks> Blocks {};
  std::array<uint16_t, MaxNodes> BlockOrder {};
  size_t BlockCount = 0;
  size_t EntryCount = 0;
  for (auto [Node, Header] : List.GetBlocks()) {
    if (!Header || BlockCount == MaxBlocks) return Reject(LinkedPCProofStatus::NotSingleBlock);
    const auto* B = List.GetOp<IROp_CodeBlock>(Node);
    const auto Id = List.GetID(Node).Value;
    if (!B || Id >= MaxNodes || BlockOrder[Id] || B->GuestEntryOffset >= DecodedBytes ||
        (B->EntryPoint && B->GuestEntryOffset != 0)) return Reject(LinkedPCProofStatus::NotSingleBlock);
    if (B->EntryPoint) ++EntryCount;
    Blocks[BlockCount] = Node;
    BlockOrder[Id] = static_cast<uint16_t>(++BlockCount);
  }
  if (!BlockCount || EntryCount != 1) return Reject(LinkedPCProofStatus::NotSingleBlock);
  const auto* FirstBlock = List.GetOp<IROp_CodeBlock>(Blocks[0]);
  if (!FirstBlock || !FirstBlock->EntryPoint || FirstBlock->GuestEntryOffset != 0)
    return Reject(LinkedPCProofStatus::NotSingleBlock);

  std::array<bool, MaxNodes> Known {};
  std::array<bool, 32> ScratchGpr {};
  auto Gpr = [](PhysicalRegister R) noexcept {
    return (R.AsRegClass() == RegClass::GPR && R.Reg < 31) ||
           (R.AsRegClass() == RegClass::GPRFixed && R.Reg < 18);
  };
  auto Scalar = [](OpSize S) noexcept { return S == OpSize::i32Bit || S == OpSize::i64Bit; };
  auto Integer = [](OpSize S) noexcept {
    return S == OpSize::i8Bit || S == OpSize::i16Bit || S == OpSize::i32Bit || S == OpSize::i64Bit;
  };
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

  auto ForwardTarget = [&](OrderedNodeWrapper V, size_t From) noexcept {
    if (V.IsInvalid() || V.IsImmediate()) return false;
    const auto Id = List.GetID(List.GetNode(V)).Value;
    return Id < MaxNodes && BlockOrder[Id] > From + 1;
  };
  std::array<bool, 4096> SeenMarkers {};
  std::array<bool, 4096> LiteralStarts {};
  // A RIP-relative LEA computes a value without accessing guest memory.
  // Admit only one exact 64-bit instruction and a direct write to its
  // encoded GPR. No other PC-derived data flow is permitted in this case.
  const bool Lea = Code && BlockCount == 1 && DecodedInstructions == 1 && DecodedBytes == 7 &&
      (Code[0] & 0xf8) == 0x48 && Code[1] == 0x8d && (Code[2] & 0xc7) == 0x05;
  const uint32_t LeaDest = Lea ? (((Code[0] & 4u) << 1) | ((Code[2] >> 3) & 7u)) : 0;
  int64_t LeaOffset = 0;
  if (Lea) {
    const uint32_t Disp = uint32_t{Code[3]} | (uint32_t{Code[4]} << 8) |
                          (uint32_t{Code[5]} << 16) | (uint32_t{Code[6]} << 24);
    LeaOffset = 7 + static_cast<int64_t>(Disp) - ((Disp & 0x80000000u) ? (int64_t{1} << 32) : 0);
  }
  Ref LeaNode {};
  bool LeaStored = false, LeaFixedDest = false;
  auto IsLeaValue = [&](OrderedNodeWrapper V) noexcept {
    if (!LeaNode || V.IsInvalid()) return false;
    // Post-RA operands may be physical registers. The restricted LEA
    // grammar below admits no intervening register definitions.
    return V.IsImmediate() ? PhysicalRegister(V) == PhysicalRegister(LeaNode) : List.GetNode(V) == LeaNode;
  };
  bool LiteralChecked = false;
  auto CheckLiterals = [&]() noexcept {
    if (LiteralChecked) return true;
    if (!ProveLiteralInstructionBoundaries(Code, DecodedBytes, DecodedInstructions, LiteralStarts)) return false;
    for (uint32_t I = 0; I < DecodedBytes; ++I)
      if (SeenMarkers[I] && !LiteralStarts[I]) return false;
    LiteralChecked = true;
    return true;
  };
  uint32_t Markers = 0;
  size_t Nodes = 0;
  size_t ExitCount = 0;
  int64_t ExitOffset = 0, LowestExit = 0, HighestExit = 0;
  for (size_t Bi = 0; Bi < BlockCount; ++Bi) {
    Known.fill(false);
    ScratchGpr.fill(false);
    const auto* BlockHeader = List.GetOp<IROp_CodeBlock>(Blocks[Bi]);
    uint32_t BlockMarkers = 0, LastOffset = 0;
    Ref OffsetNode {};
    int64_t BlockExitOffset = 0;
    bool Terminated = false;
    // FEX creates markerless blocks for an edge that exits the decoded
    // region. Accept only the exact offset/exit wrapper in such blocks.
    const bool ExitWrapper = BlockCount > 1 && !BlockHeader->EntryPoint && !BlockHeader->GuestBlockBoundary;
    if (ExitWrapper && BlockHeader->GuestEntryOffset != 0) return Reject(LinkedPCProofStatus::NotSingleBlock);
    for (auto [N, H] : List.GetCode(Blocks[Bi])) {
      CurrentOp = H ? static_cast<uint32_t>(H->Op) + 1 : 0;
      if (!H || ++Nodes > MaxNodes || List.GetID(N).Value >= MaxNodes ||
          (Terminated && H->Op != IROps::OP_ENDBLOCK && H->Op != IROps::OP_DUMMY)) return Reject(LinkedPCProofStatus::UnsupportedIR);
      if (ExitWrapper && H->Op != IROps::OP_DUMMY && H->Op != IROps::OP_BEGINBLOCK &&
          H->Op != IROps::OP_ENDBLOCK && H->Op != IROps::OP_CODEBLOCK &&
          H->Op != IROps::OP_INLINEENTRYPOINTOFFSET && H->Op != IROps::OP_EXITFUNCTION)
        return Reject(LinkedPCProofStatus::UnsupportedIR);
      if (Lea && H->Op != IROps::OP_DUMMY && H->Op != IROps::OP_BEGINBLOCK &&
          H->Op != IROps::OP_ENDBLOCK && H->Op != IROps::OP_CODEBLOCK &&
          H->Op != IROps::OP_INVALIDATEFLAGS && H->Op != IROps::OP_GUESTOPCODE &&
          H->Op != IROps::OP_ENTRYPOINTOFFSET && H->Op != IROps::OP_STOREREGISTER &&
          H->Op != IROps::OP_STORECONTEXT && H->Op != IROps::OP_INLINEENTRYPOINTOFFSET &&
          H->Op != IROps::OP_EXITFUNCTION) return Reject(LinkedPCProofStatus::UnsupportedIR);
      switch (H->Op) {
      case IROps::OP_DUMMY:
      case IROps::OP_BEGINBLOCK:
      case IROps::OP_ENDBLOCK:
      case IROps::OP_CODEBLOCK:
      case IROps::OP_INVALIDATEFLAGS: // Liveness marker, emits no code.
        break;
      case IROps::OP_GUESTOPCODE: {
        const uint32_t O = List.GetOp<IROp_GuestOpcode>(N)->GuestEntryOffset;
        if (O >= DecodedBytes || (LiteralChecked && !LiteralStarts[O]) || SeenMarkers[O] ||
            (!BlockMarkers ? O != BlockHeader->GuestEntryOffset : O <= LastOffset) ||
            ++Markers > DecodedInstructions)
          return Reject(LinkedPCProofStatus::UnsupportedIR);
        SeenMarkers[O] = true;
        ++BlockMarkers;
        LastOffset = O;
        break;
      }
      case IROps::OP_LOADREGISTER: {
        const auto* L = List.GetOp<IROp_LoadRegister>(N);
        if (!BlockMarkers || !Scalar(H->Size) || L->Class != RegClass::GPR || L->Reg >= 16 || !Define(N))
          return Reject(LinkedPCProofStatus::UnsupportedIR);
        break;
      }
      case IROps::OP_LOADCONTEXT: {
        const auto* L = List.GetOp<IROp_LoadContext>(N);
        if (!BlockMarkers || !Scalar(H->Size) || L->Class != RegClass::GPR || !IsGprOffset(L->Offset) || !Define(N))
          return Reject(LinkedPCProofStatus::UnsupportedIR);
        break;
      }
      case IROps::OP_STOREREGISTER: {
        const PhysicalRegister D(N);
        const auto V = List.GetOp<IROp_StoreRegister>(N)->Value;
        if (Lea) {
          if (!BlockMarkers || H->Size != OpSize::i64Bit || LeaStored || !LeaNode ||
              D.AsRegClass() != RegClass::GPRFixed || D.Reg != LeaDest || !IsLeaValue(V))
            return Reject(LinkedPCProofStatus::UnsupportedIR);
          LeaStored = true;
        } else if (!BlockMarkers || !Scalar(H->Size) || D.AsRegClass() != RegClass::GPRFixed ||
                   D.Reg >= 16 || !KnownValue(V)) return Reject(LinkedPCProofStatus::UnsupportedIR);
        break;
      }
      case IROps::OP_STORECONTEXT: {
        const auto* S = List.GetOp<IROp_StoreContext>(N);
        if (Lea) {
          if (!BlockMarkers || H->Size != OpSize::i64Bit || LeaStored || !LeaNode ||
              S->Class != RegClass::GPR || S->Offset != GprBase + LeaDest * GprStride || !IsLeaValue(S->Value))
            return Reject(LinkedPCProofStatus::UnsupportedIR);
          LeaStored = true;
        } else if (!BlockMarkers || !Scalar(H->Size) || S->Class != RegClass::GPR ||
                   !IsGprOffset(S->Offset) || !KnownValue(S->Value)) return Reject(LinkedPCProofStatus::UnsupportedIR);
        break;
      }
      case IROps::OP_ENTRYPOINTOFFSET: {
        const PhysicalRegister D(N);
        if (!Lea || !BlockMarkers || LeaNode || H->Size != OpSize::i64Bit ||
            List.GetOp<IROp_EntrypointOffset>(N)->Offset != LeaOffset ||
            !Gpr(D) || (D.AsRegClass() == RegClass::GPRFixed && D.Reg != LeaDest))
          return Reject(LinkedPCProofStatus::UnsupportedIR);
        LeaNode = N;
        // RA may coalesce the result directly into the guest GPR, eliminating
        // the StoreRegister. The fixed destination is itself the write.
        LeaFixedDest = D.AsRegClass() == RegClass::GPRFixed && D.Reg == LeaDest;
        break;
      }
      case IROps::OP_COPY:
        if (!BlockMarkers || !Scalar(H->Size) || !KnownValue(List.GetOp<IROp_Copy>(N)->Source) || !Define(N))
          return Reject(LinkedPCProofStatus::UnsupportedIR);
        break;
      case IROps::OP_INLINECONSTANT:
        // An inline constant has no allocated register. Its uses are still
        // checked by KnownValue; it can never be an exit target.
        if (!BlockMarkers || H->Size != OpSize::i64Bit || !CheckLiterals())
          return Reject(LinkedPCProofStatus::UnsupportedIR);
        Known[List.GetID(N).Value] = true;
        break;
      case IROps::OP_CONSTANT:
        if (!BlockMarkers || !Integer(H->Size) || !CheckLiterals() || !Define(N))
          return Reject(LinkedPCProofStatus::UnsupportedIR);
        break;
      case IROps::OP_ADD: case IROps::OP_SUB: case IROps::OP_AND: case IROps::OP_OR: case IROps::OP_XOR:
      case IROps::OP_ADDWITHFLAGS: case IROps::OP_SUBWITHFLAGS: case IROps::OP_ANDWITHFLAGS: {
        // All these IR operations have the same two source fields, but use their
        // own generated types rather than relying on a shared struct layout.
        bool SourcesKnown = false;
        switch (H->Op) {
        case IROps::OP_ADD: { const auto* O = List.GetOp<IROp_Add>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
        case IROps::OP_SUB: { const auto* O = List.GetOp<IROp_Sub>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
        case IROps::OP_AND: { const auto* O = List.GetOp<IROp_And>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
        case IROps::OP_OR: { const auto* O = List.GetOp<IROp_Or>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
        case IROps::OP_XOR: { const auto* O = List.GetOp<IROp_Xor>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
        case IROps::OP_ADDWITHFLAGS: { const auto* O = List.GetOp<IROp_AddWithFlags>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
        case IROps::OP_SUBWITHFLAGS: { const auto* O = List.GetOp<IROp_SubWithFlags>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
        case IROps::OP_ANDWITHFLAGS: { const auto* O = List.GetOp<IROp_AndWithFlags>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
        default: break;
        }
        if (!BlockMarkers || !Scalar(H->Size) || !SourcesKnown || !Define(N)) return Reject(LinkedPCProofStatus::UnsupportedIR);
        break;
      }
      case IROps::OP_ADDNZCV: case IROps::OP_SUBNZCV: case IROps::OP_TESTNZ: case IROps::OP_TESTZ: {
        bool SourcesKnown = false;
        switch (H->Op) {
        case IROps::OP_ADDNZCV: { const auto* O = List.GetOp<IROp_AddNZCV>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
        case IROps::OP_SUBNZCV: { const auto* O = List.GetOp<IROp_SubNZCV>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
        case IROps::OP_TESTNZ: { const auto* O = List.GetOp<IROp_TestNZ>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
        case IROps::OP_TESTZ: { const auto* O = List.GetOp<IROp_TestZ>(N); SourcesKnown = KnownValue(O->Src1) && KnownValue(O->Src2); break; }
        default: break;
        }
        if (!BlockMarkers || !Integer(H->Size) || !SourcesKnown) return Reject(LinkedPCProofStatus::UnsupportedIR);
        break;
      }
      case IROps::OP_LOADNZCV:
        if (!BlockMarkers || H->Size != OpSize::i32Bit || !Define(N)) return Reject(LinkedPCProofStatus::UnsupportedIR);
        break;
      case IROps::OP_LOADPF: case IROps::OP_LOADAF: {
        const PhysicalRegister D(N);
        const uint32_t Expected = H->Op == IROps::OP_LOADPF ? 16 : 17;
        if (!BlockMarkers || !Integer(H->Size) || D.AsRegClass() != RegClass::GPRFixed || D.Reg != Expected || !Define(N))
          return Reject(LinkedPCProofStatus::UnsupportedIR);
        break;
      }
      case IROps::OP_STORENZCV: case IROps::OP_STOREPF: case IROps::OP_STOREAF: {
        bool SourceKnown = false;
        if (H->Op == IROps::OP_STORENZCV) SourceKnown = KnownValue(List.GetOp<IROp_StoreNZCV>(N)->Value);
        if (H->Op == IROps::OP_STOREPF) SourceKnown = KnownValue(List.GetOp<IROp_StorePF>(N)->Value);
        if (H->Op == IROps::OP_STOREAF) SourceKnown = KnownValue(List.GetOp<IROp_StoreAF>(N)->Value);
        if (!BlockMarkers || !Integer(H->Size) || !SourceKnown) return Reject(LinkedPCProofStatus::UnsupportedIR);
        break;
      }
      case IROps::OP_CARRYINVERT:
        if (!BlockMarkers) return Reject(LinkedPCProofStatus::UnsupportedIR);
        break;
      case IROps::OP_RMIFNZCV:
        if (!BlockMarkers || !KnownValue(List.GetOp<IROp_RmifNZCV>(N)->Src)) return Reject(LinkedPCProofStatus::UnsupportedIR);
        break;
      case IROps::OP_NZCVSELECT: {
        const auto* O = List.GetOp<IROp_NZCVSelect>(N);
        if (!BlockMarkers || !Integer(H->Size) || !KnownValue(O->TrueVal) || !KnownValue(O->FalseVal) || !Define(N))
          return Reject(LinkedPCProofStatus::UnsupportedIR);
        break;
      }
      case IROps::OP_NOT: case IROps::OP_BFE: case IROps::OP_SBFE: case IROps::OP_BFI: {
        bool SourceKnown = false;
        if (H->Op == IROps::OP_NOT) SourceKnown = KnownValue(List.GetOp<IROp_Not>(N)->Src);
        if (H->Op == IROps::OP_BFE) SourceKnown = KnownValue(List.GetOp<IROp_Bfe>(N)->Src);
        if (H->Op == IROps::OP_SBFE) SourceKnown = KnownValue(List.GetOp<IROp_Sbfe>(N)->Src);
        if (H->Op == IROps::OP_BFI) { const auto* O = List.GetOp<IROp_Bfi>(N); SourceKnown = KnownValue(O->Dest) && KnownValue(O->Src); }
        if (!BlockMarkers || !Integer(H->Size) || !SourceKnown || !Define(N)) return Reject(LinkedPCProofStatus::UnsupportedIR);
        break;
      }
      case IROps::OP_JUMP: {
        if (!BlockMarkers || OffsetNode || !ForwardTarget(List.GetOp<IROp_Jump>(N)->TargetBlock, Bi))
          return Reject(LinkedPCProofStatus::UnsafeExit);
        Terminated = true;
        break;
      }
      case IROps::OP_CONDJUMP: {
        const auto* J = List.GetOp<IROp_CondJump>(N);
        if (!BlockMarkers || OffsetNode || !ForwardTarget(J->TrueBlock, Bi) || !ForwardTarget(J->FalseBlock, Bi) ||
            (!J->FromNZCV && (!KnownValue(J->Cmp1) || !KnownValue(J->Cmp2))))
          return Reject(LinkedPCProofStatus::UnsafeExit);
        Terminated = true;
        break;
      }
      case IROps::OP_INLINEENTRYPOINTOFFSET: {
        if ((!BlockMarkers && !ExitWrapper) || OffsetNode || H->Size != OpSize::i64Bit) return Reject(LinkedPCProofStatus::UnsafeExit);
        BlockExitOffset = List.GetOp<IROp_InlineEntrypointOffset>(N)->Offset;
        // Restrict the target to the same page and avoid a self-loop. No
        // arithmetic on untrusted signed offsets until they have been bounded.
        if ((Lea && BlockExitOffset != 7) || !BlockExitOffset || BlockExitOffset < -4095 || BlockExitOffset > 4095 ||
            static_cast<int64_t>(Entry & 4095) + BlockExitOffset < 0 ||
            static_cast<int64_t>(Entry & 4095) + BlockExitOffset > 4095) return Reject(LinkedPCProofStatus::UnsafeExit);
        OffsetNode = N;
        break;
      }
      case IROps::OP_EXITFUNCTION: {
        const auto* E = List.GetOp<IROp_ExitFunction>(N);
        if ((Lea && !LeaStored && !LeaFixedDest) || !OffsetNode || E->Hint != BranchHint::None || E->PatchSiteAddress || E->PatchSiteSize ||
            !E->CallReturnAddress.IsInvalid() || !E->CallReturnBlock.IsInvalid() ||
            E->NewRIP.IsInvalid() || E->NewRIP.IsImmediate() || List.GetNode(E->NewRIP) != OffsetNode)
          return Reject(LinkedPCProofStatus::UnsafeExit);
        if (!ExitCount++) ExitOffset = LowestExit = HighestExit = BlockExitOffset;
        if (BlockExitOffset < LowestExit) LowestExit = BlockExitOffset;
        if (BlockExitOffset > HighestExit) HighestExit = BlockExitOffset;
        Terminated = true;
        break;
      }
      default:
        return Reject(LinkedPCProofStatus::UnsupportedIR);
      }
    }
    CurrentOp = 0;
    if ((!BlockMarkers && !ExitWrapper) || !Terminated) return Reject(LinkedPCProofStatus::UnsafeExit);
  }
  if (!ExitCount || Markers != DecodedInstructions) return Reject(LinkedPCProofStatus::UnsafeExit);
  if (MinExit) *MinExit = LowestExit;
  if (MaxExit) *MaxExit = HighestExit;
  if (Status) *Status = LinkedPCProofStatus::Proven;
  return ExitOffset;
}

} // namespace FEXCore::CPU
