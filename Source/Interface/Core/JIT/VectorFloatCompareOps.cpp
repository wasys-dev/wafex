// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "SSEExceptionOps.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
enum class FloatCompareKind {
  Equal,
  NotEqual,
  LessThan,
  GreaterThan,
  LessThanOrEqual,
  Ordered,
  Unordered,
};

constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
constexpr uint64_t InvalidFlag = UINT64_C(1) << 0;
constexpr uint64_t DenormalFlag = UINT64_C(1) << 1;
constexpr uint32_t MXCSRDAZBit = 6;

bool IsDeadVectorFloatCompareResult(IR::Ref CodeNode, const char *Operation) {
  const IR::PhysicalRegister Destination{CodeNode};
  if (!Destination.IsInvalid()) {
    return false;
  }
  Require(CodeNode->GetUses() == 0,
          "Wasm64 {} has an unallocated live result", Operation);
  return true;
}

uint32_t VectorFloatCompareDestinationLocal(IR::Ref CodeNode) {
  const IR::PhysicalRegister Destination{CodeNode};
  Require(!Destination.IsInvalid(),
          "Wasm64 packed float comparison has an invalid destination register");
  Require(Destination.AsRegClass() == IR::RegClass::FPR ||
              Destination.AsRegClass() == IR::RegClass::FPRFixed,
          "Wasm64 packed float comparison result must use an allocated or "
          "fixed FPR local");
  return LocalForRegister(Destination);
}

uint32_t VectorFloatCompareElementBytes(IR::OpSize ElementSize,
                                        const char *Operation) {
  const uint32_t Bytes = static_cast<uint8_t>(ElementSize);
  Require(Bytes == sizeof(float) || Bytes == sizeof(double),
          "Wasm64 {} supports only f32/f64 lanes (got {} bytes)", Operation,
          Bytes);
  return Bytes;
}

void EmitVectorLaneBits(LoweringContext &Context, IR::OrderedNodeWrapper Vector,
                        uint32_t Lane, bool IsF32, uint32_t DestinationLocal) {
  auto &Function = Context.Function;
  EmitVectorValue(Function, Context.IR, Vector, Context.GuestEntry);
  if (IsF32) {
    Require(Function.I32x4ExtractLane(static_cast<uint8_t>(Lane)),
            "Wasm64 could not extract packed f32 compare lane {}", Lane);
    Function.I64ExtendI32U();
  } else {
    Require(Function.I64x2ExtractLane(static_cast<uint8_t>(Lane)),
            "Wasm64 could not extract packed f64 compare lane {}", Lane);
  }
  Function.LocalSet(DestinationLocal);
}

void EmitActiveLaneBits(LoweringContext &Context, IR::OrderedNodeWrapper Vector,
                        IR::OpSize RegisterSize, uint32_t Lane, bool IsF32,
                        uint32_t DestinationLocal, const char *Operation) {
  if (RegisterSize == IR::OpSize::i128Bit) {
    EmitVectorLaneBits(Context, Vector, Lane, IsF32, DestinationLocal);
    return;
  }

  Require(RegisterSize == IR::OpSize::i32Bit ||
              RegisterSize == IR::OpSize::i64Bit,
          "Wasm64 {} supports only 32/64/128-bit register widths (got {} bits)",
          Operation, static_cast<uint8_t>(RegisterSize) * 8);
  Require(!Vector.IsInvalid(), "Wasm64 {} received an invalid FPR operand",
          Operation);
  if (!Vector.IsImmediate()) {
    const auto SourceSize = Context.IR.GetOp<IR::IROp_Header>(Vector)->Size;
    Require(static_cast<uint8_t>(SourceSize) >=
                static_cast<uint8_t>(RegisterSize),
            "Wasm64 {} FPR source is narrower than its active width (source={} bits, active={} bits)",
            Operation, static_cast<uint8_t>(SourceSize) * 8,
            static_cast<uint8_t>(RegisterSize) * 8);
  }

  auto &Function = Context.Function;
  EmitFPRValue(Function, Context.IR, Vector);
  if (IsF32) {
    Require(Function.I32x4ExtractLane(static_cast<uint8_t>(Lane)),
            "Wasm64 {} could not extract active f32 lane {}", Operation, Lane);
    Function.I64ExtendI32U();
  } else {
    Require(Function.I64x2ExtractLane(static_cast<uint8_t>(Lane)),
            "Wasm64 {} could not extract active f64 lane {}", Operation, Lane);
  }
  Function.LocalSet(DestinationLocal);
}

void EmitIsSubnormal(CodeEmitter::FunctionEmitter &Function, uint32_t BitsLocal,
                     bool IsF32) {
  const uint64_t ExponentMask = IsF32 ? UINT64_C(0x7f800000) : UINT64_C(0x7ff0000000000000);
  const uint64_t FractionMask = IsF32 ? UINT64_C(0x007fffff) : UINT64_C(0x000fffffffffffff);
  Function.LocalGet(BitsLocal);
  Function.I64Const(static_cast<int64_t>(ExponentMask));
  Function.I64And();
  Function.I64Eqz();
  Function.LocalGet(BitsLocal);
  Function.I64Const(static_cast<int64_t>(FractionMask));
  Function.I64And();
  Function.I64Eqz();
  Function.I32Eqz();
  Function.I32And();
}

