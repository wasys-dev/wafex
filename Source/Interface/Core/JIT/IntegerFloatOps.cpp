// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "IntegerFloatConversion.h"
#include "SSEExceptionOps.h"

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);

  uint32_t VectorDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 integer-to-float "
                                                                                                                 "destination must use an "
                                                                                                                 "allocated or fixed FPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

} // namespace

void EmitIntegerFloatConvert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Op == IR::IROps::OP_VSTOFGPRINSERT, "Wasm64 integer-to-float lowering received non-VSToFGPRInsert opcode {}",
          IR::GetName(IROp->Op));
  Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 VSToFGPRInsert currently supports only 128-bit vectors");

  const auto* Op = Context.IR.GetOp<IR::IROp_VSToFGPRInsert>(CodeNode);
  const uint32_t DestinationElementBytes = static_cast<uint8_t>(IROp->ElementSize);
  const uint32_t SourceElementBytes = static_cast<uint8_t>(Op->SrcElementSize);
  Require(DestinationElementBytes == sizeof(float) || DestinationElementBytes == sizeof(double),
          "Wasm64 VSToFGPRInsert supports only f32/f64 destinations (got {} bytes)", DestinationElementBytes);
  Require(SourceElementBytes == sizeof(int32_t) || SourceElementBytes == sizeof(int64_t),
          "Wasm64 VSToFGPRInsert supports only i32/i64 sources (got {} bytes)", SourceElementBytes);

  // Keep the original vector in a dedicated local until the exception check
  // passes. The destination may differ from Vector1 for VEX encodings, and an
  // unmasked precision fault must not modify either vector register.
  EmitVectorValue(Context.Function, Context.IR, Op->Vector, Context.GuestEntry);
  const uint32_t DestinationLocal = VectorDestinationLocal(CodeNode);
  Context.Function.LocalSet(WasmSystemVectorLocal);

  EmitValue(Context.Function, Context.IR, Op->Src, Context.GuestEntry);
  if (SourceElementBytes == sizeof(int32_t)) {
    // GPR locals carry scalar values in i64 locals. Rewrap then sign extend so
    // REX.W=0 conversions use the signed 32-bit source value.
    Context.Function.I32WrapI64();
    Context.Function.I64ExtendI32S();
  }
  Context.Function.LocalSet(WasmScratchLocal0);

  Context.Function.LocalGet(WasmStateParameter);
  Require(Context.Function.I64Load32U(MXCSROffset), "Wasm64 could not load MXCSR for scalar integer-to-float conversion");
  Context.Function.I64Const(13);
  Context.Function.I64ShrU();
  Context.Function.I64Const(3);
  Context.Function.I64And();
  Context.Function.LocalSet(WasmScratchLocal1);

  if (DestinationElementBytes == sizeof(float)) {
    if (SourceElementBytes == sizeof(int32_t)) {
      EmitSignedI32ToF32Bits(Context.Function, WasmScratchLocal0, WasmScratchLocal1, WasmArithmeticResultLocal);
    } else {
      EmitSignedI64ToF32Bits(Context.Function, WasmScratchLocal0, WasmScratchLocal1, WasmArithmeticResultLocal);
    }
  } else {
    // The shared i64 helper also covers i32 sources after the sign extension above.
    EmitSignedI64ToF64Bits(Context.Function, WasmScratchLocal0, WasmScratchLocal1, WasmArithmeticResultLocal);
  }

  // The shared conversion helpers update sticky MXCSR.PE. Determine whether
  // this conversion itself was inexact from its rounded result and unsigned
  // source magnitude, so older sticky PE cannot cause a false #XM.
  EmitIntegerToFloatPrecisionFlag(Context.Function, WasmScratchLocal0, WasmArithmeticResultLocal, DestinationElementBytes,
                                  WasmForeignGenerationLocal);
  EmitSSEConversionExceptionIf(Context, WasmForeignGenerationLocal);

  Context.Function.LocalGet(WasmSystemVectorLocal);
  Context.Function.LocalGet(WasmArithmeticResultLocal);
  if (DestinationElementBytes == sizeof(float)) {
    Context.Function.I32WrapI64();
    Require(Context.Function.I32x4ReplaceLane(0), "Wasm64 could not encode f32 lane-zero integer-to-float conversion");
  } else {
    Require(Context.Function.I64x2ReplaceLane(0), "Wasm64 could not encode f64 lane-zero integer-to-float conversion");
  }
  Context.Function.LocalSet(DestinationLocal);

  // The result becomes visible after the unmasked precision check succeeds.
}
} // namespace FEXCore::CPU::Wasm64
