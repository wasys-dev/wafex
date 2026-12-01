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

  // Contract: an i64 guest address is on the operand stack; leave a zero-extended i64 load result.
  Context.Function.LocalTee(WasmScratchLocal0);
  Context.Function.I64Const(7);
  Context.Function.I64And();
  Context.Function.LocalSet(WasmScratchLocal1);

  // An unaligned access wholly inside one 8-byte word can observe that word with
  // one SC operation. Naturally aligned accesses and word-crossing accesses
  // retain the original narrow atomic path.
  Context.Function.LocalGet(WasmScratchLocal1);
  Context.Function.I64Const(static_cast<uint8_t>(Size) - 1);
  Context.Function.I64And();
  Context.Function.I32WrapI64();
  Context.Function.LocalGet(WasmScratchLocal1);
  Context.Function.I64Const(Size == IR::OpSize::i16Bit ? 6 : 4);
  Context.Function.I64LeU();
  Context.Function.I32And();
  Context.Function.If();
  EmitWordAtomicLoad(Context.Function, Size, Operation);
  Context.Function.LocalSet(WasmScratchLocal2);
  Context.Function.Else();
  Context.Function.LocalGet(WasmScratchLocal0);
  EmitNarrowTSOLoad(Context.Function, Size, Operation);
  Context.Function.LocalSet(WasmScratchLocal2);
  Context.Function.End();

  Context.Function.LocalGet(WasmScratchLocal2);
}
} // namespace FEXCore::CPU::Wasm64
