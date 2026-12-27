// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "SSEExceptionOps.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
  constexpr uint32_t MXCSRInvalidFlag = 1u << 0;
  constexpr uint32_t MXCSRPrecisionFlag = 1u << 5;
  constexpr uint64_t PackedDAZBit = 1u << 2;

  bool IsDeadVectorFloatIntegerResult(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  uint32_t VectorFloatIntegerDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(!Destination.IsInvalid(), "Wasm64 vector float-to-integer has an invalid destination register");
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 vector float-to-integer result FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 vector float-to-integer fixed FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 vector float-to-integer result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  uint32_t VectorFloatInputSizeBytes(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid FPR source", Operation);
    if (Value.IsImmediate()) {
      return 16;
    }

    const auto SourceSize = IR.GetOp<IR::IROp_Header>(Value)->Size;
    Require(SourceSize == IR::OpSize::i64Bit || SourceSize == IR::OpSize::i128Bit,
            "Wasm64 {} supports only 64/128-bit FPR sources (got {})", Operation, static_cast<uint8_t>(SourceSize));
    return static_cast<uint8_t>(SourceSize);
  }

  uint32_t VectorFloatOutputSizeBytes(IR::OpSize Size, const char* Operation) {
    Require(Size == IR::OpSize::i64Bit || Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 64/128-bit results (got {})", Operation,
            static_cast<uint8_t>(Size));
    return static_cast<uint8_t>(Size);
  }

  void EmitLoadMXCSRDAZ(CodeEmitter::FunctionEmitter& Function, uint32_t DestinationLocal) {
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR DAZ control");
    Function.I64Const(6);
    Function.I64ShrU();
    Function.I64Const(1);
    Function.I64And();
    Function.LocalSet(DestinationLocal);
  }

  void EmitLoadMXCSRRoundAndDAZ(CodeEmitter::FunctionEmitter& Function, uint32_t StateLocal = WasmStateParameter,
                                 uint32_t OutLocal = WasmScratchLocal1) {
    Function.LocalGet(StateLocal);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR rounding/DAZ controls");
    Function.LocalSet(OutLocal);

    // Pack RC in bits 0..1 and DAZ in bit 2, leaving one scratch local for
    // both controls without disturbing the source snapshot or lane values.
    Function.LocalGet(OutLocal);
    Function.I64Const(13);
    Function.I64ShrU();
    Function.I64Const(3);
    Function.I64And();
    Function.LocalGet(OutLocal);
    Function.I64Const(6);
    Function.I64ShrU();
    Function.I64Const(1);
    Function.I64And();
    Function.I64Const(2);
    Function.I64Shl();
    Function.I64Or();
    Function.LocalSet(OutLocal);
  }

  void EmitApplyDAZ(CodeEmitter::FunctionEmitter& Function, uint32_t InputBitsLocal, uint32_t DAZLocal, uint64_t DAZMask,
                    uint64_t ExponentMask, uint64_t MantissaMask, uint64_t SignMask) {
    // When DAZ is enabled, replace only true subnormal inputs with a signed
    // zero. Normal values, infinities, NaNs, and signed zero are unchanged.
    Function.LocalGet(DAZLocal);
    Function.I64Const(DAZMask);
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();

    Function.LocalGet(InputBitsLocal);
    Function.I64Const(ExponentMask);
    Function.I64And();
    Function.I64Eqz();
    Function.I32And();

    Function.LocalGet(InputBitsLocal);
    Function.I64Const(MantissaMask);
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();

    Function.If();
    Function.LocalGet(InputBitsLocal);
    Function.I64Const(SignMask);
    Function.I64And();
    Function.LocalSet(InputBitsLocal);
    Function.End();
  }

  void EmitApplyF32DAZ(CodeEmitter::FunctionEmitter& Function, uint32_t InputBitsLocal, uint32_t DAZLocal, uint64_t DAZMask) {
    EmitApplyDAZ(Function, InputBitsLocal, DAZLocal, DAZMask, UINT64_C(0x7f800000), UINT64_C(0x007fffff), UINT64_C(0x80000000));
  }

  void EmitApplyF64DAZ(CodeEmitter::FunctionEmitter& Function, uint32_t InputBitsLocal) {
    EmitApplyDAZ(Function, InputBitsLocal, WasmScratchLocal1, PackedDAZBit, UINT64_C(0x7ff0000000000000),
                 UINT64_C(0x000fffffffffffff), UINT64_C(0x8000000000000000));
  }

  void EmitF32SourceLane(CodeEmitter::FunctionEmitter& Function, uint32_t SourceLocal, uint32_t Lane) {
    Function.LocalGet(SourceLocal);
    Require(Function.I32x4ExtractLane(static_cast<uint8_t>(Lane)), "Wasm64 could not extract f32 conversion lane {}", Lane);
    Function.F32ReinterpretI32();
  }

  void EmitF64SourceLaneBits(CodeEmitter::FunctionEmitter& Function, uint32_t SourceLocal, uint32_t Lane) {
    Function.LocalGet(SourceLocal);
    Require(Function.I64x2ExtractLane(static_cast<uint8_t>(Lane)), "Wasm64 could not extract f64 conversion lane {}", Lane);
    Function.LocalSet(WasmScratchLocal0);
  }

  void EmitRecordMXCSRStatusFlag(CodeEmitter::FunctionEmitter& Function, uint32_t Flag,
                                 uint32_t FlagsLocal = WasmForeignGenerationLocal) {
    // Accumulate only this conversion's newly-raised flags. Sticky MXCSR status
    // is written after all lanes are processed, before checking for #XM.
    Function.LocalGet(FlagsLocal);
    Function.I64Const(Flag);
    Function.I64Or();
    Function.LocalSet(FlagsLocal);
  }

  void EmitRecordMXCSRStatusFlagIf(CodeEmitter::FunctionEmitter& Function, uint32_t Flag,
                                   uint32_t FlagsLocal = WasmForeignGenerationLocal) {
    Function.If();
    EmitRecordMXCSRStatusFlag(Function, Flag, FlagsLocal);
    Function.End();
  }

  void EmitApplyUnmaskedExceptionPriority(CodeEmitter::FunctionEmitter& Function, uint32_t StateLocal = WasmStateParameter,
                                          uint32_t FlagsLocal = WasmForeignGenerationLocal) {
    // These packed conversions currently produce only IE and PE. If this
    // instruction raises an unmasked IE, x86 suppresses its lower-priority PE
    // from the fault MXCSR. Do this to the new-flags local before ORing it into
    // MXCSR so an older sticky PE remains untouched.
    Function.LocalGet(FlagsLocal);
    Function.I64Const(MXCSRInvalidFlag);
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();

    Function.LocalGet(StateLocal);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR invalid mask for packed conversion");
    Function.I64Const(1u << 7);
    Function.I64And();
    Function.I64Eqz();
    Function.I32And();

    Function.If();
    Function.LocalGet(FlagsLocal);
    Function.I64Const(-33); // All bits set except MXCSR.PE.
    Function.I64And();
    Function.LocalSet(FlagsLocal);
    Function.End();
  }

  void EmitF32RangeCheck(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal) {
    Function.LocalGet(BitsLocal);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    Function.F32Const(static_cast<float>(-0x1p31));
    Function.F32Ge();

    Function.LocalGet(BitsLocal);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    Function.F32Const(static_cast<float>(0x1p31));
    Function.F32Lt();
    Function.I32And();
  }

  void EmitF32TruncatedRangeCheck(CodeEmitter::FunctionEmitter& Function) {
    EmitF32RangeCheck(Function, WasmScratchLocal0);
  }

  void EmitF32RoundedBits(CodeEmitter::FunctionEmitter& Function, uint32_t SourceLocal, uint32_t Lane,
                          uint32_t S0 = WasmScratchLocal0, uint32_t Ctrl = WasmScratchLocal1, uint32_t S2 = WasmScratchLocal2) {
    EmitF32SourceLane(Function, SourceLocal, Lane);
    Function.I32ReinterpretF32();
    Function.I64ExtendI32U();
    Function.LocalSet(S2);
    EmitApplyF32DAZ(Function, S2, Ctrl, PackedDAZBit);

    // MXCSR.RC=3 (truncate) is the default; RC 0..2 overwrite it.
    Function.LocalGet(S2);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    Function.F32Trunc();
    Function.I32ReinterpretF32();
    Function.I64ExtendI32U();
    Function.LocalSet(S0); // rounded f32 bits

    for (uint32_t Mode = 0; Mode < 3; ++Mode) {
      Function.LocalGet(Ctrl);
      Function.I64Const(3);
      Function.I64And();
      Function.I64Const(Mode);
      Function.I64Eq();
      Function.If();
      Function.LocalGet(S2);
      Function.I32WrapI64();
      Function.F32ReinterpretI32();
      switch (Mode) {
      case 0: Function.F32Nearest(); break;
      case 1: Function.F32Floor(); break;
      case 2: Function.F32Ceil(); break;
      default: Require(false, "Wasm64 f32 rounding mode index {} is invalid", Mode); break;
      }
      Function.I32ReinterpretF32();
      Function.I64ExtendI32U();
      Function.LocalSet(S0);
      Function.End();
    }
  }

  void EmitF32RoundedRangeCheck(CodeEmitter::FunctionEmitter& Function) {
    EmitF32RangeCheck(Function, WasmScratchLocal0);
  }

  void EmitF64Round(CodeEmitter::FunctionEmitter& Function, IR::RoundMode Round) {
    switch (Round) {
    case IR::RoundMode::Nearest: Function.F64Nearest(); return;
    case IR::RoundMode::NegInfinity: Function.F64Floor(); return;
    case IR::RoundMode::PosInfinity: Function.F64Ceil(); return;
    case IR::RoundMode::TowardsZero: Function.F64Trunc(); return;
    case IR::RoundMode::Host: break;
    }
    Require(false, "Wasm64 vector f64 conversion has unsupported static rounding mode {}", static_cast<uint32_t>(Round));
  }

  void EmitF64HostRound(CodeEmitter::FunctionEmitter& Function) {
    // MXCSR.RC encoding: 0 nearest, 1 down, 2 up, 3 toward zero. Start with
    // RC=3's result; the other three modes overwrite it conditionally.
    Function.LocalGet(WasmScratchLocal0);
    Function.F64ReinterpretI64();
    Function.F64Trunc();
    Function.I64ReinterpretF64();
    Function.LocalSet(WasmScratchLocal2);

    for (uint32_t Mode = 0; Mode < 3; ++Mode) {
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Const(3);
      Function.I64And();
      Function.I64Const(Mode);
      Function.I64Eq();
      Function.If();
      Function.LocalGet(WasmScratchLocal0);
      Function.F64ReinterpretI64();
      EmitF64Round(Function, static_cast<IR::RoundMode>(Mode));
      Function.I64ReinterpretF64();
      Function.LocalSet(WasmScratchLocal2);
      Function.End();
    }
  }

  void EmitF64RoundedBits(CodeEmitter::FunctionEmitter& Function, IR::RoundMode Round) {
    if (Round == IR::RoundMode::Host) {
      EmitF64HostRound(Function);
      return;
    }

    Function.LocalGet(WasmScratchLocal0);
    Function.F64ReinterpretI64();
    EmitF64Round(Function, Round);
    Function.I64ReinterpretF64();
    Function.LocalSet(WasmScratchLocal2);
  }

  void EmitF64I32RangeCheck(CodeEmitter::FunctionEmitter& Function) {
    // The comparison is against the rounded value. NaNs fail both ordered
    // comparisons and therefore select x86's integer-indefinite result.
    Function.LocalGet(WasmScratchLocal2);
    Function.F64ReinterpretI64();
    Function.F64Const(-0x1p31);
    Function.F64Ge();

    Function.LocalGet(WasmScratchLocal2);
    Function.F64ReinterpretI64();
    Function.F64Const(0x1p31);
    Function.F64Lt();
    Function.I32And();
  }

  void EmitI32Indefinite(CodeEmitter::FunctionEmitter& Function) {
    // FPR lane writes are zero-extended i32 bit patterns.
    Function.I64Const(INT64_C(0x80000000));
    Function.LocalSet(WasmArithmeticResultLocal);
  }

  void EmitReplaceI32LaneOnStack(CodeEmitter::FunctionEmitter& Function, uint32_t Lane) {
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I32WrapI64();
    Require(Function.I32x4ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 could not replace i32 conversion lane {}", Lane);
  }

  void EmitF32I32Lane(CodeEmitter::FunctionEmitter& Function, uint32_t SourceLocal, uint32_t Lane, bool DeadResult) {
    // Keep the original op input separate from the truncated value so valid
    // fractional conversions set PE while invalid conversions set IE only.
    EmitF32SourceLane(Function, SourceLocal, Lane);
    Function.I32ReinterpretF32();
    Function.I64ExtendI32U();
    Function.LocalSet(WasmScratchLocal1);
    EmitApplyF32DAZ(Function, WasmScratchLocal1, WasmScratchLocal2, 1);

    Function.LocalGet(WasmScratchLocal1);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    Function.F32Trunc();
    Function.I32ReinterpretF32();
    Function.I64ExtendI32U();
    Function.LocalSet(WasmScratchLocal0);
    EmitF32TruncatedRangeCheck(Function);

    Function.If();
    Function.LocalGet(WasmScratchLocal1);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    Function.LocalGet(WasmScratchLocal0);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    Function.F32Ne();
    EmitRecordMXCSRStatusFlagIf(Function, MXCSRPrecisionFlag);

    if (!DeadResult) {
      Function.LocalGet(WasmScratchLocal0);
      Function.I32WrapI64();
      Function.F32ReinterpretI32();
      Function.I32TruncF32S();
      Function.I64ExtendI32U();
      Function.LocalSet(WasmArithmeticResultLocal);
    }
    Function.Else();
    EmitRecordMXCSRStatusFlag(Function, MXCSRInvalidFlag);
    if (!DeadResult) {
      EmitI32Indefinite(Function);
    }
    Function.End();

    if (!DeadResult) {
      EmitReplaceI32LaneOnStack(Function, Lane);
    }
  }

  void EmitF32S32Lane(CodeEmitter::FunctionEmitter& Function, uint32_t SourceLocal, uint32_t Lane, bool DeadResult) {
    EmitF32RoundedBits(Function, SourceLocal, Lane);
    EmitF32RoundedRangeCheck(Function);

    Function.If();
    Function.LocalGet(WasmScratchLocal2);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    Function.LocalGet(WasmScratchLocal0);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    Function.F32Ne();
    EmitRecordMXCSRStatusFlagIf(Function, MXCSRPrecisionFlag);

    if (!DeadResult) {
      Function.LocalGet(WasmScratchLocal0);
      Function.I32WrapI64();
      Function.F32ReinterpretI32();
      Function.I32TruncF32S();
      Function.I64ExtendI32U();
      Function.LocalSet(WasmArithmeticResultLocal);
    }
    Function.Else();
    EmitRecordMXCSRStatusFlag(Function, MXCSRInvalidFlag);
    if (!DeadResult) {
      EmitI32Indefinite(Function);
    }
    Function.End();

    if (!DeadResult) {
      EmitReplaceI32LaneOnStack(Function, Lane);
    }
  }

  void EmitF64I32Lane(CodeEmitter::FunctionEmitter& Function, uint32_t Lane, IR::RoundMode Round, bool DeadResult) {
    EmitApplyF64DAZ(Function, WasmScratchLocal0);
    EmitF64RoundedBits(Function, Round);
    EmitF64I32RangeCheck(Function);

    Function.If();
    Function.LocalGet(WasmScratchLocal0);
    Function.F64ReinterpretI64();
    Function.LocalGet(WasmScratchLocal2);
    Function.F64ReinterpretI64();
    Function.F64Ne();
    EmitRecordMXCSRStatusFlagIf(Function, MXCSRPrecisionFlag);

    if (!DeadResult) {
      Function.LocalGet(WasmScratchLocal2);
      Function.F64ReinterpretI64();
      Function.I32TruncF64S();
      Function.I64ExtendI32U();
      Function.LocalSet(WasmArithmeticResultLocal);
    }
    Function.Else();
    EmitRecordMXCSRStatusFlag(Function, MXCSRInvalidFlag);
    if (!DeadResult) {
      EmitI32Indefinite(Function);
    }
    Function.End();

    if (!DeadResult) {
      EmitReplaceI32LaneOnStack(Function, Lane);
    }
  }

  void EmitFinishVectorFloatInteger(LoweringContext& Context, IR::Ref CodeNode, bool DeadResult) {
    auto& Function = Context.Function;
    EmitApplyUnmaskedExceptionPriority(Function);
    // Publish sticky flags before fault delivery so the signal frame has the
    // instruction's status. The destination remains untouched until after the
    // guard, preserving its original value on an unmasked exception.
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR while storing packed conversion status");
    Function.LocalGet(WasmForeignGenerationLocal);
    Function.I64Or();
    Require(Function.I64Store32(MXCSROffset, 2), "Wasm64 could not store packed conversion status");

    EmitSSEConversionExceptionIf(Context, WasmForeignGenerationLocal);
    if (!DeadResult) {
      Function.LocalSet(VectorFloatIntegerDestinationLocal(CodeNode));
    }
  }

  void EmitCheckDefaultMXCSR(LoweringContext& Context) {
    // Every subnormal has |x| << 0.5, so under RNE/RTZ with masked exceptions MXCSR 0x9FC0 is bit-exact identical to 0x1F80.
    EmitCheckDefaultOrFtzDazMXCSR(Context);
  }

  void EmitF32ExactInRangeMask(CodeEmitter::FunctionEmitter& Function, uint32_t SrcLocal, uint32_t RoundedLocal,
                               uint32_t LaneCount, bool RoundNearest) {
    // True iff all active lanes are exact integers in [-2^31, 2^31) (zero PE, IE, DE).
    // NaN/Inf fail the ordered range checks; fractional and subnormal inputs fail F32x4Eq.
    constexpr std::array<uint8_t, 16> MinF32x4 {
      0x00, 0x00, 0x00, 0xcf, 0x00, 0x00, 0x00, 0xcf, 0x00, 0x00, 0x00, 0xcf, 0x00, 0x00, 0x00, 0xcf,
    };
    constexpr std::array<uint8_t, 16> LimitF32x4 {
      0x00, 0x00, 0x00, 0x4f, 0x00, 0x00, 0x00, 0x4f, 0x00, 0x00, 0x00, 0x4f, 0x00, 0x00, 0x00, 0x4f,
    };
    Function.LocalGet(SrcLocal);
    if (RoundNearest) {
      Function.F32x4Nearest();
    } else {
      Function.F32x4Trunc();
    }
    Function.LocalTee(RoundedLocal);
    Function.V128Const(MinF32x4);
    Function.F32x4Ge();
    Function.LocalGet(RoundedLocal);
    Function.V128Const(LimitF32x4);
    Function.F32x4Lt();
    Function.V128And();
    Function.LocalGet(SrcLocal);
    Function.LocalGet(RoundedLocal);
    Function.F32x4Eq();
    Function.V128And();
    Function.V128Not();
    Function.I32x4Bitmask();
    Function.I32Const(static_cast<int32_t>((1u << LaneCount) - 1u));
    Function.I32And();
    Function.I32Eqz();
  }

  void EmitVectorFToZS(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    constexpr const char* Operation = "Vector_FToZS";
    const auto* Op = Context.IR.GetOp<IR::IROp_Vector_FToZS>(CodeNode);
    const uint32_t ResultBytes = VectorFloatOutputSizeBytes(IROp->Size, Operation);
    Require(IROp->ElementSize == IR::OpSize::i32Bit, "Wasm64 Vector_FToZS currently supports only f32-to-i32 lanes");

    const uint32_t SourceBytes = VectorFloatInputSizeBytes(Context.IR, Op->Vector, Operation);
    Require(SourceBytes >= ResultBytes, "Wasm64 Vector_FToZS source is narrower than its result");
    const uint32_t LaneCount = ResultBytes / sizeof(uint32_t);
    const bool DeadResult = IsDeadVectorFloatIntegerResult(CodeNode, Operation);
    auto& Function = Context.Function;

    if (Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath) {
      if (!DeadResult) {
        EmitFPRValue(Function, Context.IR, Op->Vector);
        Function.I32x4TruncSatF32x4S();
        if (ResultBytes == sizeof(uint64_t)) {
          Function.I64Const(0);
          Require(Function.I64x2ReplaceLane(1), "Wasm64 could not zero high lane for 64-bit Vector_FToZS");
        }
        Function.LocalSet(VectorFloatIntegerDestinationLocal(CodeNode));
      }
      return;
    }

    EmitFPRValue(Function, Context.IR, Op->Vector);
    Function.LocalSet(WasmSystemVectorLocal);

    EmitCheckDefaultMXCSR(Context);
    EmitF32ExactInRangeMask(Function, WasmSystemVectorLocal, WasmSecondaryVectorLocal, LaneCount, false);
    Function.I32And();
    Function.IfLikely();
    if (!DeadResult) {
      constexpr std::array<uint8_t, 16> Low64Mask {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      };
      Function.LocalGet(WasmSecondaryVectorLocal);
      Function.I32x4TruncSatF32x4S();
      if (ResultBytes == 8) {
        Function.V128Const(Low64Mask);
        Function.V128And();
      }
      Function.LocalSet(VectorFloatIntegerDestinationLocal(CodeNode));
    }
    Function.Else();
    if (ResultBytes == 16 && Context.FastMem != nullptr) {
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmSystemVectorLocal);
      Function.I32Const(0);
      Context.FastMem->EmitCall(Function, WasmFastMemKind::VectorF32ToI32Slow, 0u);
      if (DeadResult) Function.Drop();
      else Function.LocalSet(WasmSystemVectorLocal);
      EmitSSEStoredFaultExitIf(Context);
      if (!DeadResult) {
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalSet(VectorFloatIntegerDestinationLocal(CodeNode));
      }
      Function.End();
      return;
    }

    Function.I64Const(0);
    Function.LocalSet(WasmForeignGenerationLocal);
    EmitLoadMXCSRDAZ(Function, WasmScratchLocal2);

    if (!DeadResult) {
      Function.V128Const(std::array<uint8_t, 16> {});
    }

    for (uint32_t Lane = 0; Lane < LaneCount; ++Lane) {
      EmitF32I32Lane(Function, WasmSystemVectorLocal, Lane, DeadResult);
    }
    EmitFinishVectorFloatInteger(Context, CodeNode, DeadResult);
    Function.End();
  }

  void EmitVectorFToS(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    constexpr const char* Operation = "Vector_FToS";
    const auto* Op = Context.IR.GetOp<IR::IROp_Vector_FToS>(CodeNode);
    const uint32_t ResultBytes = VectorFloatOutputSizeBytes(IROp->Size, Operation);
    Require(IROp->ElementSize == IR::OpSize::i32Bit, "Wasm64 Vector_FToS currently supports only f32-to-i32 lanes");

    const uint32_t SourceBytes = VectorFloatInputSizeBytes(Context.IR, Op->Vector, Operation);
    Require(SourceBytes >= ResultBytes, "Wasm64 Vector_FToS source is narrower than its result");
    const uint32_t LaneCount = ResultBytes / sizeof(uint32_t);
    const bool DeadResult = IsDeadVectorFloatIntegerResult(CodeNode, Operation);
    auto& Function = Context.Function;

    if (Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath) {
      if (!DeadResult) {
        EmitFPRValue(Function, Context.IR, Op->Vector);
        Function.F32x4Nearest();
        Function.I32x4TruncSatF32x4S();
        if (ResultBytes == sizeof(uint64_t)) {
          Function.I64Const(0);
          Require(Function.I64x2ReplaceLane(1), "Wasm64 could not zero high lane for 64-bit Vector_FToS");
        }
        Function.LocalSet(VectorFloatIntegerDestinationLocal(CodeNode));
      }
      return;
    }

    EmitFPRValue(Function, Context.IR, Op->Vector);
    Function.LocalSet(WasmSystemVectorLocal);

    EmitCheckDefaultMXCSR(Context);
    EmitF32ExactInRangeMask(Function, WasmSystemVectorLocal, WasmSecondaryVectorLocal, LaneCount, true);
    Function.I32And();
    Function.IfLikely();
    if (!DeadResult) {
      constexpr std::array<uint8_t, 16> Low64Mask {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      };
      Function.LocalGet(WasmSecondaryVectorLocal);
      Function.I32x4TruncSatF32x4S();
      if (ResultBytes == 8) {
        Function.V128Const(Low64Mask);
        Function.V128And();
      }
      Function.LocalSet(VectorFloatIntegerDestinationLocal(CodeNode));
    }
    Function.Else();
    if (ResultBytes == 16 && Context.FastMem != nullptr) {
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmSystemVectorLocal);
      Function.I32Const(1);
      Context.FastMem->EmitCall(Function, WasmFastMemKind::VectorF32ToI32Slow, 0u);
      if (DeadResult) Function.Drop();
      else Function.LocalSet(WasmSystemVectorLocal);
      EmitSSEStoredFaultExitIf(Context);
      if (!DeadResult) {
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalSet(VectorFloatIntegerDestinationLocal(CodeNode));
      }
      Function.End();
      return;
    }

    Function.I64Const(0);
    Function.LocalSet(WasmForeignGenerationLocal);
    // Keep RC and DAZ packed together in Scratch1, separate from the source
    // snapshot and per-lane input/rounded values.
    EmitLoadMXCSRRoundAndDAZ(Function);

    if (!DeadResult) {
      Function.V128Const(std::array<uint8_t, 16> {});
    }

    for (uint32_t Lane = 0; Lane < LaneCount; ++Lane) {
      EmitF32S32Lane(Function, WasmSystemVectorLocal, Lane, DeadResult);
    }
    EmitFinishVectorFloatInteger(Context, CodeNode, DeadResult);
    Function.End();
  }

  void EmitVectorF64ToI32(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    constexpr const char* Operation = "Vector_F64ToI32";
    const auto* Op = Context.IR.GetOp<IR::IROp_Vector_F64ToI32>(CodeNode);
    const uint32_t ResultBytes = VectorFloatOutputSizeBytes(IROp->Size, Operation);
    const uint32_t SourceBytes = VectorFloatInputSizeBytes(Context.IR, Op->Vector, Operation);
    const uint32_t LaneCount = SourceBytes / sizeof(uint64_t);
    Require(LaneCount <= 2 && LaneCount <= ResultBytes / sizeof(uint32_t),
            "Wasm64 Vector_F64ToI32 source/result widths do not match supported 64/128-bit packed lanes");
    const bool DeadResult = IsDeadVectorFloatIntegerResult(CodeNode, Operation);
    auto& Function = Context.Function;

    if (Op->Round != IR::RoundMode::Host) {
      Require(Op->Round == IR::RoundMode::Nearest || Op->Round == IR::RoundMode::NegInfinity ||
                Op->Round == IR::RoundMode::PosInfinity || Op->Round == IR::RoundMode::TowardsZero,
              "Wasm64 Vector_F64ToI32 has unsupported rounding mode {}", static_cast<uint32_t>(Op->Round));
    }

    constexpr std::array<uint8_t, 16> MinF64x2 {
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe0, 0xc1, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe0, 0xc1,
    };
    constexpr std::array<uint8_t, 16> LimitF64x2 {
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe0, 0x41, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe0, 0x41,
    };
    constexpr std::array<uint8_t, 16> Low32Mask {
      0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };

    EmitFPRValue(Function, Context.IR, Op->Vector);
    Function.LocalTee(WasmSystemVectorLocal);
    switch (Op->Round) {
    case IR::RoundMode::Host:
    case IR::RoundMode::Nearest: Function.F64x2Nearest(); break;
    case IR::RoundMode::NegInfinity: Function.F64x2Floor(); break;
    case IR::RoundMode::PosInfinity: Function.F64x2Ceil(); break;
    case IR::RoundMode::TowardsZero: Function.F64x2Trunc(); break;
    }
    Function.LocalSet(WasmSecondaryVectorLocal);

    // Take the fast path only when all active lanes are exact integers in [-2^31, 2^31).
    EmitCheckDefaultMXCSR(Context);
    Function.LocalGet(WasmSecondaryVectorLocal);
    Function.V128Const(MinF64x2);
    Function.F64x2Ge();
    Function.LocalGet(WasmSecondaryVectorLocal);
    Function.V128Const(LimitF64x2);
    Function.F64x2Lt();
    Function.V128And();
    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalGet(WasmSecondaryVectorLocal);
    Function.F64x2Eq();
    Function.V128And();
    Function.V128Not();
    Function.I64x2Bitmask();
    Function.I32Const(static_cast<int32_t>((1u << LaneCount) - 1u));
    Function.I32And();
    Function.I32Eqz();
    Function.I32And();
    Function.IfLikely();
    if (!DeadResult) {
      Function.LocalGet(WasmSecondaryVectorLocal);
      Function.I32x4TruncSatF64x2SZero();
      if (LaneCount == 1) {
        Function.V128Const(Low32Mask);
        Function.V128And();
      }
      Function.LocalSet(VectorFloatIntegerDestinationLocal(CodeNode));
    }
    Function.Else();

    Function.I64Const(0);
    Function.LocalSet(WasmForeignGenerationLocal);
    // Host rounding is selected from the guest MXCSR at runtime. The rest of
    // the conversion uses locals so every lane's input is preserved even if
    // register allocation aliases source and destination.
    EmitLoadMXCSRRoundAndDAZ(Function);
    // EnsureZeroUpperHalf guarantees a zero high half when set. When clear,
    // the split AVX producer still consumes only the low 64 bits from each
    // result before zipping lanes, so zero-initializing the unobserved high
    // half is deterministic and preserves the consumer's contract.
    if (!DeadResult) {
      Function.V128Const(std::array<uint8_t, 16> {});
    }

    for (uint32_t Lane = 0; Lane < LaneCount; ++Lane) {
      EmitF64SourceLaneBits(Function, WasmSystemVectorLocal, Lane);
      EmitF64I32Lane(Function, Lane, Op->Round, DeadResult);
    }
    EmitFinishVectorFloatInteger(Context, CodeNode, DeadResult);
    Function.End();
  }
} // namespace

