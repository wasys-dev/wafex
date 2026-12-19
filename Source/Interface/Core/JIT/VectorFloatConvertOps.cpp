// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "ExecutionFPControl.h"
#include "Interface/Core/Helpers/SoftFloat.h"
#include "SSEExceptionOps.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
  constexpr uint64_t MXCSRInvalidFlag = UINT64_C(1) << 0;
  constexpr uint64_t MXCSRDenormalFlag = UINT64_C(1) << 1;
  constexpr uint64_t MXCSRUflowFlag = UINT64_C(1) << 4;
  constexpr uint64_t MXCSROflowFlag = UINT64_C(1) << 3;
  constexpr uint64_t MXCSRPrecisionFlag = UINT64_C(1) << 5;
  constexpr uint32_t HalfToSingleDirection = 0;
  constexpr uint32_t SingleToHalfDirection = 1;

  bool IsDeadVectorFloatConvertResult(IR::Ref CodeNode, std::string_view Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  uint32_t VectorFloatConvertDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(!Destination.IsInvalid(), "Wasm64 vector float conversion has an invalid destination register");
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 vector float conversion FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 vector float conversion fixed FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 vector float conversion result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  void EmitSourceF64(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal0);
    Function.F64ReinterpretI64();
  }

  void EmitF64SignAsF32Bits(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(32);
    Function.I64ShrU();
    Function.I64Const(INT64_C(0x80000000));
    Function.I64And();
  }

  void EmitCandidateF64(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal2);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    Function.F64PromoteF32();
  }

  void EmitAddStickyFlags(CodeEmitter::FunctionEmitter& Function, uint64_t Flags) {
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Const(static_cast<int64_t>(Flags));
    Function.I64Or();
    Function.LocalSet(WasmArithmeticResultLocal);
  }

  uint32_t RequireSSEHalfConvertImport(LoweringContext& Context) {
    Require(Context.SystemImports != nullptr, "Wasm64 half conversion has no system import table");
    Require(Context.SystemImports->SSEHalfConvert.has_value(), "Wasm64 half conversion has no SSE runtime import");
    return *Context.SystemImports->SSEHalfConvert;
  }

  bool IsHalfSingleConversion(IR::OpSize DestinationElementSize, IR::OpSize SourceElementSize) {
    return (DestinationElementSize == IR::OpSize::i16Bit && SourceElementSize == IR::OpSize::i32Bit) ||
           (DestinationElementSize == IR::OpSize::i32Bit && SourceElementSize == IR::OpSize::i16Bit);
  }

  void EmitHalfConversionRoundingMode(CodeEmitter::FunctionEmitter& Function) {
    // This reads the private execution control initialized from MXCSR on first
    // use. PushRoundingMode temporarily overrides its low x86 RC bits without
    // exposing that temporary state through the guest MXCSR or x87 FCW.
    EmitGetExecutionFPControl(Function);
    Function.I64Const(3);
    Function.I64And();
    Function.LocalSet(WasmScratchLocal1);
  }

  void EmitHalfConversionRuntimeCall(LoweringContext& Context, uint32_t Import, uint32_t Direction, uint32_t Lane) {
    auto& Function = Context.Function;
    const bool IsHalfSource = Direction == HalfToSingleDirection;

    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(Direction));
    Function.LocalGet(WasmScratchLocal1);
    Function.I32WrapI64();
    Function.LocalGet(WasmSystemVectorLocal);
    if (IsHalfSource) {
      Require(Function.I16x8ExtractLaneU(static_cast<uint8_t>(Lane)), "Wasm64 could not extract f16 conversion lane {}", Lane);
      Function.I64ExtendI32U();
    } else {
      Require(Function.I32x4ExtractLane(static_cast<uint8_t>(Lane)), "Wasm64 could not extract f32 conversion lane {}", Lane);
      Function.I64ExtendI32U();
    }
    Context.CallImport(Import);
    Function.LocalSet(WasmMemoryVectorLocal);

    // The numeric helper may OR this lane's flags into Frame.mxcsr. Keep the
    // architectural controls and old sticky state unchanged between lanes;
    // the complete instruction commits its aggregated new flags only once.
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal2);
    Require(Function.I64Store32(MXCSROffset, 2), "Wasm64 could not restore MXCSR between half-conversion lanes");

    Function.LocalGet(WasmMemoryVectorLocal);
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract half-conversion result bits");
    Function.LocalSet(WasmScratchLocal0);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.LocalGet(WasmMemoryVectorLocal);
    Require(Function.I64x2ExtractLane(1), "Wasm64 could not extract half-conversion flags");
    Function.I64Or();
    Function.LocalSet(WasmArithmeticResultLocal);
  }

  void EmitReplaceHalfConversionLane(CodeEmitter::FunctionEmitter& Function, uint32_t Direction, uint32_t Lane) {
    Function.LocalGet(WasmSecondaryVectorLocal);
    Function.LocalGet(WasmScratchLocal0);
    if (Direction == HalfToSingleDirection) {
      Function.I32WrapI64();
      Require(Function.I32x4ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 could not insert widened f32 lane {}", Lane);
    } else {
      Function.I32WrapI64();
      Require(Function.I16x8ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 could not insert narrowed f16 lane {}", Lane);
    }
    Function.LocalSet(WasmSecondaryVectorLocal);
  }

  void EmitFilterHalfConversionFlags(CodeEmitter::FunctionEmitter& Function) {
    // MXCSR priority is IE, DE, ZE, OE, UE, PE. For the highest-priority new
    // unmasked class, lower-priority flags from every packed lane are discarded.
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(0x3fU << 7);
    Function.I64And();
    Function.I64Const(7);
    Function.I64ShrU();
    Function.I64Const(0x3f);
    Function.I64Xor();
    Function.I64And();
    Function.LocalSet(WasmScratchLocal0);

    for (uint32_t Priority = 0; Priority < 5; ++Priority) {
      const uint64_t HigherOrEqualFlags = (uint64_t {1} << (Priority + 1)) - 1;
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(static_cast<int64_t>(HigherOrEqualFlags));
      Function.I64And();
      Function.I64Eqz();
      Function.I32Eqz();
      Function.If();
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.I64Const(static_cast<int64_t>(HigherOrEqualFlags));
      Function.I64And();
      Function.LocalSet(WasmArithmeticResultLocal);
      Function.End();
    }
  }

  void EmitCommitHalfConversionFlags(LoweringContext& Context) {
    auto& Function = Context.Function;
    EmitFilterHalfConversionFlags(Function);
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal2);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Or();
    Require(Function.I64Store32(MXCSROffset, 2), "Wasm64 could not commit half-conversion MXCSR flags");
    EmitSSEConversionExceptionIf(Context, WasmArithmeticResultLocal);
  }

  uint32_t ValidateHalfConversionSource(const IR::IRListView& IR, IR::OrderedNodeWrapper Source, IR::OpSize SourceElementSize,
                                        uint32_t ActiveLanes, std::string_view Operation) {
    Require(!Source.IsInvalid(), "Wasm64 {} source is invalid", Operation);
    const uint32_t SourceBytes = Source.IsImmediate() ? 16 : static_cast<uint8_t>(IR.GetOp<IR::IROp_Header>(Source)->Size);
    const uint32_t ActiveSourceBytes = ActiveLanes * static_cast<uint8_t>(SourceElementSize);
    Require((SourceElementSize == IR::OpSize::i16Bit || SourceElementSize == IR::OpSize::i32Bit) && SourceBytes >= ActiveSourceBytes &&
              SourceBytes <= 16,
            "Wasm64 {} source must contain {} f16/f32 lanes in a value of at most 128 bits (got {} bytes)", Operation, ActiveLanes,
            SourceBytes);
    return SourceBytes;
  }

  void EmitPackedHalfConversion(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp,
                                const IR::IROp_Vector_FToF* Op) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 half vector conversion supports only 128-bit vectors (got {} bits)",
            static_cast<uint8_t>(IROp->Size) * 8);
    Require(IsHalfSingleConversion(IROp->ElementSize, Op->SrcElementSize),
            "Wasm64 packed half conversion supports only f16<->f32 (dst={} bits, src={} bits)",
            static_cast<uint8_t>(IROp->ElementSize) * 8, static_cast<uint8_t>(Op->SrcElementSize) * 8);
    ValidateHalfConversionSource(Context.IR, Op->Vector, Op->SrcElementSize, 4, "packed half conversion");

    const uint32_t Import = RequireSSEHalfConvertImport(Context);
    const uint32_t Direction = Op->SrcElementSize == IR::OpSize::i16Bit ? HalfToSingleDirection : SingleToHalfDirection;
    const bool DeadResult = IsDeadVectorFloatConvertResult(CodeNode, "Vector_FToF");
    auto& Function = Context.Function;

    // Snapshot input before building a fresh result, so a destination/source
    // alias cannot overwrite later lanes. The 128-bit form has four active
    // lanes; narrowing leaves the high 64 output bits zero.
    EmitFPRValue(Function, Context.IR, Op->Vector);
    Function.LocalSet(WasmSystemVectorLocal);
    EmitHalfConversionRoundingMode(Function);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not snapshot MXCSR before packed half conversion");
    Function.LocalSet(WasmScratchLocal2);
    Function.I64Const(0);
    Function.LocalSet(WasmArithmeticResultLocal);

    if (DeadResult) {
      for (uint32_t Lane = 0; Lane < 4; ++Lane) {
        EmitHalfConversionRuntimeCall(Context, Import, Direction, Lane);
      }
      EmitCommitHalfConversionFlags(Context);
      return;
    }

    Function.V128Const(std::array<uint8_t, 16> {});
    for (uint32_t Lane = 0; Lane < 4; ++Lane) {
      EmitHalfConversionRuntimeCall(Context, Import, Direction, Lane);
      Function.LocalGet(WasmScratchLocal0);
      Function.I32WrapI64();
      if (Direction == HalfToSingleDirection) {
        Require(Function.I32x4ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 could not insert widened f32 lane {}", Lane);
      } else {
        Require(Function.I16x8ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 could not insert narrowed f16 lane {}", Lane);
      }
    }
    Function.LocalSet(WasmSecondaryVectorLocal);

    EmitCommitHalfConversionFlags(Context);
    Function.LocalGet(WasmSecondaryVectorLocal);
    Function.LocalSet(VectorFloatConvertDestinationLocal(CodeNode));
  }

  void EmitScalarHalfConversion(LoweringContext& Context, IR::Ref CodeNode, IR::OpSize DestinationElementSize,
                                IR::OpSize SourceElementSize, IR::OrderedNodeWrapper ScalarSource,
                                const IR::OrderedNodeWrapper* DestinationVector) {
    Require(IsHalfSingleConversion(DestinationElementSize, SourceElementSize),
            "Wasm64 scalar half conversion supports only f16<->f32 (dst={} bits, src={} bits)",
            static_cast<uint8_t>(DestinationElementSize) * 8, static_cast<uint8_t>(SourceElementSize) * 8);
    ValidateHalfConversionSource(Context.IR, ScalarSource, SourceElementSize, 1, "scalar half conversion");

    const uint32_t Import = RequireSSEHalfConvertImport(Context);
    const uint32_t Direction = SourceElementSize == IR::OpSize::i16Bit ? HalfToSingleDirection : SingleToHalfDirection;
    const bool DeadResult = IsDeadVectorFloatConvertResult(CodeNode, DestinationVector ? "VFToFScalarInsert" : "Float_FToF");
    auto& Function = Context.Function;

    EmitFPRValue(Function, Context.IR, ScalarSource);
    Function.LocalSet(WasmSystemVectorLocal);
    if (!DeadResult) {
      if (DestinationVector) {
        if (IsSameOperand(ScalarSource, *DestinationVector)) {
          Function.LocalGet(WasmSystemVectorLocal);
        } else {
          EmitFPRValue(Function, Context.IR, *DestinationVector);
        }
      } else {
        Function.V128Const(std::array<uint8_t, 16> {});
      }
      Function.LocalSet(WasmSecondaryVectorLocal);
    }

    EmitHalfConversionRoundingMode(Function);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not snapshot MXCSR before scalar half conversion");
    Function.LocalSet(WasmScratchLocal2);
    Function.I64Const(0);
    Function.LocalSet(WasmArithmeticResultLocal);

    EmitHalfConversionRuntimeCall(Context, Import, Direction, 0);
    if (!DeadResult) {
      EmitReplaceHalfConversionLane(Function, Direction, 0);
    }
    EmitCommitHalfConversionFlags(Context);
    if (!DeadResult) {
      Function.LocalGet(WasmSecondaryVectorLocal);
      Function.LocalSet(VectorFloatConvertDestinationLocal(CodeNode));
    }
  }

  void EmitMXCSRRC(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(3);
    Function.I64And();
  }

  void EmitIsF64Denormal(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x7ff0000000000000));
    Function.I64And();
    Function.I64Eqz();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x000fffffffffffff));
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();
  }

  void EmitLoadPackedMXCSRControl(CodeEmitter::FunctionEmitter& Function) {
    // Pack RC in bits 0..1, DAZ in bit 2, and FTZ in bit 3 from a single MXCSR load.
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not load MXCSR controls for packed f64-to-f32 conversion");
    Function.LocalTee(WasmScratchLocal1);
    Function.I64Const(13);
    Function.I64ShrU();
    Function.I64Const(3);
    Function.I64And();

    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(6);
    Function.I64ShrU();
    Function.I64Const(1);
    Function.I64And();
    Function.I64Const(2);
    Function.I64Shl();
    Function.I64Or();

    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(15);
    Function.I64ShrU();
    Function.I64Const(1);
    Function.I64And();
    Function.I64Const(3);
    Function.I64Shl();
    Function.I64Or();
    Function.LocalSet(WasmScratchLocal1);
  }

  void EmitStepF32(CodeEmitter::FunctionEmitter& Function, bool TowardPositiveInfinity) {
    // nextUp/nextDown operate on the IEEE encoding. The zero case needs an
    // explicit sign because both +0 and -0 are adjacent to opposite values.
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(INT64_C(0x7fffffff));
    Function.I64And();
    Function.I64Eqz();
    Function.If();
    Function.I64Const(TowardPositiveInfinity ? 1 : INT64_C(0x80000001));
    Function.LocalSet(WasmScratchLocal2);
    Function.Else();

    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(INT64_C(0x80000000));
    Function.I64And();
    Function.I64Eqz();
    Function.If();
    // Positive encodings increase toward +infinity and decrease toward -infinity.
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(TowardPositiveInfinity ? 1 : -1);
    Function.I64Add();
    Function.LocalSet(WasmScratchLocal2);
    Function.Else();
    // Negative encodings run in the opposite direction.
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(TowardPositiveInfinity ? -1 : 1);
    Function.I64Add();
    Function.LocalSet(WasmScratchLocal2);
    Function.End();
    Function.End();
  }

  void EmitAdjustIf(CodeEmitter::FunctionEmitter& Function, bool TowardPositiveInfinity) {
    Function.If();
    EmitStepF32(Function, TowardPositiveInfinity);
    Function.End();
  }

  void EmitOverflowFlagIf(CodeEmitter::FunctionEmitter& Function) {
    // CVTPD2PS raises OE when its selected result is infinity. For a
    // directed-toward-zero result, the conversion also raises OE once the
    // exact input reaches 2^128, even though the returned bits are max-finite.
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(INT64_C(0x7fffffff));
    Function.I64And();
    Function.I64Const(INT64_C(0x7f800000));
    Function.I64Eq();
    Function.If();
    EmitAddStickyFlags(Function, MXCSROflowFlag);
    Function.Else();

    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x7fffffffffffffff));
    Function.I64And();
    Function.I64Const(INT64_C(0x47f0000000000000)); // |f64| >= 2^128
    Function.I64GeU();

    EmitMXCSRRC(Function);
    Function.I64Const(1);
    Function.I64Eq();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x8000000000000000));
    Function.I64And();
    Function.I64Eqz(); // positive input with round-down
    Function.I32And();

    EmitMXCSRRC(Function);
    Function.I64Const(2);
    Function.I64Eq();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x8000000000000000));
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz(); // negative input with round-up
    Function.I32And();
    Function.I32Or();

    EmitMXCSRRC(Function);
    Function.I64Const(3);
    Function.I64Eq();
    Function.I32Or(); // toward-zero applies to either input sign
    Function.I32And();
    Function.If();
    EmitAddStickyFlags(Function, MXCSROflowFlag);
    Function.End();
    Function.End();
  }

  void EmitCorrectRounding(CodeEmitter::FunctionEmitter& Function) {
    // The Wasm demote instruction provides the nearest-even candidate.
    // Directed modes need at most one adjacent f32 step.
    EmitMXCSRRC(Function);
    Function.I64Const(1);
    Function.I64Eq();
    Function.If();
    // Round down when candidate > source.
    EmitSourceF64(Function);
    EmitCandidateF64(Function);
    Function.F64Lt();
    EmitAdjustIf(Function, false);
    Function.Else();
    EmitMXCSRRC(Function);
    Function.I64Const(2);
    Function.I64Eq();
    Function.If();
    // Round up when candidate < source.
    EmitCandidateF64(Function);
    EmitSourceF64(Function);
    Function.F64Lt();
    EmitAdjustIf(Function, true);
    Function.Else();
    EmitMXCSRRC(Function);
    Function.I64Const(3);
    Function.I64Eq();
    Function.If();
    // Toward zero adjusts only when nearest-even rounded away from zero.
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x8000000000000000));
    Function.I64And();
    Function.I64Eqz();
    Function.If();
    EmitSourceF64(Function);
    EmitCandidateF64(Function);
    Function.F64Lt();
    EmitAdjustIf(Function, false);
    Function.Else();
    EmitCandidateF64(Function);
    EmitSourceF64(Function);
    Function.F64Lt();
    EmitAdjustIf(Function, true);
    Function.End();
    Function.End();
    Function.End();
    Function.End();
  }

  void EmitFlushTinyF32If(CodeEmitter::FunctionEmitter& Function) {
    // Native x86 FTZ flushes results from an input below f32 min-normal even
    // when rounding would otherwise produce min-normal. It raises UE|PE for
    // that flush, including an exactly representable f32 subnormal result.
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(8);
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();

    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x7fffffffffffffff));
    Function.I64And();
    Function.I64Const(INT64_C(0x3810000000000000));
    Function.I64LtU();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x7fffffffffffffff));
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();
    Function.I32And();
    Function.If();
    EmitAddStickyFlags(Function, MXCSRUflowFlag | MXCSRPrecisionFlag);
    EmitF64SignAsF32Bits(Function);
    Function.LocalSet(WasmScratchLocal2);
    Function.End();
  }

  void EmitNaNResult(CodeEmitter::FunctionEmitter& Function) {
    // cvtpd2ps preserves the high payload bits and quiets a signalling NaN.
    // Doing this with integer operations avoids Wasm's implementation-defined
    // NaN payload propagation during f64.demote_f64.
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(32);
    Function.I64ShrU();
    Function.I64Const(INT64_C(0x80000000));
    Function.I64And();

    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(29);
    Function.I64ShrU();
    Function.I64Const(INT64_C(0x007fffff));
    Function.I64And();
    Function.I64Const(INT64_C(0x00400000));
    Function.I64Or();
    Function.I64Const(INT64_C(0x7f800000));
    Function.I64Or();
    Function.I64Or();
    Function.LocalSet(WasmScratchLocal2);

    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x0008000000000000));
    Function.I64And();
    Function.I64Eqz();
    Function.If();
    EmitAddStickyFlags(Function, MXCSRInvalidFlag);
    Function.End();
  }

  void EmitFiniteOrInfiniteResult(CodeEmitter::FunctionEmitter& Function) {
    EmitSourceF64(Function);
    Function.F32DemoteF64();
    Function.I32ReinterpretF32();
    Function.I64ExtendI32U();
    Function.LocalSet(WasmScratchLocal2);

    // With underflow unmasked, an exact nonzero tiny conversion also raises
    // UE. Masked underflow retains the usual tiny-and-inexact rule below.
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not load underflow mask for float narrowing");
    Function.I64Const(1U << 11);
    Function.I64And();
    Function.I64Eqz();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x7fffffffffffffff));
    Function.I64And();
    Function.I64Const(INT64_C(0x3810000000000000));
    Function.I64LtU();
    Function.I32And();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x7fffffffffffffff));
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();
    Function.If();
    EmitAddStickyFlags(Function, MXCSRUflowFlag);
    Function.End();

    EmitCandidateF64(Function);
    EmitSourceF64(Function);
    Function.F64Ne();
    Function.If();
    EmitAddStickyFlags(Function, MXCSRPrecisionFlag);

    // x86 marks underflow when the exact finite input is tiny and the result
    // is inexact (tininess is tested before rounding).
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x7fffffffffffffff));
    Function.I64And();
    Function.I64Const(INT64_C(0x3810000000000000)); // |f64| < f32 min-normal
    Function.I64LtU();
    Function.If();
    EmitAddStickyFlags(Function, MXCSRUflowFlag);
    Function.End();

    EmitCorrectRounding(Function);

    EmitOverflowFlagIf(Function);
    Function.End();

    EmitFlushTinyF32If(Function);
  }

  void EmitF64FiniteOrInfiniteResult(CodeEmitter::FunctionEmitter& Function) {
    EmitIsF64Denormal(Function);
    Function.If();
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(4);
    Function.I64And();
    Function.I64Eqz();
    Function.If();
    // With DAZ clear, consuming a denormal f64 sets DE before conversion.
    EmitAddStickyFlags(Function, MXCSRDenormalFlag);
    EmitFiniteOrInfiniteResult(Function);
    Function.Else();
    // With DAZ set, the denormal input is replaced before conversion; there
    // are no DE/PE/UE flags, irrespective of FTZ.
    EmitF64SignAsF32Bits(Function);
    Function.LocalSet(WasmScratchLocal2);
    Function.End();
    Function.Else();
    EmitFiniteOrInfiniteResult(Function);
    Function.End();
  }

  void EmitF64ToF32Lane(CodeEmitter::FunctionEmitter& Function, uint8_t Lane) {
    // Resolve result-exception priority within each lane. An inexact sibling
    // can still contribute PE when this lane's overflow or underflow is
    // unmasked, so preserve the prior lane flags separately on the stack.
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Const(0);
    Function.LocalSet(WasmArithmeticResultLocal);
    Function.LocalGet(WasmSystemVectorLocal);
    Require(Function.I64x2ExtractLane(Lane), "Wasm64 could not extract packed f64 lane {} for narrowing", Lane);
    Function.LocalSet(WasmScratchLocal0);

    // Detect NaN from its raw IEEE fields before any floating conversion.
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x7ff0000000000000));
    Function.I64And();
    Function.I64Const(INT64_C(0x7ff0000000000000));
    Function.I64Eq();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x000fffffffffffff));
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();
    Function.If();
    EmitNaNResult(Function);
    Function.Else();
    EmitF64FiniteOrInfiniteResult(Function);
    Function.End();

    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not load result exception masks for float narrowing");
    Function.I64Const(7);
    Function.I64ShrU();
    Function.I64Const(-1);
    Function.I64Xor();
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64And();
    Function.I64Const(MXCSROflowFlag | MXCSRUflowFlag);
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.If();
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Const(~static_cast<int64_t>(MXCSRPrecisionFlag));
    Function.I64And();
    Function.LocalSet(WasmArithmeticResultLocal);
    Function.End();

    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Or();
    Function.LocalSet(WasmArithmeticResultLocal);
  }

  void EmitCheckDefaultMXCSR(LoweringContext& Context) {
    auto& Function = Context.Function;
    if (Context.HasHoistedDefaultMxcsr) {
      Function.LocalGet(WasmDefaultMxcsrLocal);
      Function.I32WrapI64();
      return;
    }
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR for float convert fast-path");
    Function.I64Const(0xFFC0);
    Function.I64And();
    Function.I64Const(0x1F80);
    Function.I64Eq();
  }

  void EmitF64ToF32(LoweringContext& Context, IR::Ref CodeNode, IR::OrderedNodeWrapper Source) {
    auto& Function = Context.Function;
    constexpr uint32_t ResultLocal = WasmSecondaryVectorLocal;
    const bool DeadResult = IsDeadVectorFloatConvertResult(CodeNode, "Vector_FToF");

    if (Context.SystemImports && Context.SystemImports->NativeFloatMath) {
      if (!DeadResult) {
        EmitFPRValue(Function, Context.IR, Source);
        Function.F32x4DemoteF64x2Zero();
        Function.LocalSet(VectorFloatConvertDestinationLocal(CodeNode));
      }
      return;
    }

    // Snapshot before writing the result: post-RA allocation can alias both
    // the source and destination FPR locals.
    EmitFPRValue(Function, Context.IR, Source);
    Function.LocalSet(WasmSystemVectorLocal);

    EmitCheckDefaultMXCSR(Context);
    Function.IfLikely();
    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      Function.F32x4DemoteF64x2Zero();
      Function.LocalSet(VectorFloatConvertDestinationLocal(CodeNode));
    }
    Function.Else();
    // x86 cvtpd2ps under MXCSR=0x9FC0 applies DAZ to f64 inputs and FTZ to f32 outputs.
    EmitCheckFtzDazMXCSR(Context);
    Function.IfLikely();
    if (!DeadResult) {
      EmitFlushSubnormalsToZero(Function, WasmSystemVectorLocal, false);
      Function.F32x4DemoteF64x2Zero();
      Function.LocalSet(WasmSecondaryVectorLocal);
      EmitFlushSubnormalsToZero(Function, WasmSecondaryVectorLocal, true);
      Function.LocalSet(VectorFloatConvertDestinationLocal(CodeNode));
    }
    Function.Else();

    EmitLoadPackedMXCSRControl(Function);
    Function.I64Const(0);
    Function.LocalSet(WasmArithmeticResultLocal);

    if (DeadResult) {
      for (uint8_t Lane = 0; Lane < 2; ++Lane) {
        EmitF64ToF32Lane(Function, Lane);
      }
      EmitSSEConversionStatusAndExceptionIf(Context, WasmArithmeticResultLocal);
    } else {
      Function.V128Const(std::array<uint8_t, 16> {});
      for (uint8_t Lane = 0; Lane < 2; ++Lane) {
        EmitF64ToF32Lane(Function, Lane);
        Function.LocalGet(WasmScratchLocal2);
        Function.I32WrapI64();
        Require(Function.I32x4ReplaceLane(Lane), "Wasm64 could not replace narrowed f32 lane {}", Lane);
      }
      Function.LocalSet(ResultLocal);

      // Merge newly raised status with pre-existing sticky bits without
      // disturbing MXCSR controls (including RC).
      // Keep the architectural destination unchanged if this conversion raises
      // an unmasked SIMD exception. The result is committed only after the fault
      // check returns normally.
      EmitSSEConversionStatusAndExceptionIf(Context, WasmArithmeticResultLocal);
      Function.LocalGet(ResultLocal);
      Function.LocalSet(VectorFloatConvertDestinationLocal(CodeNode));
    }
    Function.End();
    Function.End();
  }

  void EmitF32Promote(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal0);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    Function.F64PromoteF32();
    Function.I64ReinterpretF64();
    Function.LocalSet(WasmScratchLocal2);
  }

  void EmitF32NaNResult(CodeEmitter::FunctionEmitter& Function) {
    // Widen the source payload in place and quiet signalling NaNs. This
    // avoids implementation-specific NaN payload propagation by Wasm.
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(31);
    Function.I64ShrU();
    Function.I64Const(1);
    Function.I64And();
    Function.I64Const(63);
    Function.I64Shl();

    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x007fffff));
    Function.I64And();
    Function.I64Const(29);
    Function.I64Shl();
    Function.I64Const(INT64_C(0x0008000000000000));
    Function.I64Or();
    Function.I64Const(INT64_C(0x7ff0000000000000));
    Function.I64Or();
    Function.I64Or();
    Function.LocalSet(WasmScratchLocal2);

    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x00400000));
    Function.I64And();
    Function.I64Eqz();
    Function.If();
    EmitAddStickyFlags(Function, MXCSRInvalidFlag);
    Function.End();
  }

  void EmitF32DenormalResult(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Eqz();
    Function.If();
    EmitAddStickyFlags(Function, MXCSRDenormalFlag);
    EmitF32Promote(Function);
    Function.Else();
    // DAZ turns a denormal input into a signed zero and suppresses DE.
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x80000000));
    Function.I64And();
    Function.I64Const(32);
    Function.I64Shl();
    Function.LocalSet(WasmScratchLocal2);
    Function.End();
  }

  void EmitF32FiniteOrInfiniteResult(CodeEmitter::FunctionEmitter& Function) {
    // A denormal operand has exponent zero and a nonzero fraction.
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x7f800000));
    Function.I64And();
    Function.I64Eqz();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x007fffff));
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();
    Function.If();
    EmitF32DenormalResult(Function);
    Function.Else();
    EmitF32Promote(Function);
    Function.End();
  }

  void EmitF32ToF64Lane(CodeEmitter::FunctionEmitter& Function, uint8_t Lane) {
    Function.LocalGet(WasmSystemVectorLocal);
    Require(Function.I32x4ExtractLane(Lane), "Wasm64 could not extract packed f32 lane {} for widening", Lane);
    Function.I64ExtendI32U();
    Function.LocalSet(WasmScratchLocal0);

    // Detect NaN before Wasm's floating conversion so the guest payload bits
    // are copied explicitly and signalling NaNs update MXCSR.IE.
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x7f800000));
    Function.I64And();
    Function.I64Const(INT64_C(0x7f800000));
    Function.I64Eq();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(INT64_C(0x007fffff));
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();
    Function.If();
    EmitF32NaNResult(Function);
    Function.Else();
    EmitF32FiniteOrInfiniteResult(Function);
    Function.End();
  }

  void EmitF32ToF64(LoweringContext& Context, IR::Ref CodeNode, IR::OrderedNodeWrapper Source) {
    auto& Function = Context.Function;
    constexpr uint32_t ResultLocal = WasmSecondaryVectorLocal;
    const bool DeadResult = IsDeadVectorFloatConvertResult(CodeNode, "Vector_FToF");

    if (Context.SystemImports && Context.SystemImports->NativeFloatMath) {
      if (!DeadResult) {
        EmitFPRValue(Function, Context.IR, Source);
        Function.F64x2PromoteLowF32x4();
        Function.LocalSet(VectorFloatConvertDestinationLocal(CodeNode));
      }
      return;
    }

    // Preserve both input lanes before writing the result in case post-RA
    // allocation aliases the source and destination FPRs.
    EmitFPRValue(Function, Context.IR, Source);
    Function.LocalSet(WasmSystemVectorLocal);

    EmitCheckDefaultMXCSR(Context);
    Function.IfLikely();
    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      Function.F64x2PromoteLowF32x4();
      Function.LocalSet(VectorFloatConvertDestinationLocal(CodeNode));
    }
    Function.Else();
    // x86 cvtps2pd under MXCSR=0x9FC0 applies DAZ to f32 inputs (promoted f64 outputs are never subnormal).
    EmitCheckFtzDazMXCSR(Context);
    Function.IfLikely();
    if (!DeadResult) {
      EmitFlushSubnormalsToZero(Function, WasmSystemVectorLocal, true);
      Function.F64x2PromoteLowF32x4();
      Function.LocalSet(VectorFloatConvertDestinationLocal(CodeNode));
    }
    Function.Else();

    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not load MXCSR for packed f32-to-f64 conversion");
    Function.I64Const(6);
    Function.I64ShrU();
    Function.I64Const(1);
    Function.I64And();
    Function.LocalSet(WasmScratchLocal1);
    Function.I64Const(0);
    Function.LocalSet(WasmArithmeticResultLocal);

    if (DeadResult) {
      for (uint8_t Lane = 0; Lane < 2; ++Lane) {
        EmitF32ToF64Lane(Function, Lane);
      }
      EmitSSEConversionStatusAndExceptionIf(Context, WasmArithmeticResultLocal);
    } else {
      Function.V128Const(std::array<uint8_t, 16> {});
      for (uint8_t Lane = 0; Lane < 2; ++Lane) {
        EmitF32ToF64Lane(Function, Lane);
        Function.LocalGet(WasmScratchLocal2);
        Require(Function.I64x2ReplaceLane(Lane), "Wasm64 could not replace widened f64 lane {}", Lane);
      }
      Function.LocalSet(ResultLocal);

      // Only sticky exception bits are changed; control bits are retained.
      EmitSSEConversionStatusAndExceptionIf(Context, WasmArithmeticResultLocal);
      Function.LocalGet(ResultLocal);
      Function.LocalSet(VectorFloatConvertDestinationLocal(CodeNode));
    }
    Function.End();
    Function.End();
  }

  void EmitScalarFloatWidthConversionImpl(LoweringContext& Context, IR::Ref CodeNode, IR::OpSize DestinationElementSize, IR::OpSize SourceElementSize,
                                          IR::OrderedNodeWrapper ScalarSource, const IR::OrderedNodeWrapper* DestinationVector) {
    if (IsHalfSingleConversion(DestinationElementSize, SourceElementSize)) {
      EmitScalarHalfConversion(Context, CodeNode, DestinationElementSize, SourceElementSize, ScalarSource, DestinationVector);
      return;
    }

    Require((DestinationElementSize == IR::OpSize::i32Bit || DestinationElementSize == IR::OpSize::i64Bit) &&
              (SourceElementSize == IR::OpSize::i32Bit || SourceElementSize == IR::OpSize::i64Bit),
            "Wasm64 scalar float width conversion supports only f32/f64 elements (dst={} bits, src={} bits)",
            static_cast<uint8_t>(DestinationElementSize) * 8, static_cast<uint8_t>(SourceElementSize) * 8);

    auto& Function = Context.Function;
    const std::string_view Operation = DestinationVector ? "VFToFScalarInsert" : "Float_FToF";
    const bool DeadResult = IsDeadVectorFloatConvertResult(CodeNode, Operation);
    if (DestinationElementSize == SourceElementSize) {
      if (DeadResult) {
        return;
      }
      if (DestinationVector && IsSameOperand(ScalarSource, *DestinationVector)) {
        EmitFPRValue(Function, Context.IR, ScalarSource);
        Function.LocalSet(VectorFloatConvertDestinationLocal(CodeNode));
        return;
      }
    }

    // Snapshot the scalar source before writing any result. Post-RA allocation
    // may alias the source and destination FPR locals.
    EmitFPRValue(Function, Context.IR, ScalarSource);
    Function.LocalSet(WasmSystemVectorLocal);

    // VFToFScalarInsert preserves the original vector's non-scalar lanes.
    // Float_FToF has scalar-result semantics, so its unused upper bits start
    // clear.
    if (!DeadResult) {
      if (DestinationVector) {
        if (IsSameOperand(ScalarSource, *DestinationVector)) {
          Function.LocalGet(WasmSystemVectorLocal);
        } else {
          EmitFPRValue(Function, Context.IR, *DestinationVector);
        }
      } else {
        Function.V128Const(std::array<uint8_t, 16> {});
      }
      Function.LocalSet(WasmSecondaryVectorLocal);
    }

    if (DestinationElementSize == SourceElementSize) {
      // Same-width conversions are exact bit copies and do not consult or
      // modify MXCSR, including for signaling NaNs.
      Function.LocalGet(WasmSecondaryVectorLocal);
      Function.LocalGet(WasmSystemVectorLocal);
      if (SourceElementSize == IR::OpSize::i32Bit) {
        Require(Function.I32x4ExtractLane(0), "Wasm64 could not extract same-width scalar f32 bits");
        Require(Function.I32x4ReplaceLane(0), "Wasm64 could not insert same-width scalar f32 bits");
      } else {
        Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract same-width scalar f64 bits");
        Require(Function.I64x2ReplaceLane(0), "Wasm64 could not insert same-width scalar f64 bits");
      }
      Function.LocalSet(VectorFloatConvertDestinationLocal(CodeNode));
      return;
    }

    auto EmitFastScalarBody = [&]() {
      if (DeadResult) {
        return;
      }
      Function.LocalGet(WasmSecondaryVectorLocal);
      Function.LocalGet(WasmSystemVectorLocal);
      if (SourceElementSize == IR::OpSize::i64Bit) {
        Require(Function.F64x2ExtractLane(0), "Wasm64 could not extract fast scalar f64->f32 source");
        Function.F32DemoteF64();
        Require(Function.F32x4ReplaceLane(0), "Wasm64 could not insert fast scalar f64->f32 result");
      } else {
        Require(Function.F32x4ExtractLane(0), "Wasm64 could not extract fast scalar f32->f64 source");
        Function.F64PromoteF32();
        Require(Function.F64x2ReplaceLane(0), "Wasm64 could not insert fast scalar f32->f64 result");
      }
      Function.LocalSet(VectorFloatConvertDestinationLocal(CodeNode));
    };

    if (Context.SystemImports && Context.SystemImports->NativeFloatMath) {
      EmitFastScalarBody();
      return;
    }

    EmitCheckDefaultMXCSR(Context);
    Function.IfLikely();
    EmitFastScalarBody();
    Function.Else();
    // x86 cvtsd2ss under MXCSR=0x9FC0 applies DAZ to f64 input + FTZ to f32 output;
    // cvtss2sd applies DAZ to f32 input (promoted f64 output is never subnormal).
    EmitCheckFtzDazMXCSR(Context);
    Function.IfLikely();
    if (!DeadResult) {
      if (SourceElementSize == IR::OpSize::i64Bit) {
        Function.LocalGet(WasmSecondaryVectorLocal);
        EmitFlushSubnormalsToZero(Function, WasmSystemVectorLocal, false);
        Require(Function.F64x2ExtractLane(0), "Wasm64 could not extract DAZ scalar f64->f32 source");
        Function.F32DemoteF64();
        Function.I32ReinterpretF32();
        Function.I32x4Splat();
        Function.LocalSet(WasmSystemVectorLocal);
        EmitFlushSubnormalsToZero(Function, WasmSystemVectorLocal, true);
        Require(Function.F32x4ExtractLane(0), "Wasm64 could not extract FTZ scalar f64->f32 result");
        Require(Function.F32x4ReplaceLane(0), "Wasm64 could not insert FTZ/DAZ scalar f64->f32 result");
      } else {
        Function.LocalGet(WasmSecondaryVectorLocal);
        EmitFlushSubnormalsToZero(Function, WasmSystemVectorLocal, true);
        Require(Function.F32x4ExtractLane(0), "Wasm64 could not extract DAZ scalar f32->f64 source");
        Function.F64PromoteF32();
        Require(Function.F64x2ReplaceLane(0), "Wasm64 could not insert DAZ scalar f32->f64 result");
      }
      Function.LocalSet(VectorFloatConvertDestinationLocal(CodeNode));
    }
    Function.Else();

    Function.I64Const(0);
    Function.LocalSet(WasmArithmeticResultLocal);

    if (SourceElementSize == IR::OpSize::i64Bit) {
      // CVTSD2SS follows MXCSR.RC and handles NaNs, denormals, FTZ, and all
      // conversion status bits through the same raw-bit algorithm as CVTPD2PS.
      EmitLoadPackedMXCSRControl(Function);
      EmitF64ToF32Lane(Function, 0);
    } else {
      // CVTSS2SD is exact for finite values but still observes DAZ, raises DE
      // when appropriate, and quiets signaling NaNs through the vector helper.
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load32U(MXCSROffset), "Wasm64 could not load MXCSR DAZ for scalar f32-to-f64 conversion");
      Function.I64Const(6);
      Function.I64ShrU();
      Function.I64Const(1);
      Function.I64And();
      Function.LocalSet(WasmScratchLocal1);
      EmitF32ToF64Lane(Function, 0);
    }

    // Merge only this conversion's flags into the sticky status, then deliver
    // an unmasked #XM before changing the architectural destination.
    EmitSSEConversionStatusAndExceptionIf(Context, WasmArithmeticResultLocal);

    if (!DeadResult) {
      Function.LocalGet(WasmSecondaryVectorLocal);
      Function.LocalGet(WasmScratchLocal2);
      if (DestinationElementSize == IR::OpSize::i32Bit) {
        Function.I32WrapI64();
        Require(Function.I32x4ReplaceLane(0), "Wasm64 could not insert scalar f32 conversion result");
      } else {
        Require(Function.I64x2ReplaceLane(0), "Wasm64 could not insert scalar f64 conversion result");
      }
      Function.LocalSet(VectorFloatConvertDestinationLocal(CodeNode));
    }
    Function.End();
    Function.End();
  }

  void EmitScalarSoftFloatWidthConversion(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Float_FToF* Op) {
    const IR::OpSize DestinationElementSize = Op->Header.Size;
    const IR::OpSize SourceElementSize = Op->SrcElementSize;
    Require((DestinationElementSize == IR::OpSize::i32Bit || DestinationElementSize == IR::OpSize::i64Bit) &&
              (SourceElementSize == IR::OpSize::i32Bit || SourceElementSize == IR::OpSize::i64Bit),
            "Wasm64 reduced x87 Float_FToF supports only f32/f64 elements (dst={} bits, src={} bits)",
            static_cast<uint8_t>(DestinationElementSize) * 8, static_cast<uint8_t>(SourceElementSize) * 8);
    Require(Context.SystemImports != nullptr && Context.SystemImports->SoftFloatConvert.has_value(), "Wasm64 reduced x87 Float_FToF has no "
                                                                                                     "SoftFloatConvert import");

    const auto FromConversion =
      SourceElementSize == IR::OpSize::i32Bit ? WasmSoftFloatConversion::FromFloat32 : WasmSoftFloatConversion::FromFloat64;
    const auto ToConversion = DestinationElementSize == IR::OpSize::i32Bit ? WasmSoftFloatConversion::ToFloat32 : WasmSoftFloatConversion::ToFloat64;
    auto& Function = Context.Function;

    // Preserve the source across the materialize/restore boundary, including
    // when post-RA assigned the destination to the same FPR local.
    EmitFPRValue(Function, Context.IR, Op->Scalar);
    Function.LocalSet(WasmSystemVectorLocal);

    EmitMaterializeGuestRegisters(Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Function);
    EmitBeginForeignCall(Function);
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(FromConversion));
    Function.LocalGet(WasmSystemVectorLocal);
    Context.CallImport(*Context.SystemImports->SoftFloatConvert);
    Function.LocalSet(WasmSystemVectorLocal);
    EmitFinishPureForeignCall(Function);

    EmitMaterializeGuestRegisters(Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Function);
    EmitBeginForeignCall(Function);
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(ToConversion));
    Function.LocalGet(WasmSystemVectorLocal);
    Context.CallImport(*Context.SystemImports->SoftFloatConvert);
    Function.LocalSet(WasmSystemVectorLocal);
    EmitFinishPureForeignCall(Function);

    // The helper returns a scalar padded vector, but reconstruct lane zero
    // explicitly so the IR's zero-upper-bits result rule is evident here.
    if (!IsDeadVectorFloatConvertResult(CodeNode, "Float_FToF")) {
      Function.V128Const(std::array<uint8_t, 16> {});
      Function.LocalGet(WasmSystemVectorLocal);
      if (DestinationElementSize == IR::OpSize::i32Bit) {
        Require(Function.I32x4ExtractLane(0), "Wasm64 could not extract reduced x87 f32 conversion result");
        Require(Function.I32x4ReplaceLane(0), "Wasm64 could not insert reduced x87 f32 conversion result");
      } else {
        Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract reduced x87 f64 conversion result");
        Require(Function.I64x2ReplaceLane(0), "Wasm64 could not insert reduced x87 f64 conversion result");
      }
      Function.LocalSet(VectorFloatConvertDestinationLocal(CodeNode));
    }
  }
} // namespace

