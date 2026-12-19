// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "FloatRoundOps.h"
#include "SSEExceptionOps.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace FEXCore::CPU::Wasm64 {
namespace {
  bool IsDeadScalarFloatRoundResult(IR::Ref CodeNode, std::string_view Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  uint32_t ScalarRoundDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 VFToIScalarInsert "
                                                                                                                 "result must use an "
                                                                                                                 "allocated or fixed FPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

  void EmitRoundScalar(LoweringContext& Context, IR::OpSize ElementSize, IR::RoundMode Round, bool SuppressPrecision) {
    auto& Function = Context.Function;
    FloatRoundOps::EmitLoadControls(Function);
    FloatRoundOps::EmitClearFlags(Function);
    FloatRoundOps::EmitLane(Function, ElementSize, Round, SuppressPrecision);

    // Publish sticky status before delivering #XM. The destination remains
    // untouched until the exception check completes.
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(FloatRoundOps::MXCSROffset, 2), "Wasm64 could not reload MXCSR after scalar ROUND");
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Or();
    Require(Function.I64Store32(FloatRoundOps::MXCSROffset, 2), "Wasm64 could not update MXCSR after scalar ROUND");
    EmitSSEArithmeticExceptionIf(Context, WasmArithmeticResultLocal);
  }

  void EmitCheckDefaultMXCSR(LoweringContext& Context) {
    auto& Function = Context.Function;
    if (Context.HasHoistedDefaultMxcsr) {
      Function.LocalGet(WasmDefaultMxcsrLocal);
      Function.I32WrapI64();
      return;
    }
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(FloatRoundOps::MXCSROffset, 2), "Wasm64 could not load MXCSR for scalar float round fast-path");
    Function.I64Const(0xFFC0);
    Function.I64And();
    Function.I64Const(0x1F80);
    Function.I64Eq();
  }

  void EmitNativeScalarRound(CodeEmitter::FunctionEmitter& Function, IR::OpSize ElementSize, IR::RoundMode Round) {
    const bool IsF32 = ElementSize == IR::OpSize::i32Bit;
    switch (Round) {
    case IR::RoundMode::Host:
    case IR::RoundMode::Nearest:
      if (IsF32) Function.F32Nearest();
      else Function.F64Nearest();
      return;
    case IR::RoundMode::NegInfinity:
      if (IsF32) Function.F32Floor();
      else Function.F64Floor();
      return;
    case IR::RoundMode::PosInfinity:
      if (IsF32) Function.F32Ceil();
      else Function.F64Ceil();
      return;
    case IR::RoundMode::TowardsZero:
      if (IsF32) Function.F32Trunc();
      else Function.F64Trunc();
      return;
    }
    Require(false, "Wasm64 scalar float round received unsupported mode");
  }

  void EmitVFToIScalarInsert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFToIScalarInsert>(CodeNode);
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 VFToIScalarInsert supports only 128-bit vectors");
    Require(IROp->ElementSize == IR::OpSize::i32Bit || IROp->ElementSize == IR::OpSize::i64Bit,
            "Wasm64 VFToIScalarInsert supports only f32/f64 scalar elements (got {})", static_cast<uint8_t>(IROp->ElementSize));

    if (!Op->Vector2.IsImmediate()) {
      const IR::OpSize SourceSize = Context.IR.GetOp<IR::IROp_Header>(Op->Vector2)->Size;
      Require((SourceSize == IR::OpSize::i32Bit || SourceSize == IR::OpSize::i64Bit || SourceSize == IR::OpSize::i128Bit) &&
                static_cast<uint8_t>(SourceSize) >= static_cast<uint8_t>(IROp->ElementSize),
              "Wasm64 VFToIScalarInsert scalar source is too narrow or unsupported (source={}, element={})",
              static_cast<uint8_t>(SourceSize), static_cast<uint8_t>(IROp->ElementSize));
    }

    auto& Function = Context.Function;
    const bool DeadResult = IsDeadScalarFloatRoundResult(CodeNode, IR::GetName(IROp->Op));
    const uint32_t DestinationLocal = DeadResult ? 0 : ScalarRoundDestinationLocal(CodeNode);
    const bool SameOperand = !DeadResult && IsSameOperand(Op->Vector1, Op->Vector2);

    // Snapshot both inputs before writing the destination, which may alias either one.
    if (SameOperand) {
      EmitVectorValue(Function, Context.IR, Op->Vector1, Context.GuestEntry);
      Function.LocalSet(WasmSystemVectorLocal);
      Function.LocalGet(WasmSystemVectorLocal);
    } else {
      EmitFPRValue(Function, Context.IR, Op->Vector2);
    }
    if (IROp->ElementSize == IR::OpSize::i32Bit) {
      Require(Function.I32x4ExtractLane(0), "Wasm64 could not extract the low f32 scalar round source");
      Function.I64ExtendI32U();
    } else {
      Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract the low f64 scalar round source");
    }
    Function.LocalSet(WasmScratchLocal0);

    if (!DeadResult && !SameOperand) {
      EmitVectorValue(Function, Context.IR, Op->Vector1, Context.GuestEntry);
      Function.LocalSet(WasmSystemVectorLocal);
    }

    auto EmitFastBody = [&]() {
      if (DeadResult) {
        return;
      }
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalGet(WasmScratchLocal0);
      if (IROp->ElementSize == IR::OpSize::i32Bit) {
        Function.I32WrapI64();
        Function.F32ReinterpretI32();
        EmitNativeScalarRound(Function, IROp->ElementSize, Op->Round);
        Require(Function.F32x4ReplaceLane(0), "Wasm64 could not insert fast rounded f32 scalar");
      } else {
        Function.F64ReinterpretI64();
        EmitNativeScalarRound(Function, IROp->ElementSize, Op->Round);
        Require(Function.F64x2ReplaceLane(0), "Wasm64 could not insert fast rounded f64 scalar");
      }
      Function.LocalSet(DestinationLocal);
    };

    if (Context.SystemImports && Context.SystemImports->NativeFloatMath) {
      EmitFastBody();
      (void)Op->ZeroUpperBits;
      return;
    }

    EmitCheckDefaultMXCSR(Context);
    Function.IfLikely();
    EmitFastBody();
    Function.Else();
    // x86 roundss/roundsd under MXCSR=0x9FC0 flush subnormal inputs before rounding (exact for all 4 rounding modes).
    EmitCheckFtzDazMXCSR(Context);
    Function.IfLikely();
    if (!DeadResult) {
      const bool IsF32 = (IROp->ElementSize == IR::OpSize::i32Bit);
      Function.LocalGet(WasmScratchLocal0);
      if (IsF32) {
        Function.I32WrapI64();
        Function.I32x4Splat();
      } else {
        Function.I64x2Splat();
      }
      Function.LocalSet(WasmSecondaryVectorLocal);
      Function.LocalGet(WasmSystemVectorLocal);
      EmitFlushSubnormalsToZero(Function, WasmSecondaryVectorLocal, IsF32);
      if (IsF32) {
        Require(Function.F32x4ExtractLane(0), "Wasm64 could not extract DAZ scalar f32 round input");
        EmitNativeScalarRound(Function, IROp->ElementSize, Op->Round);
        Require(Function.F32x4ReplaceLane(0), "Wasm64 could not insert DAZ rounded f32 scalar");
      } else {
        Require(Function.F64x2ExtractLane(0), "Wasm64 could not extract DAZ scalar f64 round input");
        EmitNativeScalarRound(Function, IROp->ElementSize, Op->Round);
        Require(Function.F64x2ReplaceLane(0), "Wasm64 could not insert DAZ rounded f64 scalar");
      }
      Function.LocalSet(DestinationLocal);
    }
    Function.Else();

    EmitRoundScalar(Context, IROp->ElementSize, Op->Round, Op->SuppressPrecision);

    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalGet(WasmScratchLocal2);
      if (IROp->ElementSize == IR::OpSize::i32Bit) {
        Function.I32WrapI64();
        Require(Function.I32x4ReplaceLane(0), "Wasm64 could not insert rounded f32 scalar into the result");
      } else {
        Require(Function.I64x2ReplaceLane(0), "Wasm64 could not insert rounded f64 scalar into the result");
      }
      Function.LocalSet(DestinationLocal);
    }
    Function.End();
    Function.End();

    // ZeroUpperBits concerns the non-returned upper half of a 256-bit AVX value.
    // This lowering accepts only the 128-bit SSE/AVX form, whose remaining lanes
    // are copied from Vector1 regardless of that flag.
    (void)Op->ZeroUpperBits;
  }
} // namespace

void EmitScalarFloatRound(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VFTOISCALARINSERT: EmitVFToIScalarInsert(Context, CodeNode, IROp); return;
  default: EmitUnsupported(IROp); return;
  }
}

} // namespace FEXCore::CPU::Wasm64
