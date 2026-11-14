// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

namespace FEXCore::CPU::Wasm64 {
namespace {
  void EmitNarrowTSOLoad(CodeEmitter::FunctionEmitter& Function, IR::OpSize Size, const char* Operation) {
    switch (Size) {
    case IR::OpSize::i16Bit:
      Require(Function.I64AtomicLoad16U(0), "Wasm64 {} could not encode an atomic i16 load", Operation);
      return;
    case IR::OpSize::i32Bit:
      Require(Function.I64AtomicLoad32U(0), "Wasm64 {} could not encode an atomic i32 load", Operation);
      return;
    default: Require(false, "Wasm64 {} supports only i16/i32 loads", Operation); return;
    }
  }

  void EmitWordAtomicLoad(CodeEmitter::FunctionEmitter& Function, IR::OpSize Size, const char* Operation) {
    // The address is already known to be unaligned within one aligned 8-byte word.
    // Subtracting its low three bits forms the naturally aligned atomic address.
    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Sub();
    Require(Function.I64AtomicLoad(0), "Wasm64 {} could not encode an aligned atomic i64 load", Operation);

    // Select the requested bytes from the same single atomic observation.
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(3);
    Function.I64Shl();
    Function.I64ShrU();
    Function.I64Const(Size == IR::OpSize::i16Bit ? 0xFFFF : 0xFFFF'FFFF);
    Function.I64And();
  }
} // namespace

void EmitTSOScalarLoad(LoweringContext& Context, IR::OpSize Size) {
  constexpr const char* Operation = "TSO scalar load";
  Require(Size == IR::OpSize::i16Bit || Size == IR::OpSize::i32Bit, "Wasm64 {} supports only i16/i32 unaligned accesses", Operation);

  auto& Function = Context.Function;
  // Contract: an i64 guest address is on the operand stack; leave a zero-extended i64 load result.
  Function.LocalSet(WasmScratchLocal0);
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(7);
  Function.I64And();
  Function.LocalSet(WasmScratchLocal1);

  // Preserve the original narrow atomic load for naturally aligned addresses.
  Function.LocalGet(WasmScratchLocal1);
  Function.I64Const(static_cast<uint8_t>(Size) - 1);
  Function.I64And();
  Function.I64Eqz();
  Function.If();
  Function.LocalGet(WasmScratchLocal0);
  EmitNarrowTSOLoad(Function, Size, Operation);
  Function.LocalSet(WasmScratchLocal2);
  Function.Else();

  // An unaligned access wholly inside one 8-byte word can observe that word with
  // one SC operation. Crossing accesses retain the original narrow atomic path,
  // including its natural-alignment trap, rather than becoming two observations.
  Function.LocalGet(WasmScratchLocal1);
  Function.I64Const(Size == IR::OpSize::i16Bit ? 6 : 4);
  Function.I64LeU();
  Function.If();
  EmitWordAtomicLoad(Function, Size, Operation);
  Function.LocalSet(WasmScratchLocal2);
  Function.Else();
  Function.LocalGet(WasmScratchLocal0);
  EmitNarrowTSOLoad(Function, Size, Operation);
  Function.LocalSet(WasmScratchLocal2);
  Function.End();
  Function.End();

  Function.LocalGet(WasmScratchLocal2);
}
} // namespace FEXCore::CPU::Wasm64