void EmitSSEConvertF32ToF64Lane(CodeEmitter::FunctionEmitter& Function, uint8_t Lane) {
  Require(Lane < 4, "Wasm64 f32-to-f64 lane {} is out of range", Lane);
  // Caller snapshots the source vector in WasmSystemVectorLocal, sets the DAZ
  // boolean in WasmScratchLocal1, and accumulates newly raised flags in
  // WasmArithmeticResultLocal. The result bits are returned in WasmScratchLocal2.
  EmitF32ToF64Lane(Function, Lane);
}

void EmitScalarFloatWidthConversion(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, const IR::IROp_VFToFScalarInsert* Op) {
  Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 scalar float width conversion supports only 128-bit vectors (got {} bits)",
          static_cast<uint8_t>(IROp->Size) * 8);
  EmitScalarFloatWidthConversionImpl(Context, CodeNode, IROp->ElementSize, Op->SrcElementSize, Op->Vector2, &Op->Vector1);
}

void EmitScalarFloatConvert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Op = Context.IR.GetOp<IR::IROp_Float_FToF>(CodeNode);
  if (Op->SSEInstruction && IsHalfSingleConversion(IROp->Size, Op->SrcElementSize)) {
    EmitScalarHalfConversion(Context, CodeNode, IROp->Size, Op->SrcElementSize, Op->Scalar, nullptr);
    return;
  }

  Require(IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit,
          "Wasm64 Float_FToF supports only f32/f64 destinations (got {} bits)", static_cast<uint8_t>(IROp->Size) * 8);
  if (Op->SSEInstruction) {
    EmitScalarFloatWidthConversionImpl(Context, CodeNode, IROp->Size, Op->SrcElementSize, Op->Scalar, nullptr);
  } else {
    EmitScalarSoftFloatWidthConversion(Context, CodeNode, Op);
  }
}