void EmitIsNaN(CodeEmitter::FunctionEmitter &Function, uint32_t BitsLocal,
               bool IsF32) {
  const uint64_t ExponentMask = IsF32 ? UINT64_C(0x7f800000) : UINT64_C(0x7ff0000000000000);
  const uint64_t FractionMask = IsF32 ? UINT64_C(0x007fffff) : UINT64_C(0x000fffffffffffff);
  Function.LocalGet(BitsLocal);
  Function.I64Const(static_cast<int64_t>(ExponentMask));
  Function.I64And();
  Function.I64Const(static_cast<int64_t>(ExponentMask));
  Function.I64Eq();
  Function.LocalGet(BitsLocal);
  Function.I64Const(static_cast<int64_t>(FractionMask));
  Function.I64And();
  Function.I64Eqz();
  Function.I32Eqz();
  Function.I32And();
}

void EmitIsSignalingNaN(CodeEmitter::FunctionEmitter &Function,
                        uint32_t BitsLocal, bool IsF32) {
  const uint64_t QuietBit = IsF32 ? UINT64_C(0x00400000) : UINT64_C(0x0008000000000000);
  EmitIsNaN(Function, BitsLocal, IsF32);
  Function.LocalGet(BitsLocal);
  Function.I64Const(static_cast<int64_t>(QuietBit));
  Function.I64And();
  Function.I64Eqz();
  Function.I32And();
}

void EmitSetFlagIf(CodeEmitter::FunctionEmitter &Function, uint64_t Flag,
                   uint32_t FlagsLocal = WasmArithmeticResultLocal) {
  Function.If();
  Function.LocalGet(FlagsLocal);
  Function.I64Const(static_cast<int64_t>(Flag));
  Function.I64Or();
  Function.LocalSet(FlagsLocal);
  Function.End();
}

void EmitCompareExceptionFlags(LoweringContext &Context,
                               IR::OrderedNodeWrapper Vector1,
                               IR::OrderedNodeWrapper Vector2,
                               IR::OpSize RegisterSize, uint32_t Lane,
                               bool IsF32, bool Signaling,
                               const char *Operation) {
  auto &Function = Context.Function;
  EmitActiveLaneBits(Context, Vector1, RegisterSize, Lane, IsF32,
                     WasmScratchLocal0, Operation);
  EmitActiveLaneBits(Context, Vector2, RegisterSize, Lane, IsF32,
                     WasmScratchLocal1, Operation);

  // A NaN operand suppresses DE for SSE comparisons. DAZ also suppresses DE
  // and normalizes subnormal operands to signed zero for the predicate.
  EmitIsSubnormal(Function, WasmScratchLocal0, IsF32);
  EmitIsSubnormal(Function, WasmScratchLocal1, IsF32);
  Function.I32Or();
  Function.LocalGet(WasmForeignGenerationLocal);
  Function.I64Eqz();
  Function.I32And();
  EmitIsNaN(Function, WasmScratchLocal0, IsF32);
  Function.I32Eqz();
  Function.I32And();
  EmitIsNaN(Function, WasmScratchLocal1, IsF32);
  Function.I32Eqz();
  Function.I32And();
  EmitSetFlagIf(Function, DenormalFlag);

  if (Signaling) {
    EmitIsNaN(Function, WasmScratchLocal0, IsF32);
    EmitIsNaN(Function, WasmScratchLocal1, IsF32);
  } else {
    EmitIsSignalingNaN(Function, WasmScratchLocal0, IsF32);
    EmitIsSignalingNaN(Function, WasmScratchLocal1, IsF32);
  }
  Function.I32Or();
  EmitSetFlagIf(Function, InvalidFlag);
}

void EmitApplyDAZ(CodeEmitter::FunctionEmitter &Function, uint32_t BitsLocal,
                  bool IsF32, uint32_t DazLocal = WasmForeignGenerationLocal) {
  const uint64_t SignMask = IsF32 ? UINT64_C(0x80000000) : UINT64_C(0x8000000000000000);
  EmitIsSubnormal(Function, BitsLocal, IsF32);
  Function.LocalGet(DazLocal);
  Function.I64Eqz();
  Function.I32Eqz();
  Function.I32And();
  Function.If();
  Function.LocalGet(BitsLocal);
  Function.I64Const(static_cast<int64_t>(SignMask));
  Function.I64And();
  Function.LocalSet(BitsLocal);
  Function.End();
}

void EmitScalarFloatValue(CodeEmitter::FunctionEmitter &Function,
                          uint32_t BitsLocal, bool IsF32) {
  Function.LocalGet(BitsLocal);
  if (IsF32) {
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
  } else {
    Function.F64ReinterpretI64();
  }
}

