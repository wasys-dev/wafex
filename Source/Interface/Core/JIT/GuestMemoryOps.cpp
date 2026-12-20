// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t VectorSizeBytes(IR::OpSize Size) {
    switch (Size) {
    case IR::OpSize::i8Bit: return 1;
    case IR::OpSize::i16Bit: return 2;
    case IR::OpSize::i32Bit: return 4;
    case IR::OpSize::i64Bit: return 8;
    case IR::OpSize::i128Bit: return 16;
    default:
      Require(false, "Wasm64 guest vector memory access requires an 8/16/32/64/128-bit size (got {})", static_cast<uint8_t>(Size));
      return 0;
    }
  }

  uint32_t RequireImport(const WasmSystemImports* Imports, std::optional<uint32_t> WasmSystemImports::*ImportMember, const char* Operation) {
    Require(Imports != nullptr, "Wasm64 {} has no system-import table", Operation);
    const auto& Import = Imports->*ImportMember;
    Require(Import.has_value(), "Wasm64 {} has no guest-memory helper import", Operation);
    return *Import;
  }

void EmitMemoryFaultIfOnStack(LoweringContext& Context, bool MaterializeGuestState, GuestMemoryFaultEmitter EmitFaultState) {
  Context.Function.IfUnlikely();
  // This arm exits. The success path still has a pending marker and may
  // encounter another faulting access before the next guest instruction.
  if (MaterializeGuestState && Context.PendingGuestRIP) {
    Context.EmitPendingGuestRIP();
  }

  // The helper has already recorded the precise signal, trap, and faulting
  // address. Materialize guest state and return that record without replacing it.
  // A thunk call enters here with its frame already materialized at the call RIP.
  if (MaterializeGuestState && !EmitFaultState && TryEmitSharedColdExit(Context, WasmExitReason::GuestFault)) {
    Context.Function.End();
    return;
  }
  if (MaterializeGuestState) {
    EmitMaterializeGuestRegisters(Context.Function, Context.DirtyRegisters);
    EmitPublishGuestRIP(Context.Function);
  }
  if (EmitFaultState) {
    EmitFaultState(Context);
  }
  Context.Function.I64Const(static_cast<int64_t>(WasmExitReason::GuestFault));
  Context.Function.Return();

  Context.Function.End();
}

void EmitMemoryFaultCheck(LoweringContext& Context, bool MaterializeGuestState, GuestMemoryFaultEmitter EmitFaultState) {
  constexpr uint32_t FaultFlagOffset = offsetof(FEXCore::Core::CpuStateFrame, SynchronousFaultData) +
                                       offsetof(FEXCore::Core::CpuStateFrame::SynchronousFaultDataStruct, FaultToTopAndGeneratedException);

  Context.Function.LocalGet(WasmStateParameter);
  Require(Context.Function.I32Load8U(FaultFlagOffset), "Wasm64 could not read the guest-memory synchronous-fault flag");
  EmitMemoryFaultIfOnStack(Context, MaterializeGuestState, EmitFaultState);
}

} // namespace

void EmitGuestMemoryFaultCheck(LoweringContext& Context, bool MaterializeGuestState, GuestMemoryFaultEmitter EmitFaultState) {
  EmitMemoryFaultCheck(Context, MaterializeGuestState, EmitFaultState);
}

bool TryExtractFlatConstOffset(const LoweringContext& Ctx, IR::OrderedNodeWrapper Offset,
                               IR::MemOffsetType OffsetType, uint8_t OffsetScale, uint32_t& OutDisp) {
  if (!Ctx.SystemImports || !Ctx.SystemImports->DirectFlatGuestMemory ||
      Ctx.GuestAddressSize != IR::OpSize::i64Bit || Offset.IsInvalid()) {
    return false;
  }
  uint64_t RawConst = 0;
  if (!Ctx.TryResolveConstantValue(Offset, RawConst)) {
    return false;
  }
  int64_t Extended = 0;
  switch (OffsetType) {
  case IR::MemOffsetType::SXTX: Extended = std::bit_cast<int64_t>(RawConst); break;
  case IR::MemOffsetType::UXTW: Extended = static_cast<int64_t>(static_cast<uint32_t>(RawConst)); break;
  case IR::MemOffsetType::SXTW: Extended = static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(RawConst))); break;
  default: return false;
  }
  const __int128 Scaled = static_cast<__int128>(Extended) * static_cast<__int128>(OffsetScale);
  if (Scaled <= 0 || Scaled > 0x7fffffffLL) {
    return false;
  }
  OutDisp = static_cast<uint32_t>(Scaled);
  return true;
}