void EmitVectorFloatConvert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 Vector_FToF supports only 128-bit vectors (got {} bits)",
          static_cast<uint8_t>(IROp->Size) * 8);

  const IR::OpSize DestinationElementSize = IROp->ElementSize;
  const auto* Op = Context.IR.GetOp<IR::IROp_Vector_FToF>(CodeNode);
  const IR::OpSize SourceElementSize = Op->SrcElementSize;

  if (IsHalfSingleConversion(DestinationElementSize, SourceElementSize)) {
    EmitPackedHalfConversion(Context, CodeNode, IROp, Op);
    return;
  }

  Require((DestinationElementSize == IR::OpSize::i32Bit || DestinationElementSize == IR::OpSize::i64Bit) &&
            (SourceElementSize == IR::OpSize::i32Bit || SourceElementSize == IR::OpSize::i64Bit),
          "Wasm64 Vector_FToF supports only f32/f64 elements (dst={} bits, src={} bits)", static_cast<uint8_t>(DestinationElementSize) * 8,
          static_cast<uint8_t>(SourceElementSize) * 8);

  const uint32_t SourceBytes = Op->Vector.IsImmediate() ? 16 : static_cast<uint8_t>(Context.IR.GetOp<IR::IROp_Header>(Op->Vector)->Size);
  const uint32_t RequiredSourceBytes = 2 * static_cast<uint8_t>(SourceElementSize);
  Require(SourceBytes >= RequiredSourceBytes && SourceBytes <= 16,
          "Wasm64 Vector_FToF source must contain two lanes in a 64/128-bit value (got {} bytes, need at least {})", SourceBytes,
          RequiredSourceBytes);

  if (DestinationElementSize == IR::OpSize::i64Bit && SourceElementSize == IR::OpSize::i32Bit) {
    // Convert the two low f32 lanes with NaN payload, DAZ, and denormal status
    // semantics matching packed CVTPS2PD.
    EmitF32ToF64(Context, CodeNode, Op->Vector);
    return;
  } else if (DestinationElementSize == IR::OpSize::i32Bit && SourceElementSize == IR::OpSize::i64Bit) {
    // Convert both f64 lanes under guest MXCSR.RC, preserving source payloads
    // for NaNs and accumulating masked exception status.
    EmitF64ToF32(Context, CodeNode, Op->Vector);
    return;
  } else {
    Require(false, "Wasm64 Vector_FToF supports only f32<->f64 conversion (dst={} bits, src={} bits)",
            static_cast<uint8_t>(DestinationElementSize) * 8, static_cast<uint8_t>(SourceElementSize) * 8);
  }
}
} // namespace FEXCore::CPU::Wasm64
