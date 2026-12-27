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
      Function.I32Const(1);
      Function.I32Eq();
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
      // Fast path is exact with zero MXCSR updates iff no lane is NaN (avoids IE
      // and preserves payloads) and, when PE is unsuppressed, every lane is unchanged.
      auto EmitRoundFastGuard = [&](uint32_t SrcLocal, uint32_t RoundedLocal) {
        Function.LocalGet(SrcLocal);
        if (IsF32) {
          Function.I32Const(INT32_C(0x7fffffff));
          Function.I32x4Splat();
          Function.V128And();
          Function.I32Const(INT32_C(0x7f800000));
          Function.I32x4Splat();
          Function.I32x4GtS();
          if (!Op->SuppressPrecision) {
            Function.LocalGet(SrcLocal);
            Function.LocalGet(RoundedLocal);
            Function.F32x4Ne();
            Function.V128Or();
          }
          Function.I32x4Bitmask();
        } else {
          Function.I64Const(INT64_C(0x7fffffffffffffff));
          Function.I64x2Splat();
          Function.V128And();
          Function.I64Const(INT64_C(0x7ff0000000000000));
          Function.I64x2Splat();
          Function.I64x2GtS();
          if (!Op->SuppressPrecision) {
            Function.LocalGet(SrcLocal);
            Function.LocalGet(RoundedLocal);
            Function.F64x2Ne();
            Function.V128Or();
          }
          Function.I64x2Bitmask();
        }
        Function.I32Eqz();
      };

      Function.LocalGet(WasmSystemVectorLocal);
      EmitSIMD128Round(Function, IROp->ElementSize, Op->Round);
      Function.LocalSet(WasmSecondaryVectorLocal);

      EmitCheckDefaultMXCSR(Context);
      EmitRoundFastGuard(WasmSystemVectorLocal, WasmSecondaryVectorLocal);
      Function.I32And();
      Function.IfLikely();
      if (!DeadResult) {
        Function.LocalGet(WasmSecondaryVectorLocal);
        Function.LocalSet(VectorFloatRoundDestinationLocal(CodeNode));
      }
      Function.Else();
      // x86 roundps/roundpd under MXCSR=0x9FC0 flush subnormal inputs before rounding.
      EmitFlushSubnormals(Context, WasmSystemVectorLocal, IsF32);
      Function.LocalTee(WasmMemoryVectorLocal);
      EmitSIMD128Round(Function, IROp->ElementSize, Op->Round);
      Function.LocalSet(WasmSecondaryVectorLocal);

      EmitCheckFtzDazMXCSR(Context);
      EmitRoundFastGuard(WasmMemoryVectorLocal, WasmSecondaryVectorLocal);
      Function.I32And();
      Function.IfLikely();
      if (!DeadResult) {
        Function.LocalGet(WasmSecondaryVectorLocal);
        Function.LocalSet(VectorFloatRoundDestinationLocal(CodeNode));
      }
      Function.Else();
      if (Context.FastMem != nullptr) {
        uint32_t Mode = static_cast<uint32_t>(Op->Round) & 7u;
        if (Op->SuppressPrecision) Mode |= 8u;
        Function.LocalGet(WasmStateParameter);
        Function.LocalGet(WasmSystemVectorLocal);
        Function.I32Const(static_cast<int32_t>(Mode));
        Context.FastMem->EmitCall(Function,
                                  IsF32 ? WasmFastMemKind::VectorFloatRoundF32Slow
                                        : WasmFastMemKind::VectorFloatRoundF64Slow,
                                  0u);
        if (DeadResult) {
          Function.Drop();
        } else {
          Function.LocalSet(WasmSystemVectorLocal);
        }
        EmitSSEStoredFaultExitIf(Context);
        if (!DeadResult) {
          Function.LocalGet(WasmSystemVectorLocal);
          Function.LocalSet(VectorFloatRoundDestinationLocal(CodeNode));
        }
        Function.End();
        Function.End();
        return;
      }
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