void EmitScalarPredicate(CodeEmitter::FunctionEmitter &Function,
                         FloatCompareKind Kind, bool IsF32,
                         uint32_t S0Local = WasmScratchLocal0,
                         uint32_t S1Local = WasmScratchLocal1) {
  if (Kind == FloatCompareKind::Ordered || Kind == FloatCompareKind::Unordered) {
    EmitScalarFloatValue(Function, S0Local, IsF32);
    EmitScalarFloatValue(Function, S0Local, IsF32);
    if (IsF32) Function.F32Eq();
    else Function.F64Eq();
    EmitScalarFloatValue(Function, S1Local, IsF32);
    EmitScalarFloatValue(Function, S1Local, IsF32);
    if (IsF32) Function.F32Eq();
    else Function.F64Eq();
    Function.I32And();
    if (Kind == FloatCompareKind::Unordered) Function.I32Eqz();
    return;
  }

  EmitScalarFloatValue(Function, S0Local, IsF32);
  EmitScalarFloatValue(Function, S1Local, IsF32);
  switch (Kind) {
  case FloatCompareKind::Equal:
    if (IsF32) Function.F32Eq();
    else Function.F64Eq();
    return;
  case FloatCompareKind::NotEqual:
    if (IsF32) Function.F32Ne();
    else Function.F64Ne();
    return;
  case FloatCompareKind::LessThan:
    if (IsF32) Function.F32Lt();
    else Function.F64Lt();
    return;
  case FloatCompareKind::GreaterThan:
    if (IsF32) Function.F32Gt();
    else Function.F64Gt();
    return;
  case FloatCompareKind::LessThanOrEqual:
    if (IsF32) Function.F32Le();
    else Function.F64Le();
    return;
  case FloatCompareKind::Ordered:
  case FloatCompareKind::Unordered: break;
  }
  Require(false, "Wasm64 packed float compare reached an invalid scalar predicate");
}

void EmitLaneCompareResult(LoweringContext &Context, IR::Ref CodeNode,
                           IR::OrderedNodeWrapper Vector1,
                           IR::OrderedNodeWrapper Vector2,
                           IR::OpSize RegisterSize, FloatCompareKind Kind,
                           uint32_t LaneCount, bool IsF32, bool ApplyDAZ,
                           const char *Operation) {
  auto &Function = Context.Function;
  Function.V128Const({});
  for (uint32_t Lane = 0; Lane < LaneCount; ++Lane) {
    EmitActiveLaneBits(Context, Vector1, RegisterSize, Lane, IsF32,
                       WasmScratchLocal0, Operation);
    EmitActiveLaneBits(Context, Vector2, RegisterSize, Lane, IsF32,
                       WasmScratchLocal1, Operation);
    if (ApplyDAZ) {
      EmitApplyDAZ(Function, WasmScratchLocal0, IsF32);
      EmitApplyDAZ(Function, WasmScratchLocal1, IsF32);
    }

    if (IsF32) Function.I32Const(0);
    else Function.I64Const(0);
    EmitScalarPredicate(Function, Kind, IsF32);
    if (IsF32) {
      Function.I32Sub();
      Require(Function.I32x4ReplaceLane(static_cast<uint8_t>(Lane)),
              "Wasm64 {} could not replace result lane {}", Operation, Lane);
    } else {
      Function.I64ExtendI32U();
      Function.I64Sub();
      Require(Function.I64x2ReplaceLane(static_cast<uint8_t>(Lane)),
              "Wasm64 {} could not replace result lane {}", Operation, Lane);
    }
  }
  Function.LocalSet(VectorFloatCompareDestinationLocal(CodeNode));
}

  // Z3-w332: Push v128 lane mask where lane != 0 iff lane is subnormal or NaN
  // (IE/DE or DAZ-affected). Uses WasmMemoryVectorLocal only.
  void EmitSpecialLaneMask(CodeEmitter::FunctionEmitter& Function, uint32_t VecLocal, bool IsF32) {
    Function.LocalGet(VecLocal);
    if (IsF32) {
      Function.I32Const(INT32_C(0x7fffffff));
      Function.I32x4Splat();
      Function.V128And();
      Function.LocalTee(WasmMemoryVectorLocal);
      Function.I32Const(0);
      Function.I32x4Splat();
      Function.I32x4GtS();
      Function.I32Const(INT32_C(0x00800000));
      Function.I32x4Splat();
      Function.LocalGet(WasmMemoryVectorLocal);
      Function.I32x4GtS();
      Function.V128And();
      Function.LocalGet(WasmMemoryVectorLocal);
      Function.I32Const(INT32_C(0x7f800000));
      Function.I32x4Splat();
      Function.I32x4GtS();
      Function.V128Or();
    } else {
      Function.I64Const(INT64_C(0x7fffffffffffffff));
      Function.I64x2Splat();
      Function.V128And();
      Function.LocalTee(WasmMemoryVectorLocal);
      Function.I64Const(0);
      Function.I64x2Splat();
      Function.I64x2GtS();
      Function.I64Const(INT64_C(0x0010000000000000));
      Function.I64x2Splat();
      Function.LocalGet(WasmMemoryVectorLocal);
      Function.I64x2GtS();
      Function.V128And();
      Function.LocalGet(WasmMemoryVectorLocal);
      Function.I64Const(INT64_C(0x7ff0000000000000));
      Function.I64x2Splat();
      Function.I64x2GtS();
      Function.V128Or();
    }
  }

  void EmitNoSpecialLanesInPair(CodeEmitter::FunctionEmitter& Function, uint32_t Vec1Local, uint32_t Vec2Local, bool IsF32) {
    EmitSpecialLaneMask(Function, Vec1Local, IsF32);
    EmitSpecialLaneMask(Function, Vec2Local, IsF32);
    Function.V128Or();
    Function.LocalTee(WasmMemoryVectorLocal);
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract low special-lane mask");
    Function.LocalGet(WasmMemoryVectorLocal);
    Require(Function.I64x2ExtractLane(1), "Wasm64 could not extract high special-lane mask");
    Function.I64Or();
    Function.I64Eqz();
  }

