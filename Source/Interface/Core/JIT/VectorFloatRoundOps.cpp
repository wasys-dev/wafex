// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "FloatRoundOps.h"
#include "SSEExceptionOps.h"

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSRRCOffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);

  bool IsDeadVectorFloatRoundResult(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 Vector_FToI has an unallocated live result");
    return true;
  }

  uint32_t VectorFloatRoundDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(!Destination.IsInvalid(), "Wasm64 vector float round has an invalid destination register");
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 vector float "
                                                                                                                 "round result must use an "
                                                                                                                 "allocated or fixed FPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

  uint32_t VectorFloatRoundLaneCount(IR::OpSize Size, IR::OpSize ElementSize) {
    const uint32_t VectorBytes = static_cast<uint8_t>(Size);
    const uint32_t ElementBytes = static_cast<uint8_t>(ElementSize);
    Require((Size == IR::OpSize::i64Bit || Size == IR::OpSize::i128Bit) && (ElementBytes == 4 || ElementBytes == 8), "Wasm64 Vector_FToI "
                                                                                                                     "supports only "
                                                                                                                     "64/128-bit f32/f64 "
                                                                                                                     "vectors");
    Require(VectorBytes % ElementBytes == 0, "Wasm64 Vector_FToI vector width is not a whole number of lanes");
    return VectorBytes / ElementBytes;
  }

  void EmitF32Round(CodeEmitter::FunctionEmitter& Function, IR::RoundMode Round) {
    switch (Round) {
    case IR::RoundMode::Nearest: Function.F32Nearest(); return;
    case IR::RoundMode::NegInfinity: Function.F32Floor(); return;
    case IR::RoundMode::PosInfinity: Function.F32Ceil(); return;
    case IR::RoundMode::TowardsZero: Function.F32Trunc(); return;
    case IR::RoundMode::Host: break;
    }
    Require(false, "Wasm64 scalar f32 round must use a statically selected mode");
  }

  void EmitF64Round(CodeEmitter::FunctionEmitter& Function, IR::RoundMode Round) {
    switch (Round) {
    case IR::RoundMode::Nearest: Function.F64Nearest(); return;
    case IR::RoundMode::NegInfinity: Function.F64Floor(); return;
    case IR::RoundMode::PosInfinity: Function.F64Ceil(); return;
    case IR::RoundMode::TowardsZero: Function.F64Trunc(); return;
    case IR::RoundMode::Host: break;
    }
    Require(false, "Wasm64 scalar f64 round must use a statically selected mode");
  }

  void EmitRoundOneLane(CodeEmitter::FunctionEmitter& Function, IR::OpSize ElementSize, uint32_t Lane, IR::RoundMode Round, uint32_t VectorLocal) {
    Function.LocalGet(VectorLocal);
    Function.LocalGet(VectorLocal);
    if (ElementSize == IR::OpSize::i32Bit) {
      Require(Function.I32x4ExtractLane(static_cast<uint8_t>(Lane)), "Wasm64 could not extract f32 round lane {}", Lane);
      Function.F32ReinterpretI32();
      EmitF32Round(Function, Round);
      Function.I32ReinterpretF32();
      Require(Function.I32x4ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 could not replace f32 round lane {}", Lane);
      Function.LocalSet(VectorLocal);
      return;
    }

    Require(Function.I64x2ExtractLane(static_cast<uint8_t>(Lane)), "Wasm64 could not extract f64 round lane {}", Lane);
    Function.F64ReinterpretI64();
    EmitF64Round(Function, Round);
    Function.I64ReinterpretF64();
    Require(Function.I64x2ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 could not replace f64 round lane {}", Lane);
    Function.LocalSet(VectorLocal);
  }

  void EmitRoundVectorInPlace(CodeEmitter::FunctionEmitter& Function, IR::OpSize ElementSize, uint32_t LaneCount, IR::RoundMode Round,
                              uint32_t VectorLocal) {
    for (uint32_t Lane = 0; Lane < LaneCount; ++Lane) {
      EmitRoundOneLane(Function, ElementSize, Lane, Round, VectorLocal);
    }
  }

  void EmitHostRoundVector(LoweringContext& Context, IR::OpSize ElementSize, uint32_t LaneCount, uint32_t SourceLocal, uint32_t DestinationLocal) {
    auto& Function = Context.Function;

    // MXCSR.RC is bits 13..14: nearest, down, up, truncate. Wasm's structured
    // if blocks have no value result, so every chosen branch stores its vector
    // in the dedicated system vector local before the control-flow join.
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSRRCOffset, 2), "Wasm64 could not load MXCSR for vector float rounding");
    Function.I64Const(13);
    Function.I64ShrU();
    Function.I64Const(3);
    Function.I64And();
    Function.LocalSet(WasmScratchLocal1);

    const auto EmitModeResult = [&](IR::RoundMode Round) {
      Function.LocalGet(SourceLocal);
      Function.LocalSet(WasmSystemVectorLocal);
      EmitRoundVectorInPlace(Function, ElementSize, LaneCount, Round, WasmSystemVectorLocal);
    };

    // RC=3 is the default result. RC=0..2 conditionally overwrite it below;
    // the source remains untouched until the control-flow join.
    EmitModeResult(IR::RoundMode::TowardsZero);
    for (uint32_t Mode = 0; Mode < 3; ++Mode) {
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Const(Mode);
      Function.I64Eq();
      Function.If();
      EmitModeResult(static_cast<IR::RoundMode>(Mode));
      Function.End();
    }

    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalSet(DestinationLocal);
  }

  void EmitCheckDefaultMXCSR(LoweringContext& Context) {
    auto& Function = Context.Function;
    if (Context.HasHoistedDefaultMxcsr) {
      Function.LocalGet(WasmDefaultMxcsrLocal);
      Function.I32WrapI64();
      return;
    }
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSRRCOffset, 2), "Wasm64 could not load MXCSR for vector float round fast-path");
    Function.I64Const(0xFFC0);
    Function.I64And();
    Function.I64Const(0x1F80);
    Function.I64Eq();
  }

  void EmitSIMD128Round(CodeEmitter::FunctionEmitter& Function, IR::OpSize ElementSize, IR::RoundMode Round) {
    const bool IsF32 = ElementSize == IR::OpSize::i32Bit;
    switch (Round) {
    case IR::RoundMode::Host:
    case IR::RoundMode::Nearest:
      if (IsF32) Function.F32x4Nearest();
      else Function.F64x2Nearest();
      return;
    case IR::RoundMode::NegInfinity:
      if (IsF32) Function.F32x4Floor();
      else Function.F64x2Floor();
      return;
    case IR::RoundMode::PosInfinity:
      if (IsF32) Function.F32x4Ceil();
      else Function.F64x2Ceil();
      return;
    case IR::RoundMode::TowardsZero:
      if (IsF32) Function.F32x4Trunc();
      else Function.F64x2Trunc();
      return;
    }
    Require(false, "Wasm64 SIMD128 round received unsupported mode");
  }

  void EmitSSEVectorFToI(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, const IR::IROp_Vector_FToI* Op,
                         uint32_t LaneCount) {
    auto& Function = Context.Function;
    const bool DeadResult = IsDeadVectorFloatRoundResult(CodeNode);
    const bool IsF32 = IROp->ElementSize == IR::OpSize::i32Bit;

    if (Context.SystemImports && Context.SystemImports->NativeFloatMath) {
      if (DeadResult) {
        return;
      }
      if (IROp->Size == IR::OpSize::i128Bit) {
        EmitVectorValue(Function, Context.IR, Op->Vector, Context.GuestEntry);
      } else {
        EmitFPRValue(Function, Context.IR, Op->Vector);
      }
      EmitSIMD128Round(Function, IROp->ElementSize, Op->Round);
      if (IROp->Size == IR::OpSize::i64Bit) {
        Function.I64Const(0);
        Require(Function.I64x2ReplaceLane(1), "Wasm64 could not clear the high half of a 64-bit SSE ROUND result");
      }
      Function.LocalSet(VectorFloatRoundDestinationLocal(CodeNode));
      return;
    }

    // Keep the original input and build the result on the Wasm operand stack
    // so unmasked exceptions leave the destination untouched even when it
    // aliases source.
    if (IROp->Size == IR::OpSize::i128Bit) {
      EmitVectorValue(Function, Context.IR, Op->Vector, Context.GuestEntry);
    } else {
      EmitFPRValue(Function, Context.IR, Op->Vector);
    }
    Function.LocalSet(WasmSystemVectorLocal);

    if (IROp->Size == IR::OpSize::i128Bit) {
      EmitCheckDefaultMXCSR(Context);
      Function.IfLikely();
      if (!DeadResult) {
        Function.LocalGet(WasmSystemVectorLocal);
        EmitSIMD128Round(Function, IROp->ElementSize, Op->Round);
        Function.LocalSet(VectorFloatRoundDestinationLocal(CodeNode));
      }
      Function.Else();
      // x86 roundps/roundpd under MXCSR=0x9FC0 flush subnormal inputs before rounding (exact for all 4 rounding modes).
      EmitCheckFtzDazMXCSR(Context);
      Function.IfLikely();
      if (!DeadResult) {
        EmitFlushSubnormalsToZero(Function, WasmSystemVectorLocal, IsF32);
        EmitSIMD128Round(Function, IROp->ElementSize, Op->Round);
        Function.LocalSet(VectorFloatRoundDestinationLocal(CodeNode));
      }
      Function.Else();
    }

    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      if (IROp->Size == IR::OpSize::i64Bit) {
        Function.I64Const(0);
        Require(Function.I64x2ReplaceLane(1), "Wasm64 could not clear the high half of a 64-bit SSE ROUND result");
      }
    }

    FloatRoundOps::EmitLoadControls(Function);
    FloatRoundOps::EmitClearFlags(Function);

    for (uint32_t Lane = 0; Lane < LaneCount; ++Lane) {
      Function.LocalGet(WasmSystemVectorLocal);
      if (IsF32) {
        Require(Function.I32x4ExtractLane(static_cast<uint8_t>(Lane)), "Wasm64 could not extract packed f32 ROUND lane {}", Lane);
        Function.I64ExtendI32U();
      } else {
        Require(Function.I64x2ExtractLane(static_cast<uint8_t>(Lane)), "Wasm64 could not extract packed f64 ROUND lane {}", Lane);
      }
      Function.LocalSet(WasmScratchLocal0);

      FloatRoundOps::EmitLane(Function, IROp->ElementSize, Op->Round, Op->SuppressPrecision);

      if (!DeadResult) {
        Function.LocalGet(WasmScratchLocal2);
        if (IsF32) {
          Function.I32WrapI64();
          Require(Function.I32x4ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 could not replace packed f32 ROUND lane {}", Lane);
        } else {
          Require(Function.I64x2ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 could not replace packed f64 ROUND lane {}", Lane);
        }
      }
    }

    // Merge every lane's new flags, then report the highest-priority unmasked
    // exception before committing the vector destination.
    EmitSSEConversionStatusAndExceptionIf(Context, WasmArithmeticResultLocal);
    if (!DeadResult) {
      Function.LocalSet(VectorFloatRoundDestinationLocal(CodeNode));
    }

    if (IROp->Size == IR::OpSize::i128Bit) {
      Function.End();
      Function.End();
    }
  }

  void EmitVectorFToI(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    const auto* Op = Context.IR.GetOp<IR::IROp_Vector_FToI>(CodeNode);
    const uint32_t LaneCount = VectorFloatRoundLaneCount(IROp->Size, IROp->ElementSize);
    auto& Function = Context.Function;

    if (!Op->Vector.IsImmediate()) {
      const IR::OpSize SourceSize = Context.IR.GetOp<IR::IROp_Header>(Op->Vector)->Size;
      Require(SourceSize == IR::OpSize::i64Bit || SourceSize == IR::OpSize::i128Bit,
              "Wasm64 Vector_FToI source must be a 64/128-bit vector (got {})", static_cast<uint8_t>(SourceSize));
      if (IROp->Size == IR::OpSize::i128Bit) {
        Require(SourceSize == IR::OpSize::i128Bit, "Wasm64 128-bit Vector_FToI requires a 128-bit source");
      }
    }

    if (Op->SSEInstruction) {
      EmitSSEVectorFToI(Context, CodeNode, IROp, Op, LaneCount);
      return;
    }

    if (IsDeadVectorFloatRoundResult(CodeNode)) {
      return;
    }

    const uint32_t DestinationLocal = VectorFloatRoundDestinationLocal(CodeNode);

    // Snapshot the input before writing the result. For a 64-bit vector,
    // clear the unused upper qword so no stale bits escape in the result.
    if (IROp->Size == IR::OpSize::i128Bit) {
      EmitVectorValue(Function, Context.IR, Op->Vector, Context.GuestEntry);
    } else {
      EmitFPRValue(Function, Context.IR, Op->Vector);
      Function.I64Const(0);
      Require(Function.I64x2ReplaceLane(1), "Wasm64 could not clear the high half of a 64-bit Vector_FToI result");
    }
    Function.LocalSet(DestinationLocal);

    if (Op->Round == IR::RoundMode::Host) {
      EmitHostRoundVector(Context, IROp->ElementSize, LaneCount, DestinationLocal, DestinationLocal);
      return;
    }

    Require(Op->Round == IR::RoundMode::Nearest || Op->Round == IR::RoundMode::NegInfinity || Op->Round == IR::RoundMode::PosInfinity ||
              Op->Round == IR::RoundMode::TowardsZero,
            "Wasm64 Vector_FToI has unsupported round mode {}", static_cast<uint32_t>(Op->Round));
    EmitRoundVectorInPlace(Function, IROp->ElementSize, LaneCount, Op->Round, DestinationLocal);
  }
} // namespace

void EmitVectorFloatRound(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VECTOR_FTOI: EmitVectorFToI(Context, CodeNode, IROp); return;
  default: EmitUnsupported(IROp); return;
  }
}

} // namespace FEXCore::CPU::Wasm64