__attribute__((minsize)) WasmCompiledInternalHelper BuildVectorFloatRoundSlowHelper(bool IsF32, bool UseMem32Table32) {
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::I64, CodeEmitter::ValType::V128, CodeEmitter::ValType::I32};
  Type.Results = {CodeEmitter::ValType::V128};
  CodeEmitter::FunctionEmitter Fn(
    Type.Params,
    {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
     CodeEmitter::ValType::V128, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
     CodeEmitter::ValType::I64, CodeEmitter::ValType::I32},
    UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse : CodeEmitter::FunctionEmitter::LocalLayout::Declared);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I32});
  }
  constexpr uint32_t State = 0, VecA = 1, Mode = 2;
  constexpr uint32_t S0 = 3, Ctrl = 4, S2 = 5, Flags = 6, Res = 7, MxTmp = 8, UnmTmp = 9, PendTmp = 10, FaultTmp = 11, EffRC = 12;
  const IR::OpSize ElemSize = IsF32 ? IR::OpSize::i32Bit : IR::OpSize::i64Bit;
  const uint32_t LaneCount = IsF32 ? 4 : 2;
  const uint64_t QuietMask = IsF32 ? UINT64_C(0x00400000) : UINT64_C(0x0008000000000000);
  const uint64_t SignMask = IsF32 ? UINT64_C(0x80000000) : UINT64_C(0x8000000000000000);
  const uint64_t ExpMask = IsF32 ? UINT64_C(0x7f800000) : UINT64_C(0x7ff0000000000000);
  const uint64_t FracMask = IsF32 ? UINT64_C(0x007fffff) : UINT64_C(0x000fffffffffffff);

  // Load MXCSR.RC (bits 0..1) and DAZ (bit 2) into Ctrl.
  Fn.LocalGet(State);
  Require(Fn.I64Load32U(FloatRoundOps::MXCSROffset, 2), "Wasm64 VFRound helper load MXCSR");
  Fn.LocalTee(S0);
  Fn.I64Const(13);
  Fn.I64ShrU();
  Fn.I64Const(3);
  Fn.I64And();
  Fn.LocalGet(S0);
  Fn.I64Const(4);
  Fn.I64ShrU();
  Fn.I64Const(FloatRoundOps::DAZControl);
  Fn.I64And();
  Fn.I64Or();
  Fn.LocalSet(Ctrl);

  Fn.I64Const(0);
  Fn.LocalSet(Flags);

  // Effective RC: if (Mode & 7) == 4 (Host), use MXCSR.RC; else use Mode & 7.
  Fn.LocalGet(Mode);
  Fn.I32Const(7);
  Fn.I32And();
  Fn.LocalTee(EffRC);
  Fn.I32Const(static_cast<int32_t>(IR::RoundMode::Host));
  Fn.I32Eq();
  Fn.If();
  Fn.LocalGet(Ctrl);
  Fn.I64Const(3);
  Fn.I64And();
  Fn.I32WrapI64();
  Fn.LocalSet(EffRC);
  Fn.End();

  Fn.LocalGet(VecA);
  for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
    Fn.LocalGet(VecA);
    if (IsF32) {
      Require(Fn.I32x4ExtractLane(Lane), "Wasm64 VFRound helper extract f32 lane");
      Fn.I64ExtendI32U();
    } else {
      Require(Fn.I64x2ExtractLane(Lane), "Wasm64 VFRound helper extract f64 lane");
    }
    Fn.LocalSet(S0);

    // IsNaN(S0)
    Fn.LocalGet(S0);
    Fn.I64Const(static_cast<int64_t>(ExpMask));
    Fn.I64And();
    Fn.I64Const(static_cast<int64_t>(ExpMask));
    Fn.I64Eq();
    Fn.LocalGet(S0);
    Fn.I64Const(static_cast<int64_t>(FracMask));
    Fn.I64And();
    Fn.I64Eqz();
    Fn.I32Eqz();
    Fn.I32And();
    Fn.If();
    // Preserve NaN sign/payload, quiet sNaNs, and raise IE.
    Fn.LocalGet(S0);
    Fn.I64Const(static_cast<int64_t>(QuietMask));
    Fn.I64And();
    Fn.I64Eqz();
    Fn.If();
    Fn.LocalGet(Flags);
    Fn.I64Const(static_cast<int64_t>(FloatRoundOps::InvalidFlag));
    Fn.I64Or();
    Fn.LocalSet(Flags);
    Fn.End();
    Fn.LocalGet(S0);
    Fn.I64Const(static_cast<int64_t>(QuietMask));
    Fn.I64Or();
    Fn.LocalSet(S2);
    Fn.Else();

    // IsDenormal(S0) && DAZ
    Fn.LocalGet(S0);
    Fn.I64Const(static_cast<int64_t>(ExpMask));
    Fn.I64And();
    Fn.I64Eqz();
    Fn.LocalGet(S0);
    Fn.I64Const(static_cast<int64_t>(FracMask));
    Fn.I64And();
    Fn.I64Eqz();
    Fn.I32Eqz();
    Fn.I32And();
    Fn.LocalGet(Ctrl);
    Fn.I64Const(FloatRoundOps::DAZControl);
    Fn.I64And();
    Fn.I64Eqz();
    Fn.I32Eqz();
    Fn.I32And();
    Fn.If();
    Fn.LocalGet(S0);
    Fn.I64Const(static_cast<int64_t>(SignMask));
    Fn.I64And();
    Fn.LocalSet(S2);
    Fn.Else();

    // Round according to EffRC (default RC=3 truncate, overridden by 0..2).
    auto EmitOneMode = [&](IR::RoundMode R) {
      Fn.LocalGet(S0);
      if (IsF32) {
        Fn.I32WrapI64();
        Fn.F32ReinterpretI32();
        FloatRoundOps::EmitF32Round(Fn, R);
        Fn.I32ReinterpretF32();
        Fn.I64ExtendI32U();
      } else {
        Fn.F64ReinterpretI64();
        FloatRoundOps::EmitF64Round(Fn, R);
        Fn.I64ReinterpretF64();
      }
      Fn.LocalSet(S2);
    };
    EmitOneMode(IR::RoundMode::TowardsZero);
    for (uint32_t M = 0; M < 3; ++M) {
      Fn.LocalGet(EffRC);
      Fn.I32Const(static_cast<int32_t>(M));
      Fn.I32Eq();
      Fn.If();
      EmitOneMode(static_cast<IR::RoundMode>(M));
      Fn.End();
    }

    // Raise PE if !SuppressPrecision && (S0 != S2).
    Fn.LocalGet(Mode);
    Fn.I32Const(8);
    Fn.I32And();
    Fn.I32Eqz();
    Fn.LocalGet(S0);
    Fn.LocalGet(S2);
    Fn.I64Ne();
    Fn.I32And();
    Fn.If();
    Fn.LocalGet(Flags);
    Fn.I64Const(static_cast<int64_t>(FloatRoundOps::PrecisionFlag));
    Fn.I64Or();
    Fn.LocalSet(Flags);
    Fn.End();

    Fn.End();
    Fn.End();

    Fn.LocalGet(S2);
    if (IsF32) {
      Fn.I32WrapI64();
      Require(Fn.I32x4ReplaceLane(Lane), "Wasm64 VFRound helper replace f32 lane");
    } else {
      Require(Fn.I64x2ReplaceLane(Lane), "Wasm64 VFRound helper replace f64 lane");
    }
  }
  Fn.LocalSet(Res);

  // Match EmitSSEConversionStatusAndExceptionIf: unmasked IE/DE discards result flags (PE).
  constexpr uint32_t OperandFlags = (1U << 0) | (1U << 1);
  Fn.LocalGet(State);
  Require(Fn.I64Load32U(FloatRoundOps::MXCSROffset, 2), "Wasm64 VFRound helper reload MXCSR");
  Fn.LocalTee(S0);
  Fn.I64Const(7);
  Fn.I64ShrU();
  Fn.I64Const(-1);
  Fn.I64Xor();
  Fn.I64Const(63);
  Fn.I64And();
  Fn.LocalGet(Flags);
  Fn.I64And();
  Fn.I64Const(OperandFlags);
  Fn.I64And();
  Fn.I64Eqz();
  Fn.I32Eqz();
  Fn.If();
  Fn.LocalGet(Flags);
  Fn.I64Const(OperandFlags);
  Fn.I64And();
  Fn.LocalSet(Flags);
  Fn.End();

  Fn.LocalGet(State);
  Fn.LocalGet(S0);
  Fn.LocalGet(Flags);
  Fn.I64Or();
  Require(Fn.I64Store32(FloatRoundOps::MXCSROffset, 2), "Wasm64 VFRound helper store MXCSR");
  EmitSSECheckAndStoreFault(Fn, State, Flags, MxTmp, UnmTmp, PendTmp, FaultTmp, true);

  (void)ElemSize;
  Fn.LocalGet(Res);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}

} // namespace FEXCore::CPU::Wasm64