void EmitVectorFloatInteger(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VECTOR_FTOS: EmitVectorFToS(Context, CodeNode, IROp); return;
  case IR::IROps::OP_VECTOR_FTOZS: EmitVectorFToZS(Context, CodeNode, IROp); return;
  case IR::IROps::OP_VECTOR_F64TOI32: EmitVectorF64ToI32(Context, CodeNode, IROp); return;
  default: EmitUnsupported(IROp); return;
  }
}

__attribute__((minsize)) WasmCompiledInternalHelper BuildVectorF32ToI32SlowHelper(bool UseMem32Table32) {
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::I64, CodeEmitter::ValType::V128, CodeEmitter::ValType::I32};
  Type.Results = {CodeEmitter::ValType::V128};
  CodeEmitter::FunctionEmitter Fn(
    Type.Params,
    {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
     CodeEmitter::ValType::I64, CodeEmitter::ValType::V128, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
     CodeEmitter::ValType::I32, CodeEmitter::ValType::I64},
    UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse : CodeEmitter::FunctionEmitter::LocalLayout::Declared);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I32});
  }
  constexpr uint32_t State = 0, VecA = 1, RoundNearest = 2;
  constexpr uint32_t S0 = 3, S1 = 4, S2 = 5, Arith = 6, Flags = 7, Res = 8, MxTmp = 9, UnmTmp = 10, PendTmp = 11, FaultTmp = 12;

  Fn.I64Const(0);
  Fn.LocalSet(Flags);
  EmitLoadMXCSRRoundAndDAZ(Fn, State, S1);

  Fn.V128Const(std::array<uint8_t, 16> {});
  for (uint8_t Lane = 0; Lane < 4; ++Lane) {
    EmitF32SourceLane(Fn, VecA, Lane);
    Fn.I32ReinterpretF32();
    Fn.I64ExtendI32U();
    Fn.LocalSet(S2); // input bits
    EmitApplyF32DAZ(Fn, S2, S1, PackedDAZBit);

    Fn.LocalGet(S2);
    Fn.I32WrapI64();
    Fn.F32ReinterpretI32();
    Fn.F32Trunc();
    Fn.I32ReinterpretF32();
    Fn.I64ExtendI32U();
    Fn.LocalSet(S0); // rounded/truncated bits

    Fn.LocalGet(RoundNearest);
    Fn.If();
    for (uint32_t Mode = 0; Mode < 3; ++Mode) {
      Fn.LocalGet(S1);
      Fn.I64Const(3);
      Fn.I64And();
      Fn.I64Const(Mode);
      Fn.I64Eq();
      Fn.If();
      Fn.LocalGet(S2);
      Fn.I32WrapI64();
      Fn.F32ReinterpretI32();
      switch (Mode) {
      case 0: Fn.F32Nearest(); break;
      case 1: Fn.F32Floor(); break;
      default: Fn.F32Ceil(); break;
      }
      Fn.I32ReinterpretF32();
      Fn.I64ExtendI32U();
      Fn.LocalSet(S0);
      Fn.End();
    }
    Fn.End();

    EmitF32RangeCheck(Fn, S0);
    Fn.If();
    Fn.LocalGet(S2);
    Fn.I32WrapI64();
    Fn.F32ReinterpretI32();
    Fn.LocalGet(S0);
    Fn.I32WrapI64();
    Fn.F32ReinterpretI32();
    Fn.F32Ne();
    EmitRecordMXCSRStatusFlagIf(Fn, MXCSRPrecisionFlag, Flags);
    Fn.LocalGet(S0);
    Fn.I32WrapI64();
    Fn.F32ReinterpretI32();
    Fn.I32TruncF32S();
    Fn.I64ExtendI32U();
    Fn.LocalSet(Arith);
    Fn.Else();
    EmitRecordMXCSRStatusFlag(Fn, MXCSRInvalidFlag, Flags);
    Fn.I64Const(INT64_C(0x80000000));
    Fn.LocalSet(Arith);
    Fn.End();

    Fn.LocalGet(Arith);
    Fn.I32WrapI64();
    Require(Fn.I32x4ReplaceLane(Lane), "Wasm64 F32ToI32 helper replace lane");
  }
  Fn.LocalSet(Res);

  EmitApplyUnmaskedExceptionPriority(Fn, State, Flags);
  Fn.LocalGet(State);
  Fn.LocalGet(State);
  Require(Fn.I64Load32U(MXCSROffset, 2), "Wasm64 F32ToI32 helper reload MXCSR");
  Fn.LocalGet(Flags);
  Fn.I64Or();
  Require(Fn.I64Store32(MXCSROffset, 2), "Wasm64 F32ToI32 helper store MXCSR");
  EmitSSECheckAndStoreFault(Fn, State, Flags, MxTmp, UnmTmp, PendTmp, FaultTmp, true);

  Fn.LocalGet(Res);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}
} // namespace FEXCore::CPU::Wasm64