void EmitSSEVectorFloatComparison(LoweringContext &Context, IR::Ref CodeNode,
                                  IR::OrderedNodeWrapper Vector1,
                                  IR::OrderedNodeWrapper Vector2,
                                  IR::OpSize RegisterSize, FloatCompareKind Kind,
                                  uint32_t ElementBytes,
                                  bool Signaling, const char *Operation) {
  auto &Function = Context.Function;
  const bool IsF32 = ElementBytes == sizeof(float);
  const uint32_t RegisterBytes = static_cast<uint8_t>(RegisterSize);
  Require(RegisterBytes == sizeof(uint32_t) ||
              RegisterBytes == sizeof(uint64_t) || RegisterBytes == 16,
          "Wasm64 {} supports only 32/64/128-bit register widths (got {} bytes)",
          Operation, RegisterBytes);
  Require((RegisterBytes % ElementBytes) == 0,
          "Wasm64 {} register width {} is not an integral number of {}-byte lanes",
          Operation, RegisterBytes, ElementBytes);
  const uint32_t LaneCount = RegisterBytes / ElementBytes;

  if (RegisterSize == IR::OpSize::i128Bit) {
    // Z3-w332: Snapshot inputs and guard 0x1F80/0x9FC0 fast paths against
    // subnormal/NaN lanes so sticky MXCSR IE/DE match hardware.
    EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
    Function.LocalSet(WasmSystemVectorLocal);
    EmitVectorValue(Function, Context.IR, Vector2, Context.GuestEntry);
    Function.LocalSet(WasmSecondaryVectorLocal);

    if (Context.HasHoistedDefaultMxcsr) {
      Function.LocalGet(WasmDefaultMxcsrLocal);
      Function.I32WrapI64();
      Function.I32Const(1);
      Function.I32Eq();
    } else {
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 {} could not load MXCSR for fast-path", Operation);
      Function.I64Const(0xFFC0);
      Function.I64And();
      Function.I64Const(0x1F80);
      Function.I64Eq();
    }
    EmitNoSpecialLanesInPair(Function, WasmSystemVectorLocal, WasmSecondaryVectorLocal, IsF32);
    Function.I32And();
    Function.IfLikely();
    if (!IsDeadVectorFloatCompareResult(CodeNode, Operation)) {
      if (Kind == FloatCompareKind::Ordered || Kind == FloatCompareKind::Unordered) {
        EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
        Function.LocalSet(WasmSystemVectorLocal);
        EmitVectorValue(Function, Context.IR, Vector2, Context.GuestEntry);
        Function.LocalSet(WasmSecondaryVectorLocal);
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmSystemVectorLocal);
        if (IsF32) {
          if (Kind == FloatCompareKind::Ordered) Function.F32x4Eq(); else Function.F32x4Ne();
        } else {
          if (Kind == FloatCompareKind::Ordered) Function.F64x2Eq(); else Function.F64x2Ne();
        }
        Function.LocalGet(WasmSecondaryVectorLocal);
        Function.LocalGet(WasmSecondaryVectorLocal);
        if (IsF32) {
          if (Kind == FloatCompareKind::Ordered) Function.F32x4Eq(); else Function.F32x4Ne();
        } else {
          if (Kind == FloatCompareKind::Ordered) Function.F64x2Eq(); else Function.F64x2Ne();
        }
        if (Kind == FloatCompareKind::Ordered) Function.V128And(); else Function.V128Or();
      } else {
        EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
        EmitVectorValue(Function, Context.IR, Vector2, Context.GuestEntry);
        switch (Kind) {
        case FloatCompareKind::Equal:
          if (IsF32) Function.F32x4Eq(); else Function.F64x2Eq();
          break;
        case FloatCompareKind::NotEqual:
          if (IsF32) Function.F32x4Ne(); else Function.F64x2Ne();
          break;
        case FloatCompareKind::LessThan:
          if (IsF32) Function.F32x4Lt(); else Function.F64x2Lt();
          break;
        case FloatCompareKind::GreaterThan:
          if (IsF32) Function.F32x4Gt(); else Function.F64x2Gt();
          break;
        case FloatCompareKind::LessThanOrEqual:
          if (IsF32) Function.F32x4Le(); else Function.F64x2Le();
          break;
        default: break;
        }
      }
      Function.LocalSet(VectorFloatCompareDestinationLocal(CodeNode));
    }
    Function.Else();
    // x86 cmpps/cmppd under MXCSR=0x9FC0 apply DAZ to inputs ONLY (output is an integer mask).
    EmitCheckFtzDazMXCSR(Context);
    EmitNoSpecialLanesInPair(Function, WasmSystemVectorLocal, WasmSecondaryVectorLocal, IsF32);
    Function.I32And();
    Function.IfLikely();
    if (!IsDeadVectorFloatCompareResult(CodeNode, Operation)) {
      EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
      Function.LocalSet(WasmSystemVectorLocal);
      EmitVectorValue(Function, Context.IR, Vector2, Context.GuestEntry);
      Function.LocalSet(WasmSecondaryVectorLocal);
      // H3-w287: Read-only input-flush elision using H3-w274 FlushedF32XmmMask.
      auto IsFlushedF32Op = [&](IR::OrderedNodeWrapper W) noexcept -> bool {
        if (!IsF32 || W.IsInvalid()) return false;
        const IR::PhysicalRegister Reg = W.IsImmediate() ? IR::PhysicalRegister {W} : IR::PhysicalRegister {Context.IR.GetNode(W)};
        const auto Bit = LoweringContext::FlushedF32XmmBit(Reg);
        return Bit.has_value() && (Context.FlushedF32XmmMask & (UINT64_C(1) << *Bit)) != 0;
      };
      // H3-w307: Deduplicate FTZ input flush & self Ordered/Unordered check (cmpordps/cmpunordps x, x).
      const bool SameVec = IsSameOperand(Vector1, Vector2);
      if (!IsFlushedF32Op(Vector1)) {
        EmitFlushSubnormals(Context, WasmSystemVectorLocal, IsF32);
        Function.LocalSet(WasmSystemVectorLocal);
        if (SameVec) {
          Function.LocalGet(WasmSystemVectorLocal);
          Function.LocalSet(WasmSecondaryVectorLocal);
        }
      }
      if (!SameVec && !IsFlushedF32Op(Vector2)) {
        EmitFlushSubnormals(Context, WasmSecondaryVectorLocal, IsF32);
        Function.LocalSet(WasmSecondaryVectorLocal);
      }
      if (Kind == FloatCompareKind::Ordered || Kind == FloatCompareKind::Unordered) {
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmSystemVectorLocal);
        if (IsF32) {
          if (Kind == FloatCompareKind::Ordered) Function.F32x4Eq(); else Function.F32x4Ne();
        } else {
          if (Kind == FloatCompareKind::Ordered) Function.F64x2Eq(); else Function.F64x2Ne();
        }
        if (!SameVec) {
          Function.LocalGet(WasmSecondaryVectorLocal);
          Function.LocalGet(WasmSecondaryVectorLocal);
          if (IsF32) {
            if (Kind == FloatCompareKind::Ordered) Function.F32x4Eq(); else Function.F32x4Ne();
          } else {
            if (Kind == FloatCompareKind::Ordered) Function.F64x2Eq(); else Function.F64x2Ne();
          }
          if (Kind == FloatCompareKind::Ordered) Function.V128And(); else Function.V128Or();
        }
      } else {
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmSecondaryVectorLocal);
        switch (Kind) {
        case FloatCompareKind::Equal:
          if (IsF32) Function.F32x4Eq(); else Function.F64x2Eq();
          break;
        case FloatCompareKind::NotEqual:
          if (IsF32) Function.F32x4Ne(); else Function.F64x2Ne();
          break;
        case FloatCompareKind::LessThan:
          if (IsF32) Function.F32x4Lt(); else Function.F64x2Lt();
          break;
        case FloatCompareKind::GreaterThan:
          if (IsF32) Function.F32x4Gt(); else Function.F64x2Gt();
          break;
        case FloatCompareKind::LessThanOrEqual:
          if (IsF32) Function.F32x4Le(); else Function.F64x2Le();
          break;
        default: break;
        }
      }
      Function.LocalSet(VectorFloatCompareDestinationLocal(CodeNode));
    }
    Function.Else();
    if (Context.FastMem != nullptr) {
      EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
      Function.LocalSet(WasmSystemVectorLocal);
      EmitVectorValue(Function, Context.IR, Vector2, Context.GuestEntry);
      Function.LocalSet(WasmSecondaryVectorLocal);
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalGet(WasmSecondaryVectorLocal);
      Function.I32Const(static_cast<int32_t>(Kind) | (Signaling ? 8 : 0));
      Context.FastMem->EmitCall(Function,
                                IsF32 ? WasmFastMemKind::VectorFloatCompareF32Slow
                                      : WasmFastMemKind::VectorFloatCompareF64Slow,
                                0u);
      if (IsDeadVectorFloatCompareResult(CodeNode, Operation)) {
        Function.Drop();
      } else {
        Function.LocalSet(WasmSystemVectorLocal);
      }
      EmitSSEStoredFaultExitIf(Context);
      if (!IsDeadVectorFloatCompareResult(CodeNode, Operation)) {
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalSet(VectorFloatCompareDestinationLocal(CodeNode));
      }
      Function.End();
      Function.End();
      return;
    }
  }

  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load32U(MXCSROffset, 2),
          "Wasm64 {} could not load MXCSR DAZ control", Operation);
  Function.I64Const(MXCSRDAZBit);
  Function.I64ShrU();
  Function.I64Const(1);
  Function.I64And();
  Function.LocalSet(WasmForeignGenerationLocal);
  Function.I64Const(0);
  Function.LocalSet(WasmArithmeticResultLocal);

  // Collect all lane exceptions first. No guest vector register is changed
  // until after the status has been published and any #XM delivered.
  for (uint32_t Lane = 0; Lane < LaneCount; ++Lane) {
    EmitCompareExceptionFlags(Context, Vector1, Vector2, RegisterSize, Lane,
                              IsF32, Signaling, Operation);
  }
  Function.LocalGet(WasmStateParameter);
  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load32U(MXCSROffset, 2),
          "Wasm64 {} could not reload MXCSR", Operation);
  Function.LocalGet(WasmArithmeticResultLocal);
  Function.I64Or();
  Require(Function.I64Store32(MXCSROffset, 2),
          "Wasm64 {} could not publish MXCSR exception flags", Operation);
  EmitSSEArithmeticExceptionIf(Context, WasmArithmeticResultLocal);

  if (!IsDeadVectorFloatCompareResult(CodeNode, Operation)) {
    // Compute each result lane from DAZ-normalized raw operands only after the
    // exception guard, keeping the destination unchanged on an unmasked exception.
    EmitLaneCompareResult(Context, CodeNode, Vector1, Vector2, RegisterSize, Kind,
                          LaneCount, IsF32, true, Operation);
  }
  if (RegisterSize == IR::OpSize::i128Bit) {
    Function.End();
    Function.End();
  }
}

