// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> ZeroVector {};

  enum class SHA1Function : uint8_t {
    Choose,
    Parity,
    Majority,
  };

  uint32_t SHA1DestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 SHA1 result must "
                                                                                                                 "use an allocated or "
                                                                                                                 "fixed FPR local");
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 SHA1 allocated FPR {} is out of range", Destination.Reg);
    } else {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 SHA1 fixed FPR {} is out of range", Destination.Reg);
    }
    return LocalForRegister(Destination);
  }

  void ValidateFPRValue(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation, const char* OperandName) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid {} operand", Operation, OperandName);
    if (!Value.IsImmediate()) {
      const auto Size = IR.GetOp<IR::IROp_Header>(Value)->Size;
      Require(Size == IR::OpSize::i8Bit || Size == IR::OpSize::i16Bit || Size == IR::OpSize::i32Bit || Size == IR::OpSize::i64Bit ||
                Size == IR::OpSize::i128Bit,
              "Wasm64 {} {} operand has unsupported size {} bits", Operation, OperandName, IR::OpSizeAsBits(Size));
    }
  }

  void ValidateVector128Value(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation, const char* OperandName) {
    ValidateFPRValue(IR, Value, Operation, OperandName);
    if (!Value.IsImmediate()) {
      const auto Size = IR.GetOp<IR::IROp_Header>(Value)->Size;
      Require(Size == IR::OpSize::i128Bit, "Wasm64 {} {} operand must be 128 bits (got {} bits)", Operation, OperandName, IR::OpSizeAsBits(Size));
    }
  }

  void ValidateSHA1EValue(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation) {
    ValidateFPRValue(IR, Value, Operation, "E");
    if (!Value.IsImmediate()) {
      const auto Size = IR.GetOp<IR::IROp_Header>(Value)->Size;
      Require(Size == IR::OpSize::i32Bit || Size == IR::OpSize::i64Bit || Size == IR::OpSize::i128Bit,
              "Wasm64 {} E operand must contain a low i32 (got {} bits)", Operation, IR::OpSizeAsBits(Size));
    }
  }

  void EmitOperandLane(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Operand, uint8_t Lane,
                       const char* Operation) {
    EmitFPRValue(Function, IR, Operand);
    Require(Function.I32x4ExtractLane(Lane), "Wasm64 {} could not extract source dword lane {}", Operation, Lane);
  }

  void EmitStateLane(CodeEmitter::FunctionEmitter& Function, uint8_t Lane, const char* Operation) {
    Function.LocalGet(WasmSystemVectorLocal);
    Require(Function.I32x4ExtractLane(Lane), "Wasm64 {} could not extract working-state lane {}", Operation, Lane);
  }

  void EmitScratchI32(CodeEmitter::FunctionEmitter& Function, uint32_t Local) {
    Function.LocalGet(Local);
    Function.I32WrapI64();
  }

  void EmitStoreI32(CodeEmitter::FunctionEmitter& Function, uint32_t Local) {
    Function.I64ExtendI32U();
    Function.LocalSet(Local);
  }

  void EmitRotateScratchLeft(CodeEmitter::FunctionEmitter& Function, uint32_t Local, uint8_t Amount) {
    EmitScratchI32(Function, Local);
    Function.I32Const(Amount);
    Function.I32Shl();
    EmitScratchI32(Function, Local);
    Function.I32Const(32 - Amount);
    Function.I32ShrU();
    Function.I32Or();
  }

  void EmitStateRotateLeft(CodeEmitter::FunctionEmitter& Function, uint8_t Lane, uint8_t Amount, const char* Operation) {
    EmitStateLane(Function, Lane, Operation);
    EmitStoreI32(Function, WasmScratchLocal2);
    EmitRotateScratchLeft(Function, WasmScratchLocal2, Amount);
  }

  void EmitInsertLocalI32(CodeEmitter::FunctionEmitter& Function, uint32_t VectorLocal, uint32_t ScalarLocal, uint8_t Lane, const char* Operation) {
    Function.LocalGet(VectorLocal);
    EmitScratchI32(Function, ScalarLocal);
    Require(Function.I32x4ReplaceLane(Lane), "Wasm64 {} could not replace result dword lane {}", Operation, Lane);
    Function.LocalSet(VectorLocal);
  }

  void EmitInsertI32(CodeEmitter::FunctionEmitter& Function, uint32_t VectorLocal, uint8_t Lane, const char* Operation, auto&& EmitScalar) {
    Function.LocalGet(VectorLocal);
    EmitScalar();
    Require(Function.I32x4ReplaceLane(Lane), "Wasm64 {} could not replace result dword lane {}", Operation, Lane);
    Function.LocalSet(VectorLocal);
  }

  void EmitSHA1RoundFunction(CodeEmitter::FunctionEmitter& Function, SHA1Function Kind, const char* Operation) {
    switch (Kind) {
    case SHA1Function::Choose:
      // Ch(B,C,D) = D ^ (B & (C ^ D)).
      EmitStateLane(Function, 2, Operation);
      EmitStateLane(Function, 3, Operation);
      Function.I32Xor();
      EmitStoreI32(Function, WasmScratchLocal2);
      EmitStateLane(Function, 1, Operation);
      EmitScratchI32(Function, WasmScratchLocal2);
      Function.I32And();
      EmitStateLane(Function, 3, Operation);
      Function.I32Xor();
      return;
    case SHA1Function::Parity:
      EmitStateLane(Function, 1, Operation);
      EmitStateLane(Function, 2, Operation);
      Function.I32Xor();
      EmitStateLane(Function, 3, Operation);
      Function.I32Xor();
      return;
    case SHA1Function::Majority:
      EmitStateLane(Function, 1, Operation);
      EmitStateLane(Function, 2, Operation);
      Function.I32And();
      EmitStoreI32(Function, WasmScratchLocal2);
      EmitStateLane(Function, 1, Operation);
      EmitStateLane(Function, 3, Operation);
      Function.I32And();
      EmitScratchI32(Function, WasmScratchLocal2);
      Function.I32Or();
      EmitStateLane(Function, 2, Operation);
      EmitStateLane(Function, 3, Operation);
      Function.I32And();
      Function.I32Or();
      return;
    }
  }

  template<typename OpType>
  void EmitSHA1Rounds(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, SHA1Function Kind, const char* Operation) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 128-bit state vectors", Operation);
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    ValidateVector128Value(Context.IR, Op->Src1, Operation, "state");
    ValidateSHA1EValue(Context.IR, Op->Src2, Operation);
    ValidateVector128Value(Context.IR, Op->Src3, Operation, "message");

    auto& Function = Context.Function;
    const uint32_t DestinationLocal = SHA1DestinationLocal(CodeNode);

    // The frontend reverses x86 dword lanes before creating these ARM-shaped
    // SHA1 IR operations. The working vector is therefore [A,B,C,D], E is the
    // low dword of Src2, and Src3 contains [W0,W1,W2,W3]. Keep all source FPRs
    // untouched until the full four-round result is ready, including aliasing
    // cases where the destination equals any input register.
    EmitFPRValue(Function, Context.IR, Op->Src1);
    Function.LocalSet(WasmSystemVectorLocal);
    EmitOperandLane(Function, Context.IR, Op->Src2, 0, Operation);
    EmitStoreI32(Function, WasmScratchLocal0);

    for (uint8_t Round = 0; Round < 4; ++Round) {
      EmitStateLane(Function, 0, Operation);
      EmitStoreI32(Function, WasmScratchLocal1); // A

      // T = E + ROL5(A) + f(B,C,D) + W[Round]. All arithmetic is i32 and
      // wraps modulo 2^32, as required by SHA-1.
      EmitScratchI32(Function, WasmScratchLocal0);
      EmitRotateScratchLeft(Function, WasmScratchLocal1, 5);
      Function.I32Add();
      EmitSHA1RoundFunction(Function, Kind, Operation);
      Function.I32Add();
      EmitOperandLane(Function, Context.IR, Op->Src3, Round, Operation);
      Function.I32Add();
      EmitStoreI32(Function, WasmArithmeticResultLocal);

      // E' = D. Build the next [A,B,C,D] state in a private vector local;
      // the current state remains live until every old lane has been read.
      EmitStateLane(Function, 3, Operation);
      EmitStoreI32(Function, WasmScratchLocal0);

      Function.V128Const(ZeroVector);
      Function.LocalSet(WasmSecondaryVectorLocal);
      EmitInsertI32(Function, WasmSecondaryVectorLocal, 0, Operation, [&]() { EmitScratchI32(Function, WasmArithmeticResultLocal); });
      EmitInsertLocalI32(Function, WasmSecondaryVectorLocal, WasmScratchLocal1, 1, Operation);
      EmitInsertI32(Function, WasmSecondaryVectorLocal, 2, Operation, [&]() { EmitStateRotateLeft(Function, 1, 30, Operation); });
      EmitInsertI32(Function, WasmSecondaryVectorLocal, 3, Operation, [&]() { EmitStateLane(Function, 2, Operation); });
      Function.LocalGet(WasmSecondaryVectorLocal);
      Function.LocalSet(WasmSystemVectorLocal);
    }

    // The frontend already applies SHADataShuffle to the instruction result,
    // so the IR value itself remains in ARM SHA order [A,B,C,D].
    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalSet(DestinationLocal);
  }

  void EmitSHA1H(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    Require(IROp->Size == IR::OpSize::i32Bit, "Wasm64 VSha1H requires an i32 scalar result");
    const auto* Op = Context.IR.GetOp<IR::IROp_VSha1H>(CodeNode);
    ValidateFPRValue(Context.IR, Op->Src, "VSha1H", "source");
    auto& Function = Context.Function;

    // SHA1H reads only element zero and writes a scalar result with the rest
    // of the architectural SIMD register zeroed.
    EmitOperandLane(Function, Context.IR, Op->Src, 0, "VSha1H");
    EmitStoreI32(Function, WasmScratchLocal0);
    Function.V128Const(ZeroVector);
    EmitRotateScratchLeft(Function, WasmScratchLocal0, 30);
    Require(Function.I32x4ReplaceLane(0), "Wasm64 VSha1H could not insert its scalar result");
    Function.LocalSet(SHA1DestinationLocal(CodeNode));
  }

  void EmitSHA1SU1(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 VSha1SU1 supports only 128-bit vectors");
    const auto* Op = Context.IR.GetOp<IR::IROp_VSha1SU1>(CodeNode);
    ValidateVector128Value(Context.IR, Op->Src1, "VSha1SU1", "first source");
    ValidateVector128Value(Context.IR, Op->Src2, "VSha1SU1", "second source");
    auto& Function = Context.Function;
    const uint32_t DestinationLocal = SHA1DestinationLocal(CodeNode);

    // The frontend reverses both operands for the ARM-shaped SU1 operation and
    // shuffles the result back afterward. ARM specifies T = operand1 ^
    // (operand2 >> 32), rotates each T lane left by one, and folds ROL2(T[0])
    // into its highest lane. Keep this IR result in ARM lane order.
    constexpr std::array<uint8_t, 3> Source1Lanes {0, 1, 2};
    constexpr std::array<uint8_t, 3> Source2Lanes {1, 2, 3};
    for (uint8_t Lane = 0; Lane < 3; ++Lane) {
      EmitOperandLane(Function, Context.IR, Op->Src1, Source1Lanes[Lane], "VSha1SU1");
      EmitOperandLane(Function, Context.IR, Op->Src2, Source2Lanes[Lane], "VSha1SU1");
      Function.I32Xor();
      EmitStoreI32(Function, Lane == 0 ? WasmScratchLocal0 : Lane == 1 ? WasmScratchLocal1 : WasmScratchLocal2);
    }
    EmitOperandLane(Function, Context.IR, Op->Src1, 3, "VSha1SU1");
    EmitStoreI32(Function, WasmArithmeticResultLocal); // T[3] = Src1[3] ^ 0.

    Function.V128Const(ZeroVector);
    Function.LocalSet(WasmSecondaryVectorLocal);
    EmitInsertI32(Function, WasmSecondaryVectorLocal, 0, "VSha1SU1", [&]() { EmitRotateScratchLeft(Function, WasmScratchLocal0, 1); });
    EmitInsertI32(Function, WasmSecondaryVectorLocal, 1, "VSha1SU1", [&]() { EmitRotateScratchLeft(Function, WasmScratchLocal1, 1); });
    EmitInsertI32(Function, WasmSecondaryVectorLocal, 2, "VSha1SU1", [&]() { EmitRotateScratchLeft(Function, WasmScratchLocal2, 1); });
    EmitInsertI32(Function, WasmSecondaryVectorLocal, 3, "VSha1SU1", [&]() {
      EmitRotateScratchLeft(Function, WasmArithmeticResultLocal, 1);
      EmitRotateScratchLeft(Function, WasmScratchLocal0, 2);
      Function.I32Xor();
    });
    Function.LocalGet(WasmSecondaryVectorLocal);
    Function.LocalSet(DestinationLocal);
  }
} // namespace

void EmitSHA1(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VSHA1H: EmitSHA1H(Context, CodeNode, IROp); return;
  case IR::IROps::OP_VSHA1C: EmitSHA1Rounds<IR::IROp_VSha1C>(Context, CodeNode, IROp, SHA1Function::Choose, "VSha1C"); return;
  case IR::IROps::OP_VSHA1P: EmitSHA1Rounds<IR::IROp_VSha1P>(Context, CodeNode, IROp, SHA1Function::Parity, "VSha1P"); return;
  case IR::IROps::OP_VSHA1M: EmitSHA1Rounds<IR::IROp_VSha1M>(Context, CodeNode, IROp, SHA1Function::Majority, "VSha1M"); return;
  case IR::IROps::OP_VSHA1SU1: EmitSHA1SU1(Context, CodeNode, IROp); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
