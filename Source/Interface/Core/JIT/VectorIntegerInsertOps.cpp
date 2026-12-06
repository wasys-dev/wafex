// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "IntegerFloatConversion.h"
#include "SSEExceptionOps.h"

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);

  uint32_t VectorIntegerInsertDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 vector integer insert result FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 vector integer insert fixed FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 vector integer insert result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  uint32_t FPRValueBitWidth(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation, const char* Name) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid {} FPR operand", Operation, Name);
    const IR::PhysicalRegister Register = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
    Require(Register.AsRegClass() == IR::RegClass::FPR || Register.AsRegClass() == IR::RegClass::FPRFixed,
            "Wasm64 {} {} operand is not assigned to an FPR local", Operation, Name);
    if (Register.AsRegClass() == IR::RegClass::FPR) {
      Require(Register.Reg < WasmFPRLocalCount, "Wasm64 {} {} FPR {} is out of range", Operation, Name, Register.Reg);
    } else {
      Require(Register.Reg < Wasm64FixedFPRCount, "Wasm64 {} {} fixed FPR {} is out of range", Operation, Name, Register.Reg);
    }

    return Value.IsImmediate() ? 128 : IR::OpSizeAsBits(IR.GetOp<IR::IROp_Header>(Value)->Size);
  }

  void EmitSignedIntegerLaneFromSnapshot(CodeEmitter::FunctionEmitter& Function, uint8_t Lane, uint32_t SourceElementBytes) {
    Function.LocalGet(WasmSecondaryVectorLocal);
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not read VSToFVectorInsert source snapshot");
    if (SourceElementBytes == sizeof(int32_t) && Lane != 0) {
      Function.I64Const(32);
      Function.I64ShrU();
    }
    if (SourceElementBytes == sizeof(int32_t)) {
      Function.I32WrapI64();
      Function.I64ExtendI32S();
    }
    Function.LocalSet(WasmScratchLocal0);
  }

} // namespace

void EmitVectorIntegerInsert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 vector integer insert received null IR op");
  Require(IROp->Op == IR::IROps::OP_VSTOFVECTORINSERT, "Wasm64 vector integer insert received unsupported opcode {}", IR::GetName(IROp->Op));
  Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 VSToFVectorInsert supports only 128-bit vectors");
  Require(IROp->ElementSize == IR::OpSize::i32Bit || IROp->ElementSize == IR::OpSize::i64Bit, "Wasm64 VSToFVectorInsert supports only "
                                                                                              "f32/f64 destinations");

  const auto* Op = Context.IR.GetOp<IR::IROp_VSToFVectorInsert>(CodeNode);
  Require(Op != nullptr, "Wasm64 VSToFVectorInsert missing payload");
  Require(Op->SrcElementSize == IR::OpSize::i32Bit || Op->SrcElementSize == IR::OpSize::i64Bit, "Wasm64 VSToFVectorInsert supports only "
                                                                                                "signed i32/i64 FPR sources");
  Require(Op->HasTwoElements <= 1, "Wasm64 VSToFVectorInsert HasTwoElements must be zero or one");
  const uint32_t DestinationElementBytes = static_cast<uint8_t>(IROp->ElementSize);
  const uint32_t SourceElementBytes = static_cast<uint8_t>(Op->SrcElementSize);
  Require(!Op->HasTwoElements || (DestinationElementBytes == sizeof(float) && SourceElementBytes == sizeof(int32_t)), "Wasm64 "
                                                                                                                      "VSToFVectorInsert "
                                                                                                                      "two-element mode "
                                                                                                                      "requires i32-to-f32 "
                                                                                                                      "lanes");

  const uint32_t Vector1Bits = FPRValueBitWidth(Context.IR, Op->Vector1, "VSToFVectorInsert", "Vector1");
  const uint32_t Vector2Bits = FPRValueBitWidth(Context.IR, Op->Vector2, "VSToFVectorInsert", "Vector2");
  Require(Vector1Bits >= 128, "Wasm64 VSToFVectorInsert Vector1 must contain a full XMM value");
  const uint32_t RequiredSourceBits = Op->HasTwoElements ? 64 : SourceElementBytes * 8;
  Require(Vector2Bits >= RequiredSourceBits, "Wasm64 VSToFVectorInsert source is too narrow for its signed integer element(s)");

  const uint32_t DestinationLocal = VectorIntegerInsertDestinationLocal(CodeNode);
  auto& Function = Context.Function;

  // Capture both inputs before updating any destination local. CVTPI2PS reads
  // the low two signed i32 lanes; scalar conversions read the low source lane.
  // All forms preserve Vector1's other XMM lanes. ZeroUpperBits only describes
  // a 256-bit YMM half, outside this 128-bit value.
  EmitFPRValue(Function, Context.IR, Op->Vector2);
  Function.LocalSet(WasmSecondaryVectorLocal);
  EmitFPRValue(Function, Context.IR, Op->Vector1);
  Function.LocalSet(WasmSystemVectorLocal);

  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not read MXCSR rounding mode for VSToFVectorInsert");
  Function.I64Const(13);
  Function.I64ShrU();
  Function.I64Const(3);
  Function.I64And();
  Function.LocalSet(WasmScratchLocal1);

  const uint8_t LaneCount = Op->HasTwoElements ? 2 : 1;
  Function.I64Const(0);
  Function.LocalSet(WasmForeignGenerationLocal);
  for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
    EmitSignedIntegerLaneFromSnapshot(Function, Lane, SourceElementBytes);
    if (DestinationElementBytes == sizeof(float)) {
      if (SourceElementBytes == sizeof(int32_t)) {
        EmitSignedI32ToF32Bits(Function, WasmScratchLocal0, WasmScratchLocal1, WasmArithmeticResultLocal);
      } else {
        EmitSignedI64ToF32Bits(Function, WasmScratchLocal0, WasmScratchLocal1, WasmArithmeticResultLocal);
      }
    } else {
      // Sign-extended i32 values are also exact inputs to the shared i64
      // helper; the helper applies MXCSR.RC and records sticky PE.
      EmitSignedI64ToF64Bits(Function, WasmScratchLocal0, WasmScratchLocal1, WasmArithmeticResultLocal);
    }
    EmitIntegerToFloatPrecisionFlag(Function, WasmScratchLocal0, WasmArithmeticResultLocal, DestinationElementBytes, WasmScratchLocal2);
    Function.LocalGet(WasmForeignGenerationLocal);
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Or();
    Function.LocalSet(WasmForeignGenerationLocal);

    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalGet(WasmArithmeticResultLocal);
    if (DestinationElementBytes == sizeof(float)) {
      Function.I32WrapI64();
      Require(Function.I32x4ReplaceLane(Lane), "Wasm64 could not insert VSToFVectorInsert f32 lane {}", Lane);
    } else {
      Require(Function.I64x2ReplaceLane(Lane), "Wasm64 could not insert VSToFVectorInsert f64 lane {}", Lane);
    }
    Function.LocalSet(WasmSystemVectorLocal);
  }

  // All active conversion lanes have contributed their newly raised PE bit.
  // Check once before publishing any destination lane so an unmasked #XM
  // leaves the original vector intact.
  EmitSSEConversionExceptionIf(Context, WasmForeignGenerationLocal);
  Function.LocalGet(WasmSystemVectorLocal);
  Function.LocalSet(DestinationLocal);
}

} // namespace FEXCore::CPU::Wasm64
