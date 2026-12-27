// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "SSEExceptionOps.h"

#include <FEXCore/Core/CoreState.h>

#include <bit>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
  constexpr uint32_t MXCSRDenormalFlag = 1U << 1;
  constexpr uint32_t MXCSRDAZBit = 6;

  enum class FloatMinMaxKind {
    Min,
    Max,
  };

  void Require128BitVector(IR::OpSize Size, const char* Operation) {
    Require(Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 128-bit vectors", Operation);
  }

  bool IsDeadVectorFloatMinMaxResult(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  uint32_t VectorFloatMinMaxDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(!Destination.IsInvalid(), "Wasm64 packed float min/max has an invalid destination register");
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 packed float "
                                                                                                                 "min/max result must use "
                                                                                                                 "an allocated or fixed "
                                                                                                                 "FPR local");
    return LocalForRegister(Destination);
  }

  uint32_t VectorFloatMinMaxElementBytes(IR::OpSize ElementSize, const char* Operation) {
    const uint32_t Bytes = static_cast<uint8_t>(ElementSize);
    Require(Bytes == sizeof(float) || Bytes == sizeof(double), "Wasm64 {} supports only f32/f64 lanes (got {} bytes)", Operation, Bytes);
    return Bytes;
  }

  uint32_t VectorFloatMinMaxLaneCount(uint32_t ElementBytes) {
    return 16 / ElementBytes;
  }

  void EmitLaneBits(CodeEmitter::FunctionEmitter& Function, uint32_t VectorLocal, uint8_t Lane, uint32_t ElementBytes,
                    uint32_t DestinationLocal, const char* Operation) {
    Function.LocalGet(VectorLocal);
    if (ElementBytes == sizeof(float)) {
      Require(Function.I32x4ExtractLane(Lane), "Wasm64 {} could not extract f32 lane {}", Operation, Lane);
      Function.I64ExtendI32U();
    } else {
      Require(Function.I64x2ExtractLane(Lane), "Wasm64 {} could not extract f64 lane {}", Operation, Lane);
    }
    Function.LocalSet(DestinationLocal);
  }

  void EmitIsDenormal(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, uint32_t ElementBytes) {
    const uint64_t ExponentMask = ElementBytes == sizeof(float) ? 0x7f80'0000ULL : 0x7ff0'0000'0000'0000ULL;
    const uint64_t FractionMask = ElementBytes == sizeof(float) ? 0x007f'ffffULL : 0x000f'ffff'ffff'ffffULL;

    Function.LocalGet(BitsLocal);
    Function.I64Const(std::bit_cast<int64_t>(ExponentMask));
    Function.I64And();
    Function.I64Eqz();
    Function.LocalGet(BitsLocal);
    Function.I64Const(std::bit_cast<int64_t>(FractionMask));
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();
  }

  void EmitIsNaN(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, uint32_t ElementBytes) {
    const uint64_t ExponentMask = ElementBytes == sizeof(float) ? 0x7f80'0000ULL : 0x7ff0'0000'0000'0000ULL;
    const uint64_t FractionMask = ElementBytes == sizeof(float) ? 0x007f'ffffULL : 0x000f'ffff'ffff'ffffULL;

    Function.LocalGet(BitsLocal);
    Function.I64Const(std::bit_cast<int64_t>(ExponentMask));
    Function.I64And();
    Function.I64Const(std::bit_cast<int64_t>(ExponentMask));
    Function.I64Eq();
    Function.LocalGet(BitsLocal);
    Function.I64Const(std::bit_cast<int64_t>(FractionMask));
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();
  }

  void EmitAccumulateLaneMXCSRFlags(CodeEmitter::FunctionEmitter& Function, uint32_t Scalar1Local, uint32_t Scalar2Local,
                                    uint32_t ElementBytes, uint32_t DazLocal = WasmForeignGenerationLocal,
                                    uint32_t FlagsLocal = WasmArithmeticResultLocal) {
    // MINPS/MINPD/MAXPS/MAXPD set IE for any NaN. Accumulate that lane result
    // independently so NaNs in one lane do not suppress DE in another lane.
    EmitIsNaN(Function, Scalar1Local, ElementBytes);
    EmitIsNaN(Function, Scalar2Local, ElementBytes);
    Function.I32Or();
    Function.I64ExtendI32U();
    Function.LocalGet(FlagsLocal);
    Function.I64Or();
    Function.LocalSet(FlagsLocal);

    // A denormal operand raises DE for its lane only if neither same-lane
    // operand is NaN, and only when DAZ is disabled.
    EmitIsDenormal(Function, Scalar1Local, ElementBytes);
    EmitIsDenormal(Function, Scalar2Local, ElementBytes);
    Function.I32Or();
    EmitIsNaN(Function, Scalar1Local, ElementBytes);
    EmitIsNaN(Function, Scalar2Local, ElementBytes);
    Function.I32Or();
    Function.I32Eqz();
    Function.I32And();
    Function.LocalGet(DazLocal);
    Function.I64Eqz();
    Function.I32And();
    Function.I64ExtendI32U();
    Function.I64Const(MXCSRDenormalFlag);
    Function.I64Mul();
    Function.LocalGet(FlagsLocal);
    Function.I64Or();
    Function.LocalSet(FlagsLocal);
  }

  void EmitDAZNormalizedBits(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, uint32_t ElementBytes,
                             uint32_t DazLocal = WasmForeignGenerationLocal) {
    const uint64_t SignMask = ElementBytes == sizeof(float) ? 0x8000'0000ULL : 0x8000'0000'0000'0000ULL;

    // DAZ converts subnormal inputs to signed zero before comparison and source
    // selection, so a selected denormal is returned as zero bits as well.
    Function.LocalGet(BitsLocal);
    Function.I64Const(std::bit_cast<int64_t>(SignMask));
    Function.I64And();
    Function.LocalGet(BitsLocal);
    EmitIsDenormal(Function, BitsLocal, ElementBytes);
    Function.LocalGet(DazLocal);
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();
    Function.Select();
  }

  void EmitFloatValueFromBits(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, uint32_t ElementBytes) {
    Function.LocalGet(BitsLocal);
    if (ElementBytes == sizeof(float)) {
      Function.I32WrapI64();
      Function.F32ReinterpretI32();
    } else {
      Function.F64ReinterpretI64();
    }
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
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR for vector float min/max fast-path");
    Function.I64Const(0xFFC0);
    Function.I64And();
    Function.I64Const(0x1F80);
    Function.I64Eq();
  }

  template<typename OpType>
  void EmitVectorFloatMinMax(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, FloatMinMaxKind Kind, const char* Operation) {
    Require128BitVector(IROp->Size, Operation);
    const uint32_t ElementBytes = VectorFloatMinMaxElementBytes(IROp->ElementSize, Operation);
    const uint32_t LaneCount = VectorFloatMinMaxLaneCount(ElementBytes);
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    auto& Function = Context.Function;

    // NativeFloatMath: emit 1-insn Wasm128 pmin(v2, v1) / pmax(v2, v1), matching
    // x86 SSE minps/maxps/minpd/maxpd bit-for-bit (including NaN & signed zero)
    // without touching WasmSystemVectorLocal/WasmSecondaryVectorLocal.
    if (Context.SystemImports && Context.SystemImports->NativeFloatMath) {
      if (IsDeadVectorFloatMinMaxResult(CodeNode, Operation)) {
        return;
      }
      EmitVectorValue(Function, Context.IR, Op->Vector2, Context.GuestEntry);
      EmitVectorValue(Function, Context.IR, Op->Vector1, Context.GuestEntry);
      if (ElementBytes == sizeof(float)) {
        if (Kind == FloatMinMaxKind::Min) {
          Function.F32x4PMin();
        } else {
          Function.F32x4PMax();
        }
      } else {
        if (Kind == FloatMinMaxKind::Min) {
          Function.F64x2PMin();
        } else {
          Function.F64x2PMax();
        }
      }
      Function.LocalSet(VectorFloatMinMaxDestinationLocal(CodeNode));
      return;
    }

    // Snapshot both vectors before writing the destination; post-RA allocation
    // can alias either input. Per-lane bits are used for DAZ and exception
    // accounting so a NaN in one lane doesn't erase a denormal in another.
    EmitVectorValue(Function, Context.IR, Op->Vector1, Context.GuestEntry);
    Function.LocalSet(WasmSystemVectorLocal);
    EmitVectorValue(Function, Context.IR, Op->Vector2, Context.GuestEntry);
    Function.LocalSet(WasmSecondaryVectorLocal);

    auto EmitFastBody = [&]() {
      if (IsDeadVectorFloatMinMaxResult(CodeNode, Operation)) {
        return;
      }
      Function.LocalGet(WasmSecondaryVectorLocal);
      Function.LocalGet(WasmSystemVectorLocal);
      if (ElementBytes == sizeof(float)) {
        if (Kind == FloatMinMaxKind::Min) {
          Function.F32x4PMin();
        } else {
          Function.F32x4PMax();
        }
      } else {
        if (Kind == FloatMinMaxKind::Min) {
          Function.F64x2PMin();
        } else {
          Function.F64x2PMax();
        }
      }
      Function.LocalSet(VectorFloatMinMaxDestinationLocal(CodeNode));
    };

    const bool GuardIsF32 = (ElementBytes == sizeof(float));
    EmitCheckDefaultMXCSR(Context);
    EmitNoSpecialLanesInPair(Function, WasmSystemVectorLocal, WasmSecondaryVectorLocal, GuardIsF32);
    Function.I32And();
    Function.IfLikely();
    EmitFastBody();
    Function.Else();
    // x86 minps/maxps/minpd/maxpd under MXCSR=0x9FC0 (DAZ=1): guard against
    // subnormal/NaN lanes so sticky IE matches hardware (Z3-w332).
    EmitCheckFtzDazMXCSR(Context);
    EmitNoSpecialLanesInPair(Function, WasmSystemVectorLocal, WasmSecondaryVectorLocal, GuardIsF32);
    Function.I32And();
    Function.IfLikely();
    if (!IsDeadVectorFloatMinMaxResult(CodeNode, Operation)) {
      const bool IsF32 = (ElementBytes == sizeof(float));
      // H3-w287: Read-only input-flush elision using H3-w274 FlushedF32XmmMask.
      auto IsFlushedF32Op = [&](IR::OrderedNodeWrapper W) noexcept -> bool {
        if (!IsF32 || W.IsInvalid()) return false;
        const IR::PhysicalRegister Reg = W.IsImmediate() ? IR::PhysicalRegister {W} : IR::PhysicalRegister {Context.IR.GetNode(W)};
        const auto Bit = LoweringContext::FlushedF32XmmBit(Reg);
        return Bit.has_value() && (Context.FlushedF32XmmMask & (UINT64_C(1) << *Bit)) != 0;
      };
      // H3-w307: Deduplicate FTZ input flush when Vector1 == Vector2 (IsSameOperand).
      const bool SameVec = IsSameOperand(Op->Vector1, Op->Vector2);
      if (!IsFlushedF32Op(Op->Vector1)) {
        EmitFlushSubnormals(Context, WasmSystemVectorLocal, IsF32);
        Function.LocalSet(WasmSystemVectorLocal);
        if (SameVec) {
          Function.LocalGet(WasmSystemVectorLocal);
          Function.LocalSet(WasmSecondaryVectorLocal);
        }
      }
      if (!SameVec && !IsFlushedF32Op(Op->Vector2)) {
        EmitFlushSubnormals(Context, WasmSecondaryVectorLocal, IsF32);
        Function.LocalSet(WasmSecondaryVectorLocal);
      }
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalGet(WasmSecondaryVectorLocal);
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalGet(WasmSecondaryVectorLocal);
      if (IsF32) {
        if (Kind == FloatMinMaxKind::Min) Function.F32x4Lt(); else Function.F32x4Gt();
      } else {
        if (Kind == FloatMinMaxKind::Min) Function.F64x2Lt(); else Function.F64x2Gt();
      }
      Function.V128Bitselect();
      Function.LocalSet(VectorFloatMinMaxDestinationLocal(CodeNode));
    }
    Function.Else();
    if (Context.FastMem != nullptr) {
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalGet(WasmSecondaryVectorLocal);
      Function.I32Const(Kind == FloatMinMaxKind::Max ? 1 : 0);
      Context.FastMem->EmitCall(Function,
                                ElementBytes == sizeof(float) ? WasmFastMemKind::VectorFloatMinMaxF32Slow
                                                              : WasmFastMemKind::VectorFloatMinMaxF64Slow,
                                0u);
      if (IsDeadVectorFloatMinMaxResult(CodeNode, Operation)) {
        Function.Drop();
      } else {
        Function.LocalSet(WasmSystemVectorLocal);
      }
      EmitSSEStoredFaultExitIf(Context);
      if (!IsDeadVectorFloatMinMaxResult(CodeNode, Operation)) {
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalSet(VectorFloatMinMaxDestinationLocal(CodeNode));
      }
      Function.End();
      Function.End();
      return;
    }

    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset), "Wasm64 {} could not load MXCSR", Operation);
    Function.I64Const(MXCSRDAZBit);
    Function.I64ShrU();
    Function.I64Const(1);
    Function.I64And();
    Function.LocalSet(WasmForeignGenerationLocal);
    Function.I64Const(0);
    Function.LocalSet(WasmArithmeticResultLocal);

    // First pass computes the instruction's exception flags without touching
    // its destination. This lets #XM leave the old vector value intact.
    for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
      EmitLaneBits(Function, WasmSystemVectorLocal, Lane, ElementBytes, WasmScratchLocal0, Operation);
      EmitLaneBits(Function, WasmSecondaryVectorLocal, Lane, ElementBytes, WasmScratchLocal1, Operation);
      EmitAccumulateLaneMXCSRFlags(Function, WasmScratchLocal0, WasmScratchLocal1, ElementBytes);
    }

    // Publish sticky status before checking unmasked exceptions so the guest
    // fault path can derive si_code from the complete MXCSR pending state.
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset), "Wasm64 {} could not reload MXCSR", Operation);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Or();
    Require(Function.I64Store32(MXCSROffset), "Wasm64 {} could not store MXCSR exception flags", Operation);
    EmitSSEArithmeticExceptionIf(Context, WasmArithmeticResultLocal);

    if (!IsDeadVectorFloatMinMaxResult(CodeNode, Operation)) {
      // Second pass computes the value only after #XM has been ruled out. Keep
      // the source-1 snapshot on the Wasm operand stack as the accumulator: each
      // lane is read before that same lane is replaced.
      Function.LocalGet(WasmSystemVectorLocal);
      for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
        EmitLaneBits(Function, WasmSystemVectorLocal, Lane, ElementBytes, WasmScratchLocal0, Operation);
        EmitLaneBits(Function, WasmSecondaryVectorLocal, Lane, ElementBytes, WasmScratchLocal1, Operation);

        EmitDAZNormalizedBits(Function, WasmScratchLocal0, ElementBytes);
        Function.LocalSet(WasmScratchLocal0);
        EmitDAZNormalizedBits(Function, WasmScratchLocal1, ElementBytes);
        Function.LocalSet(WasmScratchLocal1);

        Function.LocalGet(WasmScratchLocal0);
        Function.LocalGet(WasmScratchLocal1);
        if (Kind == FloatMinMaxKind::Min) {
          // Select source 1 when source 2 is strictly greater. Ties and
          // unordered comparisons select source 2, preserving x86 payload/zero
          // behavior.
          EmitFloatValueFromBits(Function, WasmScratchLocal1, ElementBytes);
          EmitFloatValueFromBits(Function, WasmScratchLocal0, ElementBytes);
        } else {
          // Select source 1 when source 1 is strictly greater.
          EmitFloatValueFromBits(Function, WasmScratchLocal0, ElementBytes);
          EmitFloatValueFromBits(Function, WasmScratchLocal1, ElementBytes);
        }

        if (ElementBytes == sizeof(float)) {
          Function.F32Gt();
        } else {
          Function.F64Gt();
        }
        Function.Select();

        if (ElementBytes == sizeof(float)) {
          Function.I32WrapI64();
          Require(Function.I32x4ReplaceLane(Lane), "Wasm64 {} could not replace f32 lane {}", Operation, Lane);
        } else {
          Require(Function.I64x2ReplaceLane(Lane), "Wasm64 {} could not replace f64 lane {}", Operation, Lane);
        }
      }

      Function.LocalSet(VectorFloatMinMaxDestinationLocal(CodeNode));
    }
    Function.End();
    Function.End();
  }
} // namespace