void EmitGuestMemoryLoad(LoweringContext& Context, IR::OpSize Size, GuestMemoryFaultEmitter EmitFaultState, uint32_t FlatOffset) {
  const uint32_t Width = ScalarSize(Size);
  if (Context.SystemImports != nullptr && Context.SystemImports->DirectFlatGuestMemory) {
    // Direct flat Wasm64 linear memory load (address i64 is already on the stack).
    switch (Width) {
    case 1: Require(Context.Function.I64Load8U(FlatOffset, 0), "Wasm64 flat load8"); break;
    case 2: Require(Context.Function.I64Load16U(FlatOffset, 0), "Wasm64 flat load16"); break;
    case 4: Require(Context.Function.I64Load32U(FlatOffset, 0), "Wasm64 flat load32"); break;
    case 8: Require(Context.Function.I64Load(FlatOffset, 0), "Wasm64 flat load64"); break;
    default: Require(false, "Wasm64 unsupported scalar load width {}", Width); break;
    }
    return;
  }
  if (FlatOffset != 0) {
    Context.Function.I64Const(static_cast<int64_t>(FlatOffset));
    Context.Function.I64Add();
  }
  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryLoad, "guest scalar load");

  // The address is already on the stack.
  Context.Function.LocalGet(WasmStateParameter);
  WasmFastMemKind Kind = WasmFastMemKind::Load64;
  switch (Width) {
  case 1: Kind = WasmFastMemKind::Load8; break;
  case 2: Kind = WasmFastMemKind::Load16; break;
  case 4: Kind = WasmFastMemKind::Load32; break;
  case 8: Kind = WasmFastMemKind::Load64; break;
  default: Require(false, "Wasm64 unsupported scalar load width {}", Width); break;
  }
  if (Context.EmitFastMemMemoryCall(Kind, Import)) {
    // FastMem load helpers return (val: i64, fault: i32) with fault=0 on hits,
    // avoiding both a frame FaultFlag load and a local spill on every guest load.
    EmitMemoryFaultIfOnStack(Context, true, EmitFaultState);
    return;
  }
  Context.Function.I32Const(static_cast<int32_t>(Width));
  Context.CallImport(Import);
  Context.Function.LocalSet(WasmMemoryResultLocal);
  EmitMemoryFaultCheck(Context, true, EmitFaultState);
  Context.Function.LocalGet(WasmMemoryResultLocal);
}

void EmitGuestMemoryStore(LoweringContext& Context, IR::OpSize Size, GuestMemoryFaultEmitter EmitFaultState, uint32_t FlatOffset) {
  const uint32_t Width = ScalarSize(Size);
  if (Context.SystemImports != nullptr && Context.SystemImports->DirectFlatGuestMemory) {
    // Direct flat Wasm64 linear memory store ([address: i64, value: i64] on stack).
    switch (Width) {
    case 1: Require(Context.Function.I64Store8(FlatOffset, 0), "Wasm64 flat store8"); break;
    case 2: Require(Context.Function.I64Store16(FlatOffset, 0), "Wasm64 flat store16"); break;
    case 4: Require(Context.Function.I64Store32(FlatOffset, 0), "Wasm64 flat store32"); break;
    case 8: Require(Context.Function.I64Store(FlatOffset, 0), "Wasm64 flat store64"); break;
    default: Require(false, "Wasm64 unsupported scalar store width {}", Width); break;
    }
    return;
  }
  Require(FlatOffset == 0, "Wasm64 non-flat guest store requires FlatOffset == 0");
  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryStore, "guest scalar store");

  // The address and value are already on the stack.
  Context.Function.LocalGet(WasmStateParameter);
  WasmFastMemKind Kind = WasmFastMemKind::Store64;
  switch (Width) {
  case 1: Kind = WasmFastMemKind::Store8; break;
  case 2: Kind = WasmFastMemKind::Store16; break;
  case 4: Kind = WasmFastMemKind::Store32; break;
  case 8: Kind = WasmFastMemKind::Store64; break;
  default: Require(false, "Wasm64 unsupported scalar store width {}", Width); break;
  }
  if (Context.EmitFastMemMemoryCall(Kind, Import)) {
    EmitMemoryFaultIfOnStack(Context, true, EmitFaultState);
    return;
  }
  Context.Function.I32Const(static_cast<int32_t>(Width));
  Context.CallImport(Import);
  EmitMemoryFaultCheck(Context, true, EmitFaultState);
}