void EmitFloatCompareInstruction(CodeEmitter::FunctionEmitter &Function,
                                 uint32_t ElementBytes, FloatCompareKind Kind,
                                 const char *Operation) {
  switch (ElementBytes) {
  case sizeof(float):
    switch (Kind) {
    case FloatCompareKind::Equal:
      Function.F32x4Eq();
      return;
    case FloatCompareKind::NotEqual:
      Function.F32x4Ne();
      return;
    case FloatCompareKind::LessThan:
      Function.F32x4Lt();
      return;
    case FloatCompareKind::GreaterThan:
      Function.F32x4Gt();
      return;
    case FloatCompareKind::LessThanOrEqual:
      Function.F32x4Le();
      return;
    case FloatCompareKind::Ordered:
    case FloatCompareKind::Unordered:
      break;
    }
    break;
  case sizeof(double):
    switch (Kind) {
    case FloatCompareKind::Equal:
      Function.F64x2Eq();
      return;
    case FloatCompareKind::NotEqual:
      Function.F64x2Ne();
      return;
    case FloatCompareKind::LessThan:
      Function.F64x2Lt();
      return;
    case FloatCompareKind::GreaterThan:
      Function.F64x2Gt();
      return;
    case FloatCompareKind::LessThanOrEqual:
      Function.F64x2Le();
      return;
    case FloatCompareKind::Ordered:
    case FloatCompareKind::Unordered:
      break;
    }
    break;
  }

  Require(false,
          "Wasm64 {} does not have a direct floating comparison opcode for "
          "this predicate",
          Operation);
}

