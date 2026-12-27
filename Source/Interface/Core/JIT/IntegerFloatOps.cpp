// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "IntegerFloatConversion.h"
#include "SSEExceptionOps.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);

  bool IsDeadIntegerFloatResult(IR::Ref CodeNode, std::string_view Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  uint32_t VectorDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(!Destination.IsInvalid(), "Wasm64 integer-to-float has an invalid destination register");
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 integer-to-float "
                                                                                                                 "destination must use an "
                                                                                                                 "allocated or fixed FPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

  void EmitCheckDefaultMXCSR(LoweringContext& Context) {
    // int -> float is never subnormal, so MXCSR 0x9FC0 (FTZ+DAZ+RNE+masked) is bit-exact identical to 0x1F80.
    EmitCheckDefaultOrFtzDazMXCSR(Context);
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

  const bool DeadResult = IsDeadIntegerFloatResult(CodeNode, IR::GetName(IROp->Op));
  const bool ExactI32ToF64 = SourceElementBytes == sizeof(int32_t) && DestinationElementBytes == sizeof(double);
  if (ExactI32ToF64) {
    if (DeadResult) {
      return;
    }
    auto& Function = Context.Function;
    const uint32_t DestinationLocal = VectorDestinationLocal(CodeNode);
    EmitVectorValue(Function, Context.IR, Op->Vector, Context.GuestEntry);
    EmitI32Value(Function, Context.IR, Op->Src, Context.GuestEntry);
    Function.F64ConvertI32S();
    Require(Function.F64x2ReplaceLane(0), "Wasm64 could not encode f64 lane-zero integer-to-float conversion");
    Function.LocalSet(DestinationLocal);
    return;
  }

  const uint32_t DestinationLocal = DeadResult ? 0 : VectorDestinationLocal(CodeNode);

  if (Context.SystemImports && Context.SystemImports->NativeFloatMath) {
    if (DeadResult) {
      return;
    }
    EmitVectorValue(Context.Function, Context.IR, Op->Vector, Context.GuestEntry);
    EmitValue(Context.Function, Context.IR, Op->Src, Context.GuestEntry);
    if (DestinationElementBytes == sizeof(float)) {
      if (SourceElementBytes == sizeof(int32_t)) {
        Context.Function.I32WrapI64();
        Context.Function.F32ConvertI32S();
      } else {
        Context.Function.F32ConvertI64S();
      }
      Require(Context.Function.F32x4ReplaceLane(0), "Wasm64 could not encode fast f32 integer-to-float conversion");
    } else {
      if (SourceElementBytes == sizeof(int32_t)) {
        Context.Function.I32WrapI64();
        Context.Function.F64ConvertI32S();
      } else {
        Context.Function.F64ConvertI64S();
      }
      Require(Context.Function.F64x2ReplaceLane(0), "Wasm64 could not encode fast f64 integer-to-float conversion");
    }
    Context.Function.LocalSet(DestinationLocal);
    return;
  }

  // Keep the original vector in a dedicated local until the exception check
  // passes when the result is live. The destination may differ from Vector for
  // VEX encodings, and an unmasked precision fault must not modify either.
  if (!DeadResult) {
    EmitVectorValue(Context.Function, Context.IR, Op->Vector, Context.GuestEntry);
    Context.Function.LocalSet(WasmSystemVectorLocal);
  }

  EmitValue(Context.Function, Context.IR, Op->Src, Context.GuestEntry);
  if (SourceElementBytes == sizeof(int32_t)) {
    // GPR locals carry scalar values in i64 locals. Rewrap then sign extend so
    // REX.W=0 conversions use the signed 32-bit source value.
    Context.Function.I32WrapI64();
    Context.Function.I64ExtendI32S();
  }
  Context.Function.LocalSet(WasmScratchLocal0);

  auto EmitFastBody = [&]() {
    if (DeadResult) {
      return;
    }
    Context.Function.LocalGet(WasmSystemVectorLocal);
    Context.Function.LocalGet(WasmScratchLocal0);
    if (DestinationElementBytes == sizeof(float)) {
      if (SourceElementBytes == sizeof(int32_t)) {
        Context.Function.I32WrapI64();
        Context.Function.F32ConvertI32S();
      } else {
        Context.Function.F32ConvertI64S();
      }
      Require(Context.Function.F32x4ReplaceLane(0), "Wasm64 could not encode fast f32 integer-to-float conversion");
    } else {
      Context.Function.F64ConvertI64S();
      Require(Context.Function.F64x2ReplaceLane(0), "Wasm64 could not encode fast f64 integer-to-float conversion");
    }
    Context.Function.LocalSet(DestinationLocal);
  };

  // Guard the 0x1F80/0x9FC0 fast path against inexact conversions that must
  // raise sticky MXCSR.PE: |x| <= 2^24 is always exact in f32, |x| <= 2^53 in f64.
  EmitCheckDefaultMXCSR(Context);
  const int64_t ExactLimit = DestinationElementBytes == sizeof(float) ? INT64_C(0x01000000) : INT64_C(0x0020000000000000);
  Context.Function.LocalGet(WasmScratchLocal0);
  Context.Function.I64Const(ExactLimit);
  Context.Function.I64Add();
  Context.Function.I64Const(ExactLimit * 2);
  Context.Function.I64LeU();
  Context.Function.I32And();
  Context.Function.IfLikely();
  EmitFastBody();
  Context.Function.Else();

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
    EmitSignedI64ToF64Bits(Context.Function, WasmScratchLocal0, WasmScratchLocal1, WasmArithmeticResultLocal);
  }

  // The shared conversion helpers update sticky MXCSR.PE. Determine whether
  // this conversion itself was inexact from its rounded result and unsigned
  // source magnitude, so older sticky PE cannot cause a false #XM.
  EmitIntegerToFloatPrecisionFlag(Context.Function, WasmScratchLocal0, WasmArithmeticResultLocal, DestinationElementBytes,
                                  WasmForeignGenerationLocal);
  EmitSSEConversionExceptionIf(Context, WasmForeignGenerationLocal);

  if (!DeadResult) {
    Context.Function.LocalGet(WasmSystemVectorLocal);
    Context.Function.LocalGet(WasmArithmeticResultLocal);
    if (DestinationElementBytes == sizeof(float)) {
      Context.Function.I32WrapI64();
      Require(Context.Function.I32x4ReplaceLane(0), "Wasm64 could not encode f32 lane-zero integer-to-float conversion");
    } else {
      Require(Context.Function.I64x2ReplaceLane(0), "Wasm64 could not encode f64 lane-zero integer-to-float conversion");
    }
    Context.Function.LocalSet(DestinationLocal);
  }
  Context.Function.End();

  // The result becomes visible after the unmasked precision check succeeds.
}
  void EmitCheckDefaultMXCSR(LoweringContext& Context) {
    // int -> float is never subnormal, so MXCSR 0x9FC0 (FTZ+DAZ+RNE+masked) is bit-exact identical to 0x1F80.
    EmitCheckDefaultOrFtzDazMXCSR(Context);
  }
} // namespace FEXCore::CPU::Wasm64
