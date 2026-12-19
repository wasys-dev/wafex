// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "Interface/Core/Helpers/SSEFloat.h"
#include "SSEExceptionOps.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> ZeroVector {};
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);

  bool IsDeadVectorFloatReductionResult(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  uint32_t VectorFloatReductionDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(!Destination.IsInvalid(), "Wasm64 vector float reduction has an invalid destination register");
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 vector float "
                                                                                                                 "reduction result must "
                                                                                                                 "use an allocated or "
                                                                                                                 "fixed FPR local");
    return LocalForRegister(Destination);
  }

  void EmitFloatReductionOperand(LoweringContext& Context, IR::OrderedNodeWrapper Value, IR::OpSize ConsumerSize, const char* Operation) {
    if (ConsumerSize == IR::OpSize::i128Bit) {
      EmitVectorValue(Context.Function, Context.IR, Value, Context.GuestEntry);
      return;
    }

    Require(ConsumerSize == IR::OpSize::i64Bit, "Wasm64 {} has an unsupported vector consumer size", Operation);
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector SSA operand", Operation);
    if (!Value.IsImmediate()) {
      const IR::OpSize SourceSize = Context.IR.GetOp<IR::IROp_Header>(Value)->Size;
      Require(SourceSize == IR::OpSize::i64Bit || SourceSize == IR::OpSize::i128Bit,
              "Wasm64 {} 64-bit vector source must be typed 64/128 bits (got {})", Operation, static_cast<uint8_t>(SourceSize) * 8);
    }

    // MMX sources use only the low qword; callers extract only low lanes, so no
    // upper-64 mask is needed here.
    EmitFPRValue(Context.Function, Context.IR, Value);
  }

  void EmitF32LaneAdd(LoweringContext& Context, IR::OrderedNodeWrapper LHS, uint32_t LHSLane, IR::OrderedNodeWrapper RHS, uint32_t RHSLane,
                      IR::OpSize ConsumerSize, const char* Operation) {
    auto& Function = Context.Function;
    EmitFloatReductionOperand(Context, LHS, ConsumerSize, Operation);
    Require(Function.I32x4ExtractLane(LHSLane), "Wasm64 {} could not extract f32 lane {}", Operation, LHSLane);
    Function.F32ReinterpretI32();
    EmitFloatReductionOperand(Context, RHS, ConsumerSize, Operation);
    Require(Function.I32x4ExtractLane(RHSLane), "Wasm64 {} could not extract f32 lane {}", Operation, RHSLane);
    Function.F32ReinterpretI32();
    Function.F32Add();
  }

  void EmitF64LaneAdd(LoweringContext& Context, IR::OrderedNodeWrapper LHS, uint32_t LHSLane, IR::OrderedNodeWrapper RHS, uint32_t RHSLane,
                      IR::OpSize ConsumerSize, const char* Operation) {
    auto& Function = Context.Function;
    EmitFloatReductionOperand(Context, LHS, ConsumerSize, Operation);
    Require(Function.I64x2ExtractLane(LHSLane), "Wasm64 {} could not extract f64 lane {}", Operation, LHSLane);
    Function.F64ReinterpretI64();
    EmitFloatReductionOperand(Context, RHS, ConsumerSize, Operation);
    Require(Function.I64x2ExtractLane(RHSLane), "Wasm64 {} could not extract f64 lane {}", Operation, RHSLane);
    Function.F64ReinterpretI64();
    Function.F64Add();
  }

  void ReplaceF32ResultLane(CodeEmitter::FunctionEmitter& Function, uint32_t Lane, const char* Operation) {
    Function.I32ReinterpretF32();
    Require(Function.I32x4ReplaceLane(Lane), "Wasm64 {} could not insert f32 result lane {}", Operation, Lane);
  }

  void ReplaceF64ResultLane(CodeEmitter::FunctionEmitter& Function, uint32_t Lane, const char* Operation) {
    Function.I64ReinterpretF64();
    Require(Function.I64x2ReplaceLane(Lane), "Wasm64 {} could not insert f64 result lane {}", Operation, Lane);
  }

  uint32_t RequireSSEFloatImport(LoweringContext& Context, bool IsF32, const char* Operation) {
    Require(Context.SystemImports != nullptr, "Wasm64 {} has no system import table", Operation);
    const auto& Import = IsF32 ? Context.SystemImports->SSEFloat32 : Context.SystemImports->SSEFloat64;
    Require(Import.has_value(), "Wasm64 {} has no SSE {} runtime import", Operation, IsF32 ? "f32" : "f64");
    return *Import;
  }

  void EmitReductionLaneBits(LoweringContext& Context, IR::OrderedNodeWrapper Vector, uint32_t Lane, bool IsF32, const char* Operation) {
    EmitFloatReductionOperand(Context, Vector, IR::OpSize::i128Bit, Operation);
    if (IsF32) {
      Require(Context.Function.I32x4ExtractLane(static_cast<uint8_t>(Lane)), "Wasm64 {} could not extract f32 lane {}", Operation, Lane);
      Context.Function.I64ExtendI32U();
    } else {
      Require(Context.Function.I64x2ExtractLane(static_cast<uint8_t>(Lane)), "Wasm64 {} could not extract f64 lane {}", Operation, Lane);
    }
  }

  void EmitCandidateLaneBits(CodeEmitter::FunctionEmitter& Function, uint32_t Lane, bool IsF32, const char* Operation) {
    Function.LocalGet(WasmSystemVectorLocal);
    if (IsF32) {
      Require(Function.I32x4ExtractLane(static_cast<uint8_t>(Lane)), "Wasm64 {} could not extract intermediate f32 lane {}", Operation, Lane);
      Function.I64ExtendI32U();
    } else {
      Require(Function.I64x2ExtractLane(static_cast<uint8_t>(Lane)), "Wasm64 {} could not extract intermediate f64 lane {}", Operation, Lane);
    }
  }

  void EmitUpdateReductionResultLane(CodeEmitter::FunctionEmitter& Function, uint32_t Lane, bool IsF32, const char* Operation) {
    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalGet(WasmArithmeticResultLocal);
    if (IsF32) {
      Function.I32WrapI64();
      Require(Function.I32x4ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 {} could not update f32 result lane {}", Operation, Lane);
    } else {
      Require(Function.I64x2ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 {} could not update f64 result lane {}", Operation, Lane);
    }
    Function.LocalSet(WasmSystemVectorLocal);
  }

  void EmitBeginSSEFloatReduction(LoweringContext& Context, const char* Operation) {
    auto& Function = Context.Function;
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 {} could not snapshot MXCSR", Operation);
    Function.LocalSet(WasmScratchLocal2);

    // Scalar helpers update MXCSR as they run. Keep one instruction-local flag
    // union on the Wasm stack and restore the original control/status word
    // after each helper; the union is committed once after all sub-adds.
    Function.I64Const(0);
  }

  template<typename EmitLeft, typename EmitRight>
  void EmitSSEFloatReductionAdd(LoweringContext& Context, uint32_t Import, const char* Operation, EmitLeft&& EmitLeftOperand,
                                EmitRight&& EmitRightOperand, bool CaptureResult) {
    auto& Function = Context.Function;
    EmitMaterializeGuestRegisters(Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Function);
    EmitBeginForeignCall(Function);
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(WasmSSEOperation::Add));
    EmitLeftOperand();
    EmitRightOperand();
    Context.CallImport(Import);
    Function.LocalSet(WasmSecondaryVectorLocal);
    EmitFinishPureForeignCall(Function);

    // The helper has already ORed this sub-operation's flags into MXCSR. The
    // generation check above returns early if a signal restored the context;
    // otherwise reset the word so the next constituent add sees the same
    // instruction-entry control bits and only its own new exceptions.
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal2);
    Require(Function.I64Store32(MXCSROffset, 2), "Wasm64 {} could not restore MXCSR between reduction adds", Operation);

    if (CaptureResult) {
      Function.LocalGet(WasmSecondaryVectorLocal);
      Require(Function.I64x2ExtractLane(0), "Wasm64 {} could not extract an SSE reduction result", Operation);
      Function.LocalSet(WasmArithmeticResultLocal);
    }
    Function.LocalGet(WasmSecondaryVectorLocal);
    Require(Function.I64x2ExtractLane(1), "Wasm64 {} could not extract SSE reduction flags", Operation);
    Function.I64Or();
  }

  void EmitFilterSSEFloatReductionFlags(CodeEmitter::FunctionEmitter& Function) {
    // Unmasked operand exceptions (IE/DE) suppress result exceptions across
    // the instruction.
    // Each scalar helper already resolves its own result-exception priority;
    // do not compare result flags from different lanes against each other.
    Function.LocalGet(WasmScratchLocal1);
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(3 << 7);
    Function.I64And();
    Function.I64Const(7);
    Function.I64ShrU();
    Function.I64Const(3);
    Function.I64Xor();
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.If();
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(static_cast<int64_t>(~uint64_t {0x38}));
    Function.I64And();
    Function.LocalSet(WasmScratchLocal1);
    Function.End();
  }

  void EmitCommitSSEFloatReduction(LoweringContext& Context, const char* Operation) {
    auto& Function = Context.Function;
    Function.LocalSet(WasmScratchLocal1);
    EmitFilterSSEFloatReductionFlags(Function);
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal2);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Or();
    Require(Function.I64Store32(MXCSROffset, 2), "Wasm64 {} could not commit reduction MXCSR flags", Operation);
    EmitSSEArithmeticExceptionIf(Context, WasmScratchLocal1);
  }

  void EmitCheckDefaultMXCSR(LoweringContext& Context) {
    auto& Function = Context.Function;
    if (Context.HasHoistedDefaultMxcsr) {
      Function.LocalGet(WasmDefaultMxcsrLocal);
      Function.I32WrapI64();
      return;
    }
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR for vector float reduction fast-path");
    Function.I64Const(0xFFC0);
    Function.I64And();
    Function.I64Const(0x1F80);
    Function.I64Eq();
  }

  void EmitVectorFloatAddPSSE(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, const IR::IROp_VFAddP* Op) {
    const bool IsF32 = IROp->ElementSize == IR::OpSize::i32Bit;
    const uint32_t Import = RequireSSEFloatImport(Context, IsF32, "VFAddP");
    const bool DeadResult = IsDeadVectorFloatReductionResult(CodeNode, "VFAddP");
    auto& Function = Context.Function;

    auto EmitFastBody = [&]() {
      if (DeadResult) {
        return;
      }
      EmitVectorValue(Function, Context.IR, Op->VectorLower, Context.GuestEntry);
      Function.LocalSet(WasmSystemVectorLocal);
      EmitVectorValue(Function, Context.IR, Op->VectorUpper, Context.GuestEntry);
      Function.LocalSet(WasmSecondaryVectorLocal);

      if (IsF32) {
        static constexpr std::array<uint8_t, 16> EvenF32 {0, 1, 2, 3, 8, 9, 10, 11, 16, 17, 18, 19, 24, 25, 26, 27};
        static constexpr std::array<uint8_t, 16> OddF32 {4, 5, 6, 7, 12, 13, 14, 15, 20, 21, 22, 23, 28, 29, 30, 31};
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmSecondaryVectorLocal);
        Function.I8x16Shuffle(EvenF32);
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmSecondaryVectorLocal);
        Function.I8x16Shuffle(OddF32);
        Function.F32x4Add();
      } else {
        static constexpr std::array<uint8_t, 16> EvenF64 {0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23};
        static constexpr std::array<uint8_t, 16> OddF64 {8, 9, 10, 11, 12, 13, 14, 15, 24, 25, 26, 27, 28, 29, 30, 31};
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmSecondaryVectorLocal);
        Function.I8x16Shuffle(EvenF64);
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmSecondaryVectorLocal);
        Function.I8x16Shuffle(OddF64);
        Function.F64x2Add();
      }
      Function.LocalSet(VectorFloatReductionDestinationLocal(CodeNode));
    };

    if (Context.SystemImports && Context.SystemImports->NativeFloatMath) {
      EmitFastBody();
      return;
    }

    EmitCheckDefaultMXCSR(Context);
    Function.IfLikely();
    EmitFastBody();
    Function.Else();
    // x86 haddps/haddpd under MXCSR=0x9FC0 apply DAZ to inputs and FTZ to outputs.
    EmitCheckFtzDazMXCSR(Context);
    Function.IfLikely();
    if (!DeadResult) {
      EmitVectorValue(Function, Context.IR, Op->VectorLower, Context.GuestEntry);
      Function.LocalSet(WasmSystemVectorLocal);
      EmitVectorValue(Function, Context.IR, Op->VectorUpper, Context.GuestEntry);
      Function.LocalSet(WasmSecondaryVectorLocal);
      EmitFlushSubnormalsToZero(Function, WasmSystemVectorLocal, IsF32);
      Function.LocalSet(WasmSystemVectorLocal);
      EmitFlushSubnormalsToZero(Function, WasmSecondaryVectorLocal, IsF32);
      Function.LocalSet(WasmSecondaryVectorLocal);
      if (IsF32) {
        static constexpr std::array<uint8_t, 16> EvenF32 {0, 1, 2, 3, 8, 9, 10, 11, 16, 17, 18, 19, 24, 25, 26, 27};
        static constexpr std::array<uint8_t, 16> OddF32 {4, 5, 6, 7, 12, 13, 14, 15, 20, 21, 22, 23, 28, 29, 30, 31};
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmSecondaryVectorLocal);
        Function.I8x16Shuffle(EvenF32);
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmSecondaryVectorLocal);
        Function.I8x16Shuffle(OddF32);
        Function.F32x4Add();
      } else {
        static constexpr std::array<uint8_t, 16> EvenF64 {0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23};
        static constexpr std::array<uint8_t, 16> OddF64 {8, 9, 10, 11, 12, 13, 14, 15, 24, 25, 26, 27, 28, 29, 30, 31};
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmSecondaryVectorLocal);
        Function.I8x16Shuffle(EvenF64);
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmSecondaryVectorLocal);
        Function.I8x16Shuffle(OddF64);
        Function.F64x2Add();
      }
      Function.LocalSet(WasmSystemVectorLocal);
      EmitFlushSubnormalsToZero(Function, WasmSystemVectorLocal, IsF32);
      Function.LocalSet(VectorFloatReductionDestinationLocal(CodeNode));
    }
    Function.Else();

    if (!DeadResult) {
      Function.V128Const(ZeroVector);
      Function.LocalSet(WasmSystemVectorLocal);
    }
    EmitBeginSSEFloatReduction(Context, "VFAddP");

    if (IsF32) {
      for (uint32_t Pair = 0; Pair < 4; Pair += 2) {
        EmitSSEFloatReductionAdd(
          Context, Import, "VFAddP", [&]() { EmitReductionLaneBits(Context, Op->VectorLower, Pair, true, "VFAddP"); },
          [&]() { EmitReductionLaneBits(Context, Op->VectorLower, Pair + 1, true, "VFAddP"); }, !DeadResult);
        if (!DeadResult) {
          EmitUpdateReductionResultLane(Function, Pair / 2, true, "VFAddP");
        }
      }
      for (uint32_t Pair = 0; Pair < 4; Pair += 2) {
        EmitSSEFloatReductionAdd(
          Context, Import, "VFAddP", [&]() { EmitReductionLaneBits(Context, Op->VectorUpper, Pair, true, "VFAddP"); },
          [&]() { EmitReductionLaneBits(Context, Op->VectorUpper, Pair + 1, true, "VFAddP"); }, !DeadResult);
        if (!DeadResult) {
          EmitUpdateReductionResultLane(Function, 2 + Pair / 2, true, "VFAddP");
        }
      }
    } else {
      EmitSSEFloatReductionAdd(
        Context, Import, "VFAddP", [&]() { EmitReductionLaneBits(Context, Op->VectorLower, 0, false, "VFAddP"); },
        [&]() { EmitReductionLaneBits(Context, Op->VectorLower, 1, false, "VFAddP"); }, !DeadResult);
      if (!DeadResult) {
        EmitUpdateReductionResultLane(Function, 0, false, "VFAddP");
      }
      EmitSSEFloatReductionAdd(
        Context, Import, "VFAddP", [&]() { EmitReductionLaneBits(Context, Op->VectorUpper, 0, false, "VFAddP"); },
        [&]() { EmitReductionLaneBits(Context, Op->VectorUpper, 1, false, "VFAddP"); }, !DeadResult);
      if (!DeadResult) {
        EmitUpdateReductionResultLane(Function, 1, false, "VFAddP");
      }
    }

    EmitCommitSSEFloatReduction(Context, "VFAddP");
    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalSet(VectorFloatReductionDestinationLocal(CodeNode));
    }
    Function.End();
    Function.End();
  }

  void EmitVectorFloatAddVSSE(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, const IR::IROp_VFAddV* Op) {
    const bool IsF32 = IROp->ElementSize == IR::OpSize::i32Bit;
    const uint32_t Import = RequireSSEFloatImport(Context, IsF32, "VFAddV");
    const bool DeadResult = IsDeadVectorFloatReductionResult(CodeNode, "VFAddV");
    auto& Function = Context.Function;

    auto EmitFastBody = [&]() {
      if (DeadResult) {
        return;
      }
      EmitVectorValue(Function, Context.IR, Op->Vector, Context.GuestEntry);
      Function.LocalSet(WasmSystemVectorLocal);
      Function.V128Const(ZeroVector);
      if (IsF32) {
        static constexpr std::array<uint8_t, 16> EvenF32 {0, 1, 2, 3, 8, 9, 10, 11, 0, 1, 2, 3, 0, 1, 2, 3};
        static constexpr std::array<uint8_t, 16> OddF32 {4, 5, 6, 7, 12, 13, 14, 15, 4, 5, 6, 7, 4, 5, 6, 7};
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmSystemVectorLocal);
        Function.I8x16Shuffle(EvenF32);
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmSystemVectorLocal);
        Function.I8x16Shuffle(OddF32);
        Function.F32x4Add();
        Function.LocalTee(WasmSystemVectorLocal);
        Require(Function.F32x4ExtractLane(0), "Wasm64 could not extract fast VFAddV f32 pair 0");
        Function.LocalGet(WasmSystemVectorLocal);
        Require(Function.F32x4ExtractLane(1), "Wasm64 could not extract fast VFAddV f32 pair 1");
        Function.F32Add();
        Require(Function.F32x4ReplaceLane(0), "Wasm64 could not insert fast VFAddV f32 result");
      } else {
        Function.LocalGet(WasmSystemVectorLocal);
        Require(Function.F64x2ExtractLane(0), "Wasm64 could not extract fast VFAddV f64 lane 0");
        Function.LocalGet(WasmSystemVectorLocal);
        Require(Function.F64x2ExtractLane(1), "Wasm64 could not extract fast VFAddV f64 lane 1");
        Function.F64Add();
        Require(Function.F64x2ReplaceLane(0), "Wasm64 could not insert fast VFAddV f64 result");
      }
      Function.LocalSet(VectorFloatReductionDestinationLocal(CodeNode));
    };

    if (Context.SystemImports && Context.SystemImports->NativeFloatMath) {
      EmitFastBody();
      return;
    }

    EmitCheckDefaultMXCSR(Context);
    Function.IfLikely();
    EmitFastBody();
    Function.Else();

    if (IsF32 || !DeadResult) {
      Function.V128Const(ZeroVector);
      Function.LocalSet(WasmSystemVectorLocal);
    }
    EmitBeginSSEFloatReduction(Context, "VFAddV");

    if (IsF32) {
      // Preserve the producer's exact tree: (lane0 + lane1) + (lane2 + lane3).
      EmitSSEFloatReductionAdd(
        Context, Import, "VFAddV", [&]() { EmitReductionLaneBits(Context, Op->Vector, 0, true, "VFAddV"); },
        [&]() { EmitReductionLaneBits(Context, Op->Vector, 1, true, "VFAddV"); }, true);
      EmitUpdateReductionResultLane(Function, 0, true, "VFAddV");
      EmitSSEFloatReductionAdd(
        Context, Import, "VFAddV", [&]() { EmitReductionLaneBits(Context, Op->Vector, 2, true, "VFAddV"); },
        [&]() { EmitReductionLaneBits(Context, Op->Vector, 3, true, "VFAddV"); }, true);
      EmitUpdateReductionResultLane(Function, 1, true, "VFAddV");
      EmitSSEFloatReductionAdd(
        Context, Import, "VFAddV", [&]() { EmitCandidateLaneBits(Function, 0, true, "VFAddV"); },
        [&]() { EmitCandidateLaneBits(Function, 1, true, "VFAddV"); }, !DeadResult);
      if (!DeadResult) {
        Function.V128Const(ZeroVector);
        Function.LocalSet(WasmSystemVectorLocal);
        EmitUpdateReductionResultLane(Function, 0, true, "VFAddV");
      }
    } else {
      EmitSSEFloatReductionAdd(
        Context, Import, "VFAddV", [&]() { EmitReductionLaneBits(Context, Op->Vector, 0, false, "VFAddV"); },
        [&]() { EmitReductionLaneBits(Context, Op->Vector, 1, false, "VFAddV"); }, !DeadResult);
      if (!DeadResult) {
        EmitUpdateReductionResultLane(Function, 0, false, "VFAddV");
      }
    }

    EmitCommitSSEFloatReduction(Context, "VFAddV");
    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalSet(VectorFloatReductionDestinationLocal(CodeNode));
    }
    Function.End();
  }

  void EmitVectorFloatAddP(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    Require(IROp->Size == IR::OpSize::i64Bit || IROp->Size == IR::OpSize::i128Bit,
            "Wasm64 VFAddP supports only 64/128-bit vectors (got {} bits)", static_cast<uint8_t>(IROp->Size) * 8);
    Require(IROp->ElementSize == IR::OpSize::i32Bit || IROp->ElementSize == IR::OpSize::i64Bit,
            "Wasm64 VFAddP supports only f32/f64 elements (got {} bits)", static_cast<uint8_t>(IROp->ElementSize) * 8);

    const auto* Op = Context.IR.GetOp<IR::IROp_VFAddP>(CodeNode);
    auto& Function = Context.Function;
    const IR::OpSize ConsumerSize = IROp->Size;

    // SSE HADDPS/HADDPD is rounded and flags each scalar result according to
    // MXCSR. The 64-bit consumer is 3DNow PFNACC/PFPNACC and keeps its existing
    // numeric compatibility path without applying SSE exception state.
    if (ConsumerSize == IR::OpSize::i128Bit) {
      EmitVectorFloatAddPSSE(Context, CodeNode, IROp, Op);
      return;
    }

    // The 64-bit 3DNow pairwise operation retains its existing Wasm numeric
    // behavior and does not use SSE MXCSR state.
    if (IsDeadVectorFloatReductionResult(CodeNode, "VFAddP")) {
      return;
    }

    Function.V128Const(ZeroVector);
    if (IROp->ElementSize == IR::OpSize::i32Bit) {
      const uint32_t LanesPerSource = ConsumerSize == IR::OpSize::i64Bit ? 2 : 4;
      for (uint32_t Pair = 0; Pair < LanesPerSource; Pair += 2) {
        const uint32_t ResultLane = Pair / 2;
        EmitF32LaneAdd(Context, Op->VectorLower, Pair, Op->VectorLower, Pair + 1, ConsumerSize, "VFAddP");
        ReplaceF32ResultLane(Function, ResultLane, "VFAddP");
      }
      const uint32_t UpperLaneBase = LanesPerSource / 2;
      for (uint32_t Pair = 0; Pair < LanesPerSource; Pair += 2) {
        const uint32_t ResultLane = UpperLaneBase + Pair / 2;
        EmitF32LaneAdd(Context, Op->VectorUpper, Pair, Op->VectorUpper, Pair + 1, ConsumerSize, "VFAddP");
        ReplaceF32ResultLane(Function, ResultLane, "VFAddP");
      }
    } else if (ConsumerSize == IR::OpSize::i64Bit) {
      // A 64-bit f64 VFAddP is the scalar pair across the two sources.
      EmitF64LaneAdd(Context, Op->VectorLower, 0, Op->VectorUpper, 0, ConsumerSize, "VFAddP");
      ReplaceF64ResultLane(Function, 0, "VFAddP");
    } else {
      EmitF64LaneAdd(Context, Op->VectorLower, 0, Op->VectorLower, 1, ConsumerSize, "VFAddP");
      ReplaceF64ResultLane(Function, 0, "VFAddP");
      EmitF64LaneAdd(Context, Op->VectorUpper, 0, Op->VectorUpper, 1, ConsumerSize, "VFAddP");
      ReplaceF64ResultLane(Function, 1, "VFAddP");
    }

    Function.LocalSet(VectorFloatReductionDestinationLocal(CodeNode));
  }

  void EmitVectorFloatAddV(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 VFAddV supports only 128-bit vectors (got {} bits)", static_cast<uint8_t>(IROp->Size) * 8);
    Require(IROp->ElementSize == IR::OpSize::i32Bit || IROp->ElementSize == IR::OpSize::i64Bit,
            "Wasm64 VFAddV supports only f32/f64 elements (got {} bits)", static_cast<uint8_t>(IROp->ElementSize) * 8);

    const auto* Op = Context.IR.GetOp<IR::IROp_VFAddV>(CodeNode);
    EmitVectorFloatAddVSSE(Context, CodeNode, IROp, Op);
  }
} // namespace

void EmitVectorFloatReduction(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VFADDP: EmitVectorFloatAddP(Context, CodeNode, IROp); return;
  case IR::IROps::OP_VFADDV: EmitVectorFloatAddV(Context, CodeNode, IROp); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