template <typename OpType>
void EmitVectorFloatComparison(LoweringContext &Context, IR::Ref CodeNode,
                               const IR::IROp_Header *IROp,
                               FloatCompareKind Kind, const char *Operation) {
  const uint32_t RegisterBytes = static_cast<uint8_t>(IROp->Size);
  Require(RegisterBytes == sizeof(uint32_t) ||
              RegisterBytes == sizeof(uint64_t) || RegisterBytes == 16,
          "Wasm64 {} supports only 32/64/128-bit register widths (got {} bits)",
          Operation, RegisterBytes * 8);
  const uint32_t ElementBytes =
      VectorFloatCompareElementBytes(IROp->ElementSize, Operation);
  Require((RegisterBytes % ElementBytes) == 0,
          "Wasm64 {} register width {} is not an integral number of {}-byte lanes",
          Operation, RegisterBytes, ElementBytes);
  const auto *Op = Context.IR.GetOp<OpType>(CodeNode);

  if (Op->SSEInstruction && !(Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath)) {
    EmitSSEVectorFloatComparison(Context, CodeNode, Op->Vector1, Op->Vector2,
                                 IROp->Size, Kind, ElementBytes, Op->Signaling,
                                 Operation);
    return;
  }

  if (IsDeadVectorFloatCompareResult(CodeNode, Operation)) {
    return;
  }

  if (IROp->Size != IR::OpSize::i128Bit) {
    const bool IsF32 = ElementBytes == sizeof(float);
    const uint32_t LaneCount = RegisterBytes / ElementBytes;
    // The FPR locals are v128, but only lanes within RegisterSize are active.
    EmitLaneCompareResult(Context, CodeNode, Op->Vector1, Op->Vector2,
                          IROp->Size, Kind, LaneCount, IsF32, false, Operation);
    return;
  }

  if (Kind == FloatCompareKind::Ordered ||
      Kind == FloatCompareKind::Unordered) {
    // A floating-point self-equality is false only for NaN. ANDing the two
    // masks gives ordered lanes; inversion gives unordered lanes.
    EmitVectorValue(Context.Function, Context.IR, Op->Vector1,
                    Context.GuestEntry);
    EmitVectorValue(Context.Function, Context.IR, Op->Vector1,
                    Context.GuestEntry);
    EmitFloatCompareInstruction(Context.Function, ElementBytes,
                                FloatCompareKind::Equal, Operation);

    EmitVectorValue(Context.Function, Context.IR, Op->Vector2,
                    Context.GuestEntry);
    EmitVectorValue(Context.Function, Context.IR, Op->Vector2,
                    Context.GuestEntry);
    EmitFloatCompareInstruction(Context.Function, ElementBytes,
                                FloatCompareKind::Equal, Operation);
    Context.Function.V128And();
    if (Kind == FloatCompareKind::Unordered) {
      Context.Function.V128Not();
    }
  } else {
    // Read both operands before writing the result so source/destination
    // aliases in post-RA FPR and FPRFixed assignments are safe.
    EmitVectorValue(Context.Function, Context.IR, Op->Vector1,
                    Context.GuestEntry);
    EmitVectorValue(Context.Function, Context.IR, Op->Vector2,
                    Context.GuestEntry);
    EmitFloatCompareInstruction(Context.Function, ElementBytes, Kind,
                                Operation);
  }

  // Wasm's SIMD comparisons produce the required all-ones/all-zero lane
  // masks. This lowers result bits only; it does not model guest MXCSR flags.
  Context.Function.LocalSet(VectorFloatCompareDestinationLocal(CodeNode));
}
} // namespace