void EmitVectorFloatMinMax(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VFMIN: EmitVectorFloatMinMax<IR::IROp_VFMin>(Context, CodeNode, IROp, FloatMinMaxKind::Min, "VFMin"); return;
  case IR::IROps::OP_VFMAX: EmitVectorFloatMinMax<IR::IROp_VFMax>(Context, CodeNode, IROp, FloatMinMaxKind::Max, "VFMax"); return;
  default: EmitUnsupported(IROp); return;
  }
}

__attribute__((minsize)) WasmCompiledInternalHelper BuildVectorFloatMinMaxSlowHelper(bool IsF32, bool UseMem32Table32) {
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
  constexpr uint32_t State = 0, VecA = 1, VecB = 2, IsMax = 3;
  constexpr uint32_t Daz = 4, Flags = 5, S0 = 6, S1 = 7, Res = 8, MxTmp = 9, UnmTmp = 10, PendTmp = 11, FaultTmp = 12;
  const uint32_t ElementBytes = IsF32 ? sizeof(float) : sizeof(double);
  const uint32_t LaneCount = 16 / ElementBytes;

  Fn.LocalGet(State);
  Require(Fn.I64Load32U(MXCSROffset), "Wasm64 VFMinMax helper could not load MXCSR");
  Fn.I64Const(MXCSRDAZBit);
  Fn.I64ShrU();
  Fn.I64Const(1);
  Fn.I64And();
  Fn.LocalSet(Daz);
  Fn.I64Const(0);
  Fn.LocalSet(Flags);

  for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
    EmitLaneBits(Fn, VecA, Lane, ElementBytes, S0, "VFMinMaxHelper");
    EmitLaneBits(Fn, VecB, Lane, ElementBytes, S1, "VFMinMaxHelper");
    EmitAccumulateLaneMXCSRFlags(Fn, S0, S1, ElementBytes, Daz, Flags);
  }

  Fn.LocalGet(State);
  Fn.LocalGet(State);
  Require(Fn.I64Load32U(MXCSROffset), "Wasm64 VFMinMax helper could not reload MXCSR");
  Fn.LocalGet(Flags);
  Fn.I64Or();
  Require(Fn.I64Store32(MXCSROffset), "Wasm64 VFMinMax helper could not store MXCSR flags");
  EmitSSECheckAndStoreFault(Fn, State, Flags, MxTmp, UnmTmp, PendTmp, FaultTmp, false);

  Fn.LocalGet(VecA);
  for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
    EmitLaneBits(Fn, VecA, Lane, ElementBytes, S0, "VFMinMaxHelper");
    EmitLaneBits(Fn, VecB, Lane, ElementBytes, S1, "VFMinMaxHelper");
    EmitDAZNormalizedBits(Fn, S0, ElementBytes, Daz);
    Fn.LocalSet(S0);
    EmitDAZNormalizedBits(Fn, S1, ElementBytes, Daz);
    Fn.LocalSet(S1);

    Fn.LocalGet(S0);
    Fn.LocalGet(S1);
    Fn.LocalGet(IsMax);
    Fn.If();
    EmitFloatValueFromBits(Fn, S0, ElementBytes);
    EmitFloatValueFromBits(Fn, S1, ElementBytes);
    if (IsF32) Fn.F32Gt(); else Fn.F64Gt();
    Fn.LocalSet(MxTmp);
    Fn.Else();
    EmitFloatValueFromBits(Fn, S1, ElementBytes);
    EmitFloatValueFromBits(Fn, S0, ElementBytes);
    if (IsF32) Fn.F32Gt(); else Fn.F64Gt();
    Fn.LocalSet(MxTmp);
    Fn.End();
    Fn.LocalGet(MxTmp);
    Fn.Select();
    if (IsF32) {
      Fn.I32WrapI64();
      Require(Fn.I32x4ReplaceLane(Lane), "Wasm64 VFMinMax helper replace f32 lane");
    } else {
      Require(Fn.I64x2ReplaceLane(Lane), "Wasm64 VFMinMax helper replace f64 lane");
    }
  }
  Fn.LocalSet(Res);
  Fn.LocalGet(Res);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}
} // namespace FEXCore::CPU::Wasm64
