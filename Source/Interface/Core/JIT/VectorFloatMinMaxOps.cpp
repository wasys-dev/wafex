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

  void EmitAccumulateLaneMXCSRFlags(CodeEmitter::FunctionEmitter& Function, uint32_t Scalar1Local, uint32_t Scalar2Local, uint32_t ElementBytes) {
    // MINPS/MINPD/MAXPS/MAXPD set IE for any NaN. Accumulate that lane result
    // independently so NaNs in one lane do not suppress DE in another lane.
    EmitIsNaN(Function, Scalar1Local, ElementBytes);
    EmitIsNaN(Function, Scalar2Local, ElementBytes);
    Function.I32Or();
    Function.I64ExtendI32U();
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Or();
    Function.LocalSet(WasmArithmeticResultLocal);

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
    Function.LocalGet(WasmForeignGenerationLocal);
    Function.I64Eqz();
    Function.I32And();
    Function.I64ExtendI32U();
    Function.I64Const(MXCSRDenormalFlag);
    Function.I64Mul();
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Or();
    Function.LocalSet(WasmArithmeticResultLocal);
  }

  void EmitDAZNormalizedBits(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, uint32_t ElementBytes) {
    const uint64_t SignMask = ElementBytes == sizeof(float) ? 0x8000'0000ULL : 0x8000'0000'0000'0000ULL;

    // DAZ converts subnormal inputs to signed zero before comparison and source
    // selection, so a selected denormal is returned as zero bits as well.
    Function.LocalGet(BitsLocal);
    Function.I64Const(std::bit_cast<int64_t>(SignMask));
    Function.I64And();
    Function.LocalGet(BitsLocal);
    EmitIsDenormal(Function, BitsLocal, ElementBytes);
    Function.LocalGet(WasmForeignGenerationLocal);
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

  void EmitCheckDefaultMXCSR(LoweringContext& Context) {
    auto& Function = Context.Function;
    if (Context.HasHoistedDefaultMxcsr) {
      Function.LocalGet(WasmDefaultMxcsrLocal);
      Function.I32WrapI64();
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

    EmitCheckDefaultMXCSR(Context);
    Function.IfLikely();
    EmitFastBody();
    Function.Else();
    // x86 minps/maxps/minpd/maxpd under MXCSR=0x9FC0 apply DAZ to comparison inputs ONLY
    // (do NOT flush outputs) and return original unflushed src1/src2 (src2 on NaN or equal).
    EmitCheckFtzDazMXCSR(Context);
    Function.IfLikely();
    if (!IsDeadVectorFloatMinMaxResult(CodeNode, Operation)) {
      const bool IsF32 = (ElementBytes == sizeof(float));
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalGet(WasmSecondaryVectorLocal);
      EmitFlushSubnormalsToZero(Function, WasmSystemVectorLocal, IsF32);
      EmitFlushSubnormalsToZero(Function, WasmSecondaryVectorLocal, IsF32);
      if (IsF32) {
        if (Kind == FloatMinMaxKind::Min) Function.F32x4Lt(); else Function.F32x4Gt();
      } else {
        if (Kind == FloatMinMaxKind::Min) Function.F64x2Lt(); else Function.F64x2Gt();
      }
      Function.V128Bitselect();
      Function.LocalSet(VectorFloatMinMaxDestinationLocal(CodeNode));
    }
    Function.Else();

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
} // namespace FEXCore::CPU::Wasm64