void EmitVectorFloatCompare(LoweringContext &Context, IR::Ref CodeNode,
                            const IR::IROp_Header *IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VFCMPEQ:
    EmitVectorFloatComparison<IR::IROp_VFCMPEQ>(
        Context, CodeNode, IROp, FloatCompareKind::Equal, "VFCMPEQ");
    return;
  case IR::IROps::OP_VFCMPNEQ:
    EmitVectorFloatComparison<IR::IROp_VFCMPNEQ>(
        Context, CodeNode, IROp, FloatCompareKind::NotEqual, "VFCMPNEQ");
    return;
  case IR::IROps::OP_VFCMPLT:
    EmitVectorFloatComparison<IR::IROp_VFCMPLT>(
        Context, CodeNode, IROp, FloatCompareKind::LessThan, "VFCMPLT");
    return;
  case IR::IROps::OP_VFCMPGT:
    EmitVectorFloatComparison<IR::IROp_VFCMPGT>(
        Context, CodeNode, IROp, FloatCompareKind::GreaterThan, "VFCMPGT");
    return;
  case IR::IROps::OP_VFCMPLE:
    EmitVectorFloatComparison<IR::IROp_VFCMPLE>(
        Context, CodeNode, IROp, FloatCompareKind::LessThanOrEqual, "VFCMPLE");
    return;
  case IR::IROps::OP_VFCMPORD:
    EmitVectorFloatComparison<IR::IROp_VFCMPORD>(
        Context, CodeNode, IROp, FloatCompareKind::Ordered, "VFCMPORD");
    return;
  case IR::IROps::OP_VFCMPUNO:
    EmitVectorFloatComparison<IR::IROp_VFCMPUNO>(
        Context, CodeNode, IROp, FloatCompareKind::Unordered, "VFCMPUNO");
    return;
  default:
    EmitUnsupported(IROp);
    return;
  }
}
__attribute__((minsize)) WasmCompiledInternalHelper BuildVectorFloatCompareSlowHelper(bool IsF32, bool UseMem32Table32) {
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::I64, CodeEmitter::ValType::V128, CodeEmitter::ValType::V128, CodeEmitter::ValType::I32};
  Type.Results = {CodeEmitter::ValType::V128};
  CodeEmitter::FunctionEmitter Fn(
    Type.Params,
    {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
     CodeEmitter::ValType::V128, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
     CodeEmitter::ValType::I64},
    UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse : CodeEmitter::FunctionEmitter::LocalLayout::Declared);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I32});
  }
  constexpr uint32_t State = 0, VecA = 1, VecB = 2, Mode = 3;
  constexpr uint32_t Daz = 4, Flags = 5, S0 = 6, S1 = 7, Res = 8, MxTmp = 9, UnmTmp = 10, PendTmp = 11, FaultTmp = 12;
  const uint32_t LaneCount = IsF32 ? 4 : 2;

  auto ExtractLane = [&](uint32_t Vec, uint8_t Lane, uint32_t Dst) {
    Fn.LocalGet(Vec);
    if (IsF32) {
      Require(Fn.I32x4ExtractLane(Lane), "Wasm64 VFCmp helper extract f32 lane");
      Fn.I64ExtendI32U();
    } else {
      Require(Fn.I64x2ExtractLane(Lane), "Wasm64 VFCmp helper extract f64 lane");
    }
    Fn.LocalSet(Dst);
  };

  Fn.LocalGet(State);
  Require(Fn.I64Load32U(MXCSROffset, 2), "Wasm64 VFCmp helper could not load MXCSR");
  Fn.I64Const(MXCSRDAZBit);
  Fn.I64ShrU();
  Fn.I64Const(1);
  Fn.I64And();
  Fn.LocalSet(Daz);
  Fn.I64Const(0);
  Fn.LocalSet(Flags);

  for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
    ExtractLane(VecA, Lane, S0);
    ExtractLane(VecB, Lane, S1);
    EmitIsSubnormal(Fn, S0, IsF32);
    EmitIsSubnormal(Fn, S1, IsF32);
    Fn.I32Or();
    Fn.LocalGet(Daz);
    Fn.I64Eqz();
    Fn.I32And();
    EmitIsNaN(Fn, S0, IsF32);
    Fn.I32Eqz();
    Fn.I32And();
    EmitIsNaN(Fn, S1, IsF32);
    Fn.I32Eqz();
    Fn.I32And();
    EmitSetFlagIf(Fn, DenormalFlag, Flags);

    Fn.LocalGet(Mode);
    Fn.I32Const(8);
    Fn.I32And();
    Fn.If();
    EmitIsNaN(Fn, S0, IsF32);
    EmitIsNaN(Fn, S1, IsF32);
    Fn.I32Or();
    Fn.LocalSet(MxTmp);
    Fn.Else();
    EmitIsSignalingNaN(Fn, S0, IsF32);
    EmitIsSignalingNaN(Fn, S1, IsF32);
    Fn.I32Or();
    Fn.LocalSet(MxTmp);
    Fn.End();
    Fn.LocalGet(MxTmp);
    EmitSetFlagIf(Fn, InvalidFlag, Flags);
  }

  Fn.LocalGet(State);
  Fn.LocalGet(State);
  Require(Fn.I64Load32U(MXCSROffset, 2), "Wasm64 VFCmp helper could not reload MXCSR");
  Fn.LocalGet(Flags);
  Fn.I64Or();
  Require(Fn.I64Store32(MXCSROffset, 2), "Wasm64 VFCmp helper could not store MXCSR");
  EmitSSECheckAndStoreFault(Fn, State, Flags, MxTmp, UnmTmp, PendTmp, FaultTmp, false);

  Fn.V128Const(std::array<uint8_t, 16> {});
  for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
    ExtractLane(VecA, Lane, S0);
    ExtractLane(VecB, Lane, S1);
    EmitApplyDAZ(Fn, S0, IsF32, Daz);
    EmitApplyDAZ(Fn, S1, IsF32, Daz);
    Fn.I32Const(0);
    Fn.LocalSet(MxTmp);
    for (int K = 0; K <= 6; ++K) {
      Fn.LocalGet(Mode);
      Fn.I32Const(7);
      Fn.I32And();
      Fn.I32Const(K);
      Fn.I32Eq();
      Fn.If();
      EmitScalarPredicate(Fn, static_cast<FloatCompareKind>(K), IsF32, S0, S1);
      Fn.LocalSet(MxTmp);
      Fn.End();
    }
    if (IsF32) {
      Fn.I32Const(0);
      Fn.LocalGet(MxTmp);
      Fn.I32Sub();
      Require(Fn.I32x4ReplaceLane(Lane), "Wasm64 VFCmp helper replace f32 lane");
    } else {
      Fn.I64Const(0);
      Fn.LocalGet(MxTmp);
      Fn.I64ExtendI32U();
      Fn.I64Sub();
      Require(Fn.I64x2ReplaceLane(Lane), "Wasm64 VFCmp helper replace f64 lane");
    }
  }
  Fn.LocalSet(Res);
  Fn.LocalGet(Res);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}
} // namespace FEXCore::CPU::Wasm64
