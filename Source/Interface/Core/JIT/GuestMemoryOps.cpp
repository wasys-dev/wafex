// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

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

void EmitMemoryFaultCheck(LoweringContext& Context, bool MaterializeGuestState, GuestMemoryFaultEmitter EmitFaultState) {
  auto& Function = Context.Function;
  constexpr uint32_t FaultFlagOffset = offsetof(FEXCore::Core::CpuStateFrame, SynchronousFaultData) +
                                       offsetof(FEXCore::Core::CpuStateFrame::SynchronousFaultDataStruct, FaultToTopAndGeneratedException);

  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load8U(FaultFlagOffset), "Wasm64 could not read the guest-memory synchronous-fault flag");
  Function.I64Eqz();
  Function.I32Eqz();
  Function.If();

  // The helper has already recorded the precise signal, trap, and faulting
  // address. Materialize guest state and return that record without replacing it.
  // A thunk call enters here with its frame already materialized at the call RIP.
  if (MaterializeGuestState && !EmitFaultState && TryEmitSharedColdExit(Context, WasmExitReason::GuestFault)) {
    Function.End();
    return;
  }
  if (MaterializeGuestState) {
    EmitMaterializeGuestRegisters(Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Function);
  }
  if (EmitFaultState) {
    EmitFaultState(Context);
  }
  Function.I64Const(static_cast<int64_t>(WasmExitReason::GuestFault));
  Function.Return();

  Function.End();
}

} // namespace

void EmitGuestMemoryFaultCheck(LoweringContext& Context, bool MaterializeGuestState) {
  EmitMemoryFaultCheck(Context, MaterializeGuestState, nullptr);
}

void EmitGuestMemoryLoad(LoweringContext& Context, IR::OpSize Size, GuestMemoryFaultEmitter EmitFaultState) {
  const uint32_t Width = ScalarSize(Size);
  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryLoad, "guest scalar load");

  // The address is already on the stack. Append (Frame, byte width) to match
  // FEXWasmMemoryLoad(address, frame, width).
  Context.Function.LocalGet(WasmStateParameter);
  Context.Function.I32Const(static_cast<int32_t>(Width));
  Context.Function.Call(Import);
  Context.Function.LocalSet(WasmMemoryResultLocal);
  EmitMemoryFaultCheck(Context, true, EmitFaultState);
  Context.Function.LocalGet(WasmMemoryResultLocal);
}

void EmitGuestMemoryStore(LoweringContext& Context, IR::OpSize Size, GuestMemoryFaultEmitter EmitFaultState) {
  const uint32_t Width = ScalarSize(Size);
  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryStore, "guest scalar store");

  // The address and value are already on the stack. Append (Frame, byte width)
  // to match FEXWasmMemoryStore(address, value, frame, width).
  Context.Function.LocalGet(WasmStateParameter);
  Context.Function.I32Const(static_cast<int32_t>(Width));
  Context.Function.Call(Import);
  EmitMemoryFaultCheck(Context, true, EmitFaultState);
}

void EmitGuestMemoryVectorLoad(LoweringContext& Context, IR::OpSize Size) {
  const uint32_t Width = VectorSizeBytes(Size);
  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryLoadVector, "guest vector load");

  Context.Function.LocalGet(WasmStateParameter);
  Context.Function.I32Const(static_cast<int32_t>(Width));
  Context.Function.Call(Import);
  Context.Function.LocalSet(WasmMemoryVectorLocal);
  EmitGuestMemoryFaultCheck(Context);
  Context.Function.LocalGet(WasmMemoryVectorLocal);
}

void EmitGuestMemoryVectorStore(LoweringContext& Context, IR::OpSize Size) {
  const uint32_t Width = VectorSizeBytes(Size);
  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryStoreVector, "guest vector store");

  Context.Function.LocalGet(WasmStateParameter);
  Context.Function.I32Const(static_cast<int32_t>(Width));
  Context.Function.Call(Import);
  EmitGuestMemoryFaultCheck(Context);
}

void EmitGuestMemoryAtomic(LoweringContext& Context, IR::OpSize Size, WasmGuestAtomicOperation Operation) {
  const uint32_t Width = ScalarSize(Size);
  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryAtomic, "guest scalar atomic");

  // The stack holds (address, value, expected). The helper accepts those
  // operands followed by (frame, byte width, operation).
  Context.Function.LocalGet(WasmStateParameter);
  Context.Function.I32Const(static_cast<int32_t>(Width));
  Context.Function.I32Const(static_cast<int32_t>(Operation));
  Context.Function.Call(Import);
  Context.Function.LocalSet(WasmMemoryResultLocal);
  EmitGuestMemoryFaultCheck(Context);
  Context.Function.LocalGet(WasmMemoryResultLocal);
}

void EmitGuestMemoryCAS128(LoweringContext& Context) {
  const uint32_t Import = RequireImport(Context.SystemImports, &WasmSystemImports::MemoryCAS128, "guest 128-bit compare-exchange");

  // The stack holds (address, expected, desired); the helper then receives
  // the frame and returns the previous 128-bit value.
  Context.Function.LocalGet(WasmStateParameter);
  Context.Function.Call(Import);
  Context.Function.LocalSet(WasmMemoryVectorLocal);
  EmitGuestMemoryFaultCheck(Context);
  Context.Function.LocalGet(WasmMemoryVectorLocal);
}
} // namespace FEXCore::CPU::Wasm64