void EmitGuestMemoryVectorLoad(LoweringContext& Context, IR::OpSize Size, uint32_t FlatOffset) {
  const uint32_t Width = VectorSizeBytes(Size);
  if (Context.SystemImports != nullptr && Context.SystemImports->DirectFlatGuestMemory) {
    if (Width == 4) {
      Require(Context.Function.V128Load32Zero(FlatOffset, 0), "Wasm64 flat vector load32_zero");
    } else if (Width == 8) {
      Require(Context.Function.V128Load64Zero(FlatOffset, 0), "Wasm64 flat vector load64_zero");
    } else if (Width < 16) {
      EmitGuestMemoryLoad(Context, Size, {}, FlatOffset);
      Context.Function.LocalSet(WasmMemoryResultLocal);
      Context.Function.V128Const(std::array<uint8_t, 16> {});
      Context.Function.LocalGet(WasmMemoryResultLocal);
      Require(Context.Function.I64x2ReplaceLane(0), "Wasm64 could not zero-extend flat narrow vector load");
    } else {
      Require(Context.Function.V128Load(FlatOffset, 0), "Wasm64 flat vector load128");
    }
    return;
  }
  if (FlatOffset != 0) {
    Context.Function.I64Const(static_cast<int64_t>(FlatOffset));
    Context.Function.I64Add();
  }
  if (Width < 16 && Context.FastMem != nullptr && Context.SystemImports != nullptr &&
      Context.SystemImports->MemoryLoad.has_value()) {
    EmitGuestMemoryLoad(Context, Size, {});
    Context.Function.LocalSet(WasmMemoryResultLocal);
    Context.Function.V128Const(std::array<uint8_t, 16> {});
    Context.Function.LocalGet(WasmMemoryResultLocal);
    Require(Context.Function.I64x2ReplaceLane(0), "Wasm64 could not zero-extend a narrow guest vector load");
    return;
  }

  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryLoadVector, "guest vector load");

  Context.Function.LocalGet(WasmStateParameter);
  if (Width == 16 && Context.EmitFastMemMemoryCall(WasmFastMemKind::Load128, Import)) {
    EmitMemoryFaultIfOnStack(Context, true, {});
    return;
  }
  Context.Function.I32Const(static_cast<int32_t>(Width));
  Context.CallImport(Import);
  Context.Function.LocalSet(WasmMemoryVectorLocal);
  EmitGuestMemoryFaultCheck(Context);
  Context.Function.LocalGet(WasmMemoryVectorLocal);
}

void EmitGuestMemoryVectorStore(LoweringContext& Context, IR::OpSize Size, uint32_t FlatOffset) {
  const uint32_t Width = VectorSizeBytes(Size);
  if (Context.SystemImports != nullptr && Context.SystemImports->DirectFlatGuestMemory) {
    switch (Width) {
    case 1: Require(Context.Function.V128Store8Lane(FlatOffset, 0, 0), "Wasm64 flat vector store8_lane"); break;
    case 2: Require(Context.Function.V128Store16Lane(FlatOffset, 0, 0), "Wasm64 flat vector store16_lane"); break;
    case 4: Require(Context.Function.V128Store32Lane(FlatOffset, 0, 0), "Wasm64 flat vector store32_lane"); break;
    case 8: Require(Context.Function.V128Store64Lane(FlatOffset, 0, 0), "Wasm64 flat vector store64_lane"); break;
    case 16: Require(Context.Function.V128Store(FlatOffset, 0), "Wasm64 flat vector store128"); break;
    default: Require(false, "Wasm64 unsupported flat vector store width {}", Width); break;
    }
    return;
  }
  Require(FlatOffset == 0, "Wasm64 non-flat guest vector store requires FlatOffset == 0");
  if (Width < 16 && Context.FastMem != nullptr && Context.SystemImports != nullptr &&
      Context.SystemImports->MemoryStore.has_value()) {
    Require(Context.Function.I64x2ExtractLane(0), "Wasm64 could not extract a narrow guest vector store value");
    EmitGuestMemoryStore(Context, Size, {});
    return;
  }

  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryStoreVector, "guest vector store");

  Context.Function.LocalGet(WasmStateParameter);
  if (Width == 16 && Context.EmitFastMemMemoryCall(WasmFastMemKind::Store128, Import)) {
    EmitMemoryFaultIfOnStack(Context, true, {});
    return;
  }
  Context.Function.I32Const(static_cast<int32_t>(Width));
  Context.CallImport(Import);
  EmitGuestMemoryFaultCheck(Context);
}

void EmitGuestMemoryAtomic(LoweringContext& Context, IR::OpSize Size, WasmGuestAtomicOperation Operation) {
  const uint32_t Width = ScalarSize(Size);
  if (Context.SystemImports != nullptr && Context.SystemImports->DirectFlatGuestMemory &&
      Operation != WasmGuestAtomicOperation::Negate) {
    auto& Function = Context.Function;
    // Stack holds [address, value, expected].
    if (Operation == WasmGuestAtomicOperation::CompareExchange) {
      // Wasm atomic cmpxchg expects [address, expected, value].
      Function.LocalSet(WasmScratchLocal2);
      Function.LocalSet(WasmScratchLocal1);
      Function.LocalGet(WasmScratchLocal2);
      Function.LocalGet(WasmScratchLocal1);
      switch (Width) {
      case 1: Require(Function.I64AtomicRmw8CmpxchgU(0), "Wasm64 flat atomic cmpxchg8"); break;
      case 2: Require(Function.I64AtomicRmw16CmpxchgU(0), "Wasm64 flat atomic cmpxchg16"); break;
      case 4: Require(Function.I64AtomicRmw32CmpxchgU(0), "Wasm64 flat atomic cmpxchg32"); break;
      case 8: Require(Function.I64AtomicRmwCmpxchg(0), "Wasm64 flat atomic cmpxchg64"); break;
      }
    } else {
      // Non-cmpxchg Wasm atomic RMW consumes [address, value] directly; drop unused expected.
      Function.Drop();
      if (Operation == WasmGuestAtomicOperation::Clear) {
        Function.I64Const(-1);
        Function.I64Xor();
      }
      switch (Operation) {
      case WasmGuestAtomicOperation::Swap:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8SwapU(0), "Wasm64 flat atomic swap8"); break;
        case 2: Require(Function.I64AtomicRmw16SwapU(0), "Wasm64 flat atomic swap16"); break;
        case 4: Require(Function.I64AtomicRmw32SwapU(0), "Wasm64 flat atomic swap32"); break;
        case 8: Require(Function.I64AtomicRmwSwap(0), "Wasm64 flat atomic swap64"); break;
        }
        break;
      case WasmGuestAtomicOperation::Add:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8AddU(0), "Wasm64 flat atomic add8"); break;
        case 2: Require(Function.I64AtomicRmw16AddU(0), "Wasm64 flat atomic add16"); break;
        case 4: Require(Function.I64AtomicRmw32AddU(0), "Wasm64 flat atomic add32"); break;
        case 8: Require(Function.I64AtomicRmwAdd(0), "Wasm64 flat atomic add64"); break;
        }
        break;
      case WasmGuestAtomicOperation::Subtract:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8SubU(0), "Wasm64 flat atomic sub8"); break;
        case 2: Require(Function.I64AtomicRmw16SubU(0), "Wasm64 flat atomic sub16"); break;
        case 4: Require(Function.I64AtomicRmw32SubU(0), "Wasm64 flat atomic sub32"); break;
        case 8: Require(Function.I64AtomicRmwSub(0), "Wasm64 flat atomic sub64"); break;
        }
        break;
      case WasmGuestAtomicOperation::And:
      case WasmGuestAtomicOperation::Clear:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8AndU(0), "Wasm64 flat atomic and8"); break;
        case 2: Require(Function.I64AtomicRmw16AndU(0), "Wasm64 flat atomic and16"); break;
        case 4: Require(Function.I64AtomicRmw32AndU(0), "Wasm64 flat atomic and32"); break;
        case 8: Require(Function.I64AtomicRmwAnd(0), "Wasm64 flat atomic and64"); break;
        }
        break;
      case WasmGuestAtomicOperation::Or:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8OrU(0), "Wasm64 flat atomic or8"); break;
        case 2: Require(Function.I64AtomicRmw16OrU(0), "Wasm64 flat atomic or16"); break;
        case 4: Require(Function.I64AtomicRmw32OrU(0), "Wasm64 flat atomic or32"); break;
        case 8: Require(Function.I64AtomicRmwOr(0), "Wasm64 flat atomic or64"); break;
        }
        break;
      case WasmGuestAtomicOperation::Xor:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8XorU(0), "Wasm64 flat atomic xor8"); break;
        case 2: Require(Function.I64AtomicRmw16XorU(0), "Wasm64 flat atomic xor16"); break;
        case 4: Require(Function.I64AtomicRmw32XorU(0), "Wasm64 flat atomic xor32"); break;
        case 8: Require(Function.I64AtomicRmwXor(0), "Wasm64 flat atomic xor64"); break;
        }
        break;
      default:
        break;
      }
    }
    return;
  }
  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryAtomic, "guest scalar atomic");

  if (Context.GuestAddressSize == IR::OpSize::i64Bit && Context.HasHoistedPageCache &&
      Context.FastMem != nullptr && Operation != WasmGuestAtomicOperation::Negate) {
    auto& Function = Context.Function;
    // The stack holds (address, value, expected). Save into scratch locals so
    // the inline PageCache fast path can execute native Wasm atomics directly.
    Function.LocalSet(WasmScratchLocal2);
    Function.LocalSet(WasmScratchLocal1);
    Function.LocalSet(WasmScratchLocal0);

    constexpr uint64_t GuestPageSize = FEXCore::Utils::FEX_PAGE_SIZE;
    if (Width > 1) {
      Function.I64Const(0);
      Function.LocalSet(WasmArithmeticResultLocal);
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(static_cast<int64_t>(Width - 1));
      Function.I64And();
      Function.I64Eqz();
      Function.IfLikely();
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(static_cast<int64_t>(GuestPageSize - Width));
      Function.LocalGet(WasmPageCacheLocal);
      Function.LocalGet(WasmMemorySeqReadTagLocal);
      Context.FastMem->EmitCall(Function, WasmFastMemKind::ProbeWriteSpan, 0);
      Function.LocalSet(WasmArithmeticResultLocal);
      Function.End();
      Function.LocalGet(WasmArithmeticResultLocal);
    } else {
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(static_cast<int64_t>(GuestPageSize - 1));
      Function.LocalGet(WasmPageCacheLocal);
      Function.LocalGet(WasmMemorySeqReadTagLocal);
      Context.FastMem->EmitCall(Function, WasmFastMemKind::ProbeWriteSpan, 0);
      Function.LocalTee(WasmArithmeticResultLocal);
    }

    Function.I64Eqz();
    Function.I32Eqz();
    Function.IfLikely();
    Function.LocalGet(WasmArithmeticResultLocal);
    if (Operation == WasmGuestAtomicOperation::CompareExchange) {
      Function.LocalGet(WasmScratchLocal2);
      Function.LocalGet(WasmScratchLocal1);
      switch (Width) {
      case 1: Require(Function.I64AtomicRmw8CmpxchgU(0), "Wasm64 atomic cmpxchg8"); break;
      case 2: Require(Function.I64AtomicRmw16CmpxchgU(0), "Wasm64 atomic cmpxchg16"); break;
      case 4: Require(Function.I64AtomicRmw32CmpxchgU(0), "Wasm64 atomic cmpxchg32"); break;
      case 8: Require(Function.I64AtomicRmwCmpxchg(0), "Wasm64 atomic cmpxchg64"); break;
      }
    } else {
      Function.LocalGet(WasmScratchLocal1);
      if (Operation == WasmGuestAtomicOperation::Clear) {
        Function.I64Const(-1);
        Function.I64Xor();
      }
      switch (Operation) {
      case WasmGuestAtomicOperation::Swap:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8SwapU(0), "Wasm64 atomic swap8"); break;
        case 2: Require(Function.I64AtomicRmw16SwapU(0), "Wasm64 atomic swap16"); break;
        case 4: Require(Function.I64AtomicRmw32SwapU(0), "Wasm64 atomic swap32"); break;
        case 8: Require(Function.I64AtomicRmwSwap(0), "Wasm64 atomic swap64"); break;
        }
        break;
      case WasmGuestAtomicOperation::Add:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8AddU(0), "Wasm64 atomic add8"); break;
        case 2: Require(Function.I64AtomicRmw16AddU(0), "Wasm64 atomic add16"); break;
        case 4: Require(Function.I64AtomicRmw32AddU(0), "Wasm64 atomic add32"); break;
        case 8: Require(Function.I64AtomicRmwAdd(0), "Wasm64 atomic add64"); break;
        }
        break;
      case WasmGuestAtomicOperation::Subtract:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8SubU(0), "Wasm64 atomic sub8"); break;
        case 2: Require(Function.I64AtomicRmw16SubU(0), "Wasm64 atomic sub16"); break;
        case 4: Require(Function.I64AtomicRmw32SubU(0), "Wasm64 atomic sub32"); break;
        case 8: Require(Function.I64AtomicRmwSub(0), "Wasm64 atomic sub64"); break;
        }
        break;
      case WasmGuestAtomicOperation::And:
      case WasmGuestAtomicOperation::Clear:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8AndU(0), "Wasm64 atomic and8"); break;
        case 2: Require(Function.I64AtomicRmw16AndU(0), "Wasm64 atomic and16"); break;
        case 4: Require(Function.I64AtomicRmw32AndU(0), "Wasm64 atomic and32"); break;
        case 8: Require(Function.I64AtomicRmwAnd(0), "Wasm64 atomic and64"); break;
        }
        break;
      case WasmGuestAtomicOperation::Or:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8OrU(0), "Wasm64 atomic or8"); break;
        case 2: Require(Function.I64AtomicRmw16OrU(0), "Wasm64 atomic or16"); break;
        case 4: Require(Function.I64AtomicRmw32OrU(0), "Wasm64 atomic or32"); break;
        case 8: Require(Function.I64AtomicRmwOr(0), "Wasm64 atomic or64"); break;
        }
        break;
      case WasmGuestAtomicOperation::Xor:
        switch (Width) {
        case 1: Require(Function.I64AtomicRmw8XorU(0), "Wasm64 atomic xor8"); break;
        case 2: Require(Function.I64AtomicRmw16XorU(0), "Wasm64 atomic xor16"); break;
        case 4: Require(Function.I64AtomicRmw32XorU(0), "Wasm64 atomic xor32"); break;
        case 8: Require(Function.I64AtomicRmwXor(0), "Wasm64 atomic xor64"); break;
        }
        break;
      default:
        break;
      }
    }
    Function.LocalSet(WasmMemoryResultLocal);
    Function.Else();
    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal1);
    Function.LocalGet(WasmScratchLocal2);
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(Width));
    Function.I32Const(static_cast<int32_t>(Operation));
    Context.CallImport(Import);
    Function.LocalSet(WasmMemoryResultLocal);
    EmitGuestMemoryFaultCheck(Context);
    Function.End();
    Function.LocalGet(WasmMemoryResultLocal);
    return;
  }

  // The stack holds (address, value, expected). The helper accepts those
  // operands followed by (frame, byte width, operation).
  Context.Function.LocalGet(WasmStateParameter);
  Context.Function.I32Const(static_cast<int32_t>(Width));
  Context.Function.I32Const(static_cast<int32_t>(Operation));
  Context.CallImport(Import);
  Context.Function.LocalSet(WasmMemoryResultLocal);
  EmitGuestMemoryFaultCheck(Context);
  Context.Function.LocalGet(WasmMemoryResultLocal);
}

void EmitGuestMemoryCAS128(LoweringContext& Context) {
  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryCAS128, "guest 128-bit compare-exchange");

  // The stack holds (address, expected, desired); the helper then receives
  // the frame and returns the previous 128-bit value.
  Context.Function.LocalGet(WasmStateParameter);
  Context.CallImport(Import);
  Context.Function.LocalSet(WasmMemoryVectorLocal);
  EmitGuestMemoryFaultCheck(Context);
  Context.Function.LocalGet(WasmMemoryVectorLocal);
}
} // namespace FEXCore::CPU::Wasm64
