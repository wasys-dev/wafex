// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "Interface/Core/Helpers/SSEFloat.h"
#include "SSEExceptionOps.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> Low32Mask {0xff, 0xff, 0xff, 0xff};

  enum class FloatBinaryKind {
    Add,
    Sub,
    Mul,
    Div,
  };

  void RequireSupportedVectorWidth(IR::OpSize Size, uint32_t ElementBytes, const char* Operation) {
    if (Size == IR::OpSize::i32Bit) {
      Require(ElementBytes == sizeof(float), "Wasm64 {} supports a 32-bit result only for f32", Operation);
      return;
    }
    Require(Size == IR::OpSize::i64Bit || Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 32/64/128-bit vectors", Operation);
  }

  void EmitFloatVectorOperand(LoweringContext& Context, IR::OrderedNodeWrapper Value, IR::OpSize ConsumerSize, const char* Operation) {
    if (ConsumerSize == IR::OpSize::i128Bit) {
      EmitVectorValue(Context.Function, Context.IR, Value, Context.GuestEntry);
      return;
    }

    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector SSA operand", Operation);
    if (ConsumerSize == IR::OpSize::i32Bit) {
      if (!Value.IsImmediate()) {
        const auto SourceSize = Context.IR.GetOp<IR::IROp_Header>(Value)->Size;
        Require(SourceSize == IR::OpSize::i32Bit || SourceSize == IR::OpSize::i64Bit || SourceSize == IR::OpSize::i128Bit,
                "Wasm64 {} 32-bit f32 source must be 32/64/128 bits (got {})", Operation, static_cast<uint8_t>(SourceSize));
      }

      // Inactive lanes are never extracted by the lane loops; output clears them once.
      EmitFPRValue(Context.Function, Context.IR, Value);
      return;
    }

    if (!Value.IsImmediate()) {
      const auto SourceSize = Context.IR.GetOp<IR::IROp_Header>(Value)->Size;
      Require(SourceSize == IR::OpSize::i64Bit || SourceSize == IR::OpSize::i128Bit,
              "Wasm64 {} 64-bit vector source must be 64/128 bits (got {})", Operation, static_cast<uint8_t>(SourceSize));
    }

    // Inactive high-qword lanes are never extracted; ClearUnusedFloatVectorLanes clears output once.
    EmitFPRValue(Context.Function, Context.IR, Value);
  }

  void ClearUnusedFloatVectorLanes(CodeEmitter::FunctionEmitter& Function, IR::OpSize Size) {
    if (Size == IR::OpSize::i32Bit) {
      Function.V128Const(Low32Mask);
      Function.V128And();
    } else if (Size == IR::OpSize::i64Bit) {
      Function.I64Const(0);
      Require(Function.I64x2ReplaceLane(1), "Wasm64 could not clear the upper 64 bits of a vector float result");
    }
  }

  bool IsDeadVectorFloatResult(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  uint32_t VectorFloatDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(!Destination.IsInvalid(), "Wasm64 vector float has an invalid destination register");
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 vector float "
                                                                                                                 "result must use an "
                                                                                                                 "allocated or fixed FPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

  WasmSSEOperation RuntimeOperation(FloatBinaryKind Kind) {
    switch (Kind) {
    case FloatBinaryKind::Add: return WasmSSEOperation::Add;
    case FloatBinaryKind::Sub: return WasmSSEOperation::Subtract;
    case FloatBinaryKind::Mul: return WasmSSEOperation::Multiply;
    case FloatBinaryKind::Div: return WasmSSEOperation::Divide;
    }
    Require(false, "Wasm64 vector float operation is invalid");
    return WasmSSEOperation::Add;
  }

  uint32_t RequireSSEFloatImport(LoweringContext& Context, bool IsF32) {
    Require(Context.SystemImports != nullptr, "Wasm64 packed float arithmetic has no system import table");
    const auto& Import = IsF32 ? Context.SystemImports->SSEFloat32 : Context.SystemImports->SSEFloat64;
    Require(Import.has_value(), "Wasm64 packed {} arithmetic has no SSE runtime import", IsF32 ? "f32" : "f64");
    return *Import;
  }

  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);

  void EmitVectorLaneBits(CodeEmitter::FunctionEmitter& Function, uint32_t VectorLocal, uint32_t ElementBytes, uint32_t Lane, const char* Operation) {
    Function.LocalGet(VectorLocal);
    if (ElementBytes == sizeof(float)) {
      Require(Function.I32x4ExtractLane(static_cast<uint8_t>(Lane)), "Wasm64 {} could not extract f32 lane {}", Operation, Lane);
      Function.I64ExtendI32U();
      return;
    }
    Require(Function.I64x2ExtractLane(static_cast<uint8_t>(Lane)), "Wasm64 {} could not extract f64 lane {}", Operation, Lane);
  }

  template <typename EmitOperandsFn>
  void EmitSSEFloatRuntimeCall(LoweringContext& Context, uint32_t Import, WasmSSEOperation Operation, EmitOperandsFn&& EmitOperands) {
    auto& Function = Context.Function;
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(Operation));
    EmitOperands();
    Context.CallImport(Import);
    Function.LocalSet(WasmSecondaryVectorLocal);

    // Keep the original architectural status visible at the next lane's
    // foreign-call boundary. A changed generation returns above, preserving
    // the signal-restored context instead of overwriting it with this snapshot.
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal2);
    Require(Function.I64Store32(MXCSROffset, 2), "Wasm64 could not restore MXCSR between packed arithmetic lanes");

    Function.LocalGet(WasmSecondaryVectorLocal);
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract packed SSE arithmetic result bits");
    Function.LocalSet(WasmArithmeticResultLocal);
    Function.LocalGet(WasmSecondaryVectorLocal);
    Require(Function.I64x2ExtractLane(1), "Wasm64 could not extract packed SSE arithmetic flags");
    Function.LocalSet(WasmScratchLocal1);
  }

  void EmitUpdateFloatResultLane(CodeEmitter::FunctionEmitter& Function, uint32_t ElementBytes, uint32_t Lane, const char* Operation) {
    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalGet(WasmArithmeticResultLocal);
    if (ElementBytes == sizeof(float)) {
      Function.I32WrapI64();
      Require(Function.I32x4ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 {} could not replace f32 result lane {}", Operation, Lane);
    } else {
      Require(Function.I64x2ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 {} could not replace f64 result lane {}", Operation, Lane);
    }
    Function.LocalSet(WasmSystemVectorLocal);
  }

  void EmitCommitFloatExceptionFlags(LoweringContext& Context) {
    auto& Function = Context.Function;

    // Invalid, denormal, and divide-by-zero exceptions are detected before
    // result computation. If any such exception is unmasked in any lane, x86
    // suppresses post-computation OE/UE/PE flags for the packed instruction.
    // Masked pre-operation flags from other lanes remain sticky independently.
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(7 << 7);
    Function.I64And();
    Function.I64Const(7);
    Function.I64ShrU();
    Function.I64Const(7);
    Function.I64Xor();
    Function.LocalGet(WasmScratchLocal1);
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.If();
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(static_cast<int64_t>(~uint64_t {0x38}));
    Function.I64And();
    Function.LocalSet(WasmScratchLocal1);
    Function.End();

    // Each scalar helper ORs its lane flags into Frame->State.mxcsr. Restore
    // the instruction's original MXCSR and commit the union of the lane flags.
    // Packed status bits are independently sticky across elements; do not
    // filter flags from different lanes against each other's unmasked bits.
    // This must stay after EmitFinishForeignCall's generation check: a signal
    // restore there returns before reaching this code and must not be clobbered.
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal2);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Or();
    Require(Function.I64Store32(MXCSROffset, 2), "Wasm64 could not commit packed SSE arithmetic flags");
    EmitSSEArithmeticExceptionIf(Context, WasmScratchLocal1);
  }

  void EmitVectorFloatBinaryLanes(LoweringContext& Context, uint32_t ElementBytes, uint32_t LaneCount, WasmSSEOperation Operation,
                                  uint32_t Import, const char* OperationName) {
    auto& Function = Context.Function;
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not snapshot MXCSR before packed arithmetic");
    Function.LocalSet(WasmScratchLocal2);

    // Keep the aggregate on the Wasm operand stack across leaf calls. For a
    // binary lane, a full copy of B sits below the call arguments and is
    // restored after the tuple result is extracted from SecondaryVector.
    Function.I64Const(0);
    for (uint32_t Lane = 0; Lane < LaneCount; ++Lane) {
      Function.LocalGet(WasmSecondaryVectorLocal);

      EmitSSEFloatRuntimeCall(Context, Import, Operation, [&]() {
        EmitVectorLaneBits(Function, WasmSystemVectorLocal, ElementBytes, Lane, OperationName);
        EmitVectorLaneBits(Function, WasmSecondaryVectorLocal, ElementBytes, Lane, OperationName);
      });
      Function.LocalSet(WasmSecondaryVectorLocal);
      EmitUpdateFloatResultLane(Function, ElementBytes, Lane, OperationName);

      // Restoring B leaves the aggregate as the only value on the stack.
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Or();
    }

    Function.LocalSet(WasmScratchLocal1);
    EmitCommitFloatExceptionFlags(Context);
  }

  void EmitVectorFloatSqrtLanes(LoweringContext& Context, uint32_t ElementBytes, uint32_t LaneCount, uint32_t Import) {
    auto& Function = Context.Function;
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not snapshot MXCSR before packed sqrt");
    Function.LocalSet(WasmScratchLocal2);

    Function.I64Const(0);
    for (uint32_t Lane = 0; Lane < LaneCount; ++Lane) {
      EmitSSEFloatRuntimeCall(Context, Import, WasmSSEOperation::SquareRoot, [&]() {
        EmitVectorLaneBits(Function, WasmSystemVectorLocal, ElementBytes, Lane, "VFSqrt");
        Function.I64Const(0);
      });
      EmitUpdateFloatResultLane(Function, ElementBytes, Lane, "VFSqrt");

      Function.LocalGet(WasmScratchLocal1);
      Function.I64Or();
    }

    Function.LocalSet(WasmScratchLocal1);
    EmitCommitFloatExceptionFlags(Context);
  }

  void EmitNativeVectorFloatBinaryOp(CodeEmitter::FunctionEmitter& Function, FloatBinaryKind Kind, bool IsF32) {
    switch (Kind) {
    case FloatBinaryKind::Add:
      if (IsF32) {
        Function.F32x4Add();
      } else {
        Function.F64x2Add();
      }
      return;
    case FloatBinaryKind::Sub:
      if (IsF32) {
        Function.F32x4Sub();
      } else {
        Function.F64x2Sub();
      }
      return;
    case FloatBinaryKind::Mul:
      if (IsF32) {
        Function.F32x4Mul();
      } else {
        Function.F64x2Mul();
      }
      return;
    case FloatBinaryKind::Div:
      if (IsF32) {
        Function.F32x4Div();
      } else {
        Function.F64x2Div();
      }
      return;
    }
    Require(false, "Wasm64 vector float operation is invalid");
  }

  void EmitMaskedRNWithStickyPrecision(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not read MXCSR for packed float fast guard");
    Function.I64Const(0x7fa0); // rounding mode, all exception masks, and PE
    Function.I64And();
    Function.I64Const(0x1fa0); // round-to-nearest, all masked, PE already sticky
    Function.I64Eq();
  }

  // True only when every lane is a strictly positive, finite normal value.
  // Positive normal values are in the unsigned bit interval [MIN_NORMAL,
  // +Infinity); the signed comparisons also reject sign-bit-set inputs.
  void EmitSqrtPositiveNormalGuard(CodeEmitter::FunctionEmitter& Function, uint32_t VectorLocal, bool IsF32) {
    if (IsF32) {
      Function.LocalGet(VectorLocal);
      Function.I32Const(0x007fffff);
      Function.I32x4Splat();
      Function.I32x4GtS();
      Function.I32Const(0x7f800000);
      Function.I32x4Splat();
      Function.LocalGet(VectorLocal);
      Function.I32x4GtS();
      Function.V128And();
      Function.I32x4Bitmask();
      Function.I32Const(0xf);
      Function.I32Eq();
      return;
    }

    Function.LocalGet(VectorLocal);
    Function.I64Const(0x000fffffffffffff);
    Function.I64x2Splat();
    Function.I64x2GtS();
    Function.I64Const(0x7ff0000000000000);
    Function.I64x2Splat();
    Function.LocalGet(VectorLocal);
    Function.I64x2GtS();
    Function.V128And();
    Function.I64x2Bitmask();
    Function.I32Const(3);
    Function.I32Eq();
  }

  void EmitFastVectorFloatSqrt(LoweringContext& Context, uint32_t Import, bool IsF32, bool DeadResult) {
    auto& Function = Context.Function;

    // Re-read architectural MXCSR for each sqrt. With RN, all exceptions
    // masked, and PE already sticky, positive finite normal inputs can only
    // leave the already-set PE flag; sqrt's result is necessarily normal.
    EmitMaskedRNWithStickyPrecision(Function);
    EmitSqrtPositiveNormalGuard(Function, WasmSystemVectorLocal, IsF32);
    Function.I32And();

    Function.IfLikely();
    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      if (IsF32) Function.F32x4Sqrt();
      else Function.F64x2Sqrt();
      Function.LocalSet(WasmSystemVectorLocal);
    }
    Function.Else();
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmSystemVectorLocal);
    Require(Context.EmitFastMemCall(IsF32 ? WasmFastMemKind::VectorFloatSqrtF32Slow : WasmFastMemKind::VectorFloatSqrtF64Slow,
                                    Import),
            "Wasm64 could not emit guarded VF sqrt helper call");
    if (DeadResult) {
      Function.Drop();
    } else {
      Function.LocalSet(WasmSystemVectorLocal);
    }
    EmitSSEStoredFaultExitIf(Context);
    Function.End();
  }

  bool IsFastPackedBinary(FloatBinaryKind Kind) {
    return Kind == FloatBinaryKind::Add || Kind == FloatBinaryKind::Sub || Kind == FloatBinaryKind::Mul;
  }

  void EmitFastPackedBinary(LoweringContext& Context, FloatBinaryKind Kind, uint32_t Import, bool IsF32, bool DeadResult) {
    auto& Function = Context.Function;

    // Read the architectural MXCSR at this operation, rather than relying on
    // a compile-time or hoisted approximation. RN + all six masks + sticky PE
    // means an inexact result cannot change visible status or trap. Inputs
    // must be finite normal values, and the computed result is committed only
    // when it remains strictly above MIN_NORMAL and finite.
    EmitMaskedRNWithStickyPrecision(Function);

    // Wasm arithmetic has no observable FP exception state. Speculatively
    // compute the result but keep both inputs untouched for the slow call.
    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalGet(WasmSecondaryVectorLocal);
    EmitNativeVectorFloatBinaryOp(Function, Kind, IsF32);
    Function.LocalSet(WasmMemoryVectorLocal);

    if (IsF32) {
      // Bias normal magnitudes into [0, Infinity - Low). Unsigned underflow
      // excludes zeros, denormals and MIN_NORMAL. Check both sources and the
      // result with a single lane mask; any exceptional lane calls the helper.
      constexpr int32_t Low = 0x00800001;
      Function.I32Const(0x7f800000 - Low);
      Function.I32x4Splat();
      for (const auto Local : {WasmSystemVectorLocal, WasmSecondaryVectorLocal, WasmMemoryVectorLocal}) {
        Function.LocalGet(Local);
        Function.I32Const(0x7fffffff);
        Function.I32x4Splat();
        Function.V128And();
        Function.I32Const(Low);
        Function.I32x4Splat();
        Function.I32x4Sub();
        if (Local != WasmSystemVectorLocal) Function.I32x4MaxU();
      }
      Function.I32x4GtU();
      Function.I32x4Bitmask();
      Function.I32Const(15);
      Function.I32Eq();
    } else {
      // A finite f64 magnitude has its sign bit clear. Signed lane compares
      // therefore implement both strict bounds without unsigned i64x2 ops.
      bool First = true;
      for (const auto Local : {WasmSystemVectorLocal, WasmSecondaryVectorLocal, WasmMemoryVectorLocal}) {
        auto EmitMagnitude = [&] {
          Function.LocalGet(Local);
          Function.I64Const(0x7fffffffffffffff);
          Function.I64x2Splat();
          Function.V128And();
        };
        EmitMagnitude();
        Function.I64Const(0x0010000000000000);
        Function.I64x2Splat();
        Function.I64x2GtS();
        Function.I64Const(0x7ff0000000000000);
        Function.I64x2Splat();
        EmitMagnitude();
        Function.I64x2GtS();
        Function.V128And();
        if (!First) Function.V128And();
        First = false;
      }
      Function.I64x2Bitmask();
      Function.I32Const(3);
      Function.I32Eq();
    }
    Function.I32And();
    Function.IfLikely();
    if (!DeadResult) {
      Function.LocalGet(WasmMemoryVectorLocal);
      Function.LocalSet(WasmSystemVectorLocal);
    }
    Function.Else();
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(RuntimeOperation(Kind)));
    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalGet(WasmSecondaryVectorLocal);
    Require(Context.EmitFastMemCall(IsF32 ? WasmFastMemKind::VectorFloatBinaryF32Slow : WasmFastMemKind::VectorFloatBinaryF64Slow, Import),
            "Wasm64 could not emit guarded VF slow helper call");
    if (DeadResult) {
      Function.Drop();
    } else {
      Function.LocalSet(WasmSystemVectorLocal);
    }
    EmitSSEStoredFaultExitIf(Context);
    Function.End();
  }

  inline void UpdateFlushedF32XmmDest(LoweringContext& Context, IR::Ref CodeNode, bool SetFlushed) {
    if (const auto Bit = LoweringContext::FlushedF32XmmBit(IR::PhysicalRegister {CodeNode})) {
      if (SetFlushed) {
        Context.FlushedF32XmmMask |= (UINT64_C(1) << *Bit);
      } else {
        Context.FlushedF32XmmMask &= ~(UINT64_C(1) << *Bit);
      }
    }
  }

  template<typename OpType>
  void EmitVectorFloatBinary(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, FloatBinaryKind Kind, const char* Operation) {
    const uint32_t ElementBytes = static_cast<uint8_t>(IROp->ElementSize);
    Require(ElementBytes == sizeof(float) || ElementBytes == sizeof(double), "Wasm64 {} supports only f32 and f64 elements (got {} bytes)",
            Operation, ElementBytes);
    RequireSupportedVectorWidth(IROp->Size, ElementBytes, Operation);

    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    const bool IsF32 = ElementBytes == sizeof(float);
    const bool DeadResult = IsDeadVectorFloatResult(CodeNode, Operation);
    const uint32_t LaneCount = static_cast<uint8_t>(IROp->Size) / ElementBytes;
    auto& Function = Context.Function;

    if (Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath) {
      if (!DeadResult) {
        EmitFloatVectorOperand(Context, Op->Vector1, IROp->Size, Operation);
        EmitFloatVectorOperand(Context, Op->Vector2, IROp->Size, Operation);
        EmitNativeVectorFloatBinaryOp(Function, Kind, IsF32);
        ClearUnusedFloatVectorLanes(Function, IROp->Size);
        Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
      }
      return;
    }

    const uint32_t Import = RequireSSEFloatImport(Context, IsF32);
    // The normal !NativeFloatMath path preserves sticky flags and exact NaN
    // payloads through the SSE helper. A narrow packed add/sub/mul guard below
    // bypasses it only when current MXCSR and proven normal finite results
    // make those effects unobservable; every uncertain case still uses it.
    EmitFloatVectorOperand(Context, Op->Vector1, IROp->Size, Operation);
    Function.LocalSet(WasmSystemVectorLocal);
    EmitFloatVectorOperand(Context, Op->Vector2, IROp->Size, Operation);
    Function.LocalSet(WasmSecondaryVectorLocal);

    // This only covers plain VFADD/VFSUB/VFMUL nodes. Fused mul-add lowering
    // remains in EmitWasmVectorFloatMulAdd and keeps its exact helper sequence.
    if (((IsF32 && LaneCount == 4) || (!IsF32 && LaneCount == 2)) && Context.FastMem != nullptr && IsFastPackedBinary(Kind)) {
      EmitFastPackedBinary(Context, Kind, Import, IsF32, DeadResult);
    } else if (((IsF32 && LaneCount == 4) || (!IsF32 && LaneCount == 2)) && Context.FastMem != nullptr) {
      Function.LocalGet(WasmStateParameter);
      Function.I32Const(static_cast<int32_t>(RuntimeOperation(Kind)));
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalGet(WasmSecondaryVectorLocal);
      Require(Context.EmitFastMemCall(
                IsF32 ? WasmFastMemKind::VectorFloatBinaryF32Slow : WasmFastMemKind::VectorFloatBinaryF64Slow, Import),
              "Wasm64 could not emit VF slow helper call");
      if (DeadResult) {
        Function.Drop();
      } else {
        Function.LocalSet(WasmSystemVectorLocal);
      }
      EmitSSEStoredFaultExitIf(Context);
    } else {
      EmitVectorFloatBinaryLanes(Context, ElementBytes, LaneCount, RuntimeOperation(Kind), Import, Operation);
    }

    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      ClearUnusedFloatVectorLanes(Function, IROp->Size);
      Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
      UpdateFlushedF32XmmDest(Context, CodeNode, false);
    }
  }

  void EmitVectorFloatSqrt(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    const uint32_t ElementBytes = static_cast<uint8_t>(IROp->ElementSize);
    Require(ElementBytes == sizeof(float) || ElementBytes == sizeof(double),
            "Wasm64 VFSqrt supports only f32 and f64 elements (got {} bytes)", ElementBytes);
    RequireSupportedVectorWidth(IROp->Size, ElementBytes, "VFSqrt");

    const auto* Op = Context.IR.GetOp<IR::IROp_VFSqrt>(CodeNode);
    const bool IsF32 = ElementBytes == sizeof(float);
    const bool DeadResult = IsDeadVectorFloatResult(CodeNode, "VFSqrt");
    const uint32_t LaneCount = static_cast<uint8_t>(IROp->Size) / ElementBytes;
    auto& Function = Context.Function;

    if (Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath) {
      if (!DeadResult) {
        EmitFloatVectorOperand(Context, Op->Vector, IROp->Size, "VFSqrt");
        if (IsF32) {
          Function.F32x4Sqrt();
        } else {
          Function.F64x2Sqrt();
        }
        ClearUnusedFloatVectorLanes(Function, IROp->Size);
        Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
      }
      return;
    }

    const uint32_t Import = RequireSSEFloatImport(Context, IsF32);
    // Materialize before the guard so in-place operands remain safe. The
    // packed shortcut below accepts only positive normal lanes under the
    // exact MXCSR state where sqrt can add no visible exception; all other
    // cases keep the exact helper path (NativeFloatMath remains above).
    EmitFloatVectorOperand(Context, Op->Vector, IROp->Size, "VFSqrt");
    Function.LocalSet(WasmSystemVectorLocal);

    if (((IsF32 && LaneCount == 4) || (!IsF32 && LaneCount == 2)) && Context.FastMem != nullptr) {
      EmitFastVectorFloatSqrt(Context, Import, IsF32, DeadResult);
    } else {
      EmitVectorFloatSqrtLanes(Context, ElementBytes, LaneCount, Import);
    }

    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      ClearUnusedFloatVectorLanes(Function, IROp->Size);
      Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
      UpdateFlushedF32XmmDest(Context, CodeNode, false);
    }
  }
} // namespace

void EmitVectorFloat(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VFSQRT: EmitVectorFloatSqrt(Context, CodeNode, IROp); return;
  case IR::IROps::OP_VFADD: EmitVectorFloatBinary<IR::IROp_VFAdd>(Context, CodeNode, IROp, FloatBinaryKind::Add, "VFAdd"); return;
  case IR::IROps::OP_VFSUB: EmitVectorFloatBinary<IR::IROp_VFSub>(Context, CodeNode, IROp, FloatBinaryKind::Sub, "VFSub"); return;
  case IR::IROps::OP_VFMUL: EmitVectorFloatBinary<IR::IROp_VFMul>(Context, CodeNode, IROp, FloatBinaryKind::Mul, "VFMul"); return;
  case IR::IROps::OP_VFDIV: EmitVectorFloatBinary<IR::IROp_VFDiv>(Context, CodeNode, IROp, FloatBinaryKind::Div, "VFDiv"); return;
  default: EmitUnsupported(IROp); return;
  }
}

void EmitWasmVectorFloatMulAdd(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t ElementBytes = static_cast<uint8_t>(IROp->ElementSize);
  Require(ElementBytes == sizeof(float) || ElementBytes == sizeof(double),
          "Wasm64 WasmVectorFloatMulAdd supports only f32 and f64 elements (got {} bytes)", ElementBytes);
  RequireSupportedVectorWidth(IROp->Size, ElementBytes, "WasmVectorFloatMulAdd");

  const auto* Op = Context.IR.GetOp<IR::IROp_WasmVectorFloatMulAdd>(CodeNode);
  const bool IsF32 = ElementBytes == sizeof(float);
  const bool DeadResult = IsDeadVectorFloatResult(CodeNode, "WasmVectorFloatMulAdd");
  const uint32_t LaneCount = static_cast<uint8_t>(IROp->Size) / ElementBytes;
  auto& Function = Context.Function;

  auto EmitNativeVecMulAdd = [&]() {
    if (DeadResult) return;
    if (Context.SystemImports != nullptr && Context.SystemImports->UseRelaxedFma) {
      EmitFloatVectorOperand(Context, Op->Mul1, IROp->Size, "WasmVectorFloatMulAdd");
      EmitFloatVectorOperand(Context, Op->Mul2, IROp->Size, "WasmVectorFloatMulAdd");
      EmitFloatVectorOperand(Context, Op->Acc, IROp->Size, "WasmVectorFloatMulAdd");
      if (IsF32) {
        if (Op->Subtract) Function.F32x4RelaxedNmadd();
        else Function.F32x4RelaxedMadd();
      } else {
        if (Op->Subtract) Function.F64x2RelaxedNmadd();
        else Function.F64x2RelaxedMadd();
      }
    } else {
      EmitFloatVectorOperand(Context, Op->Acc, IROp->Size, "WasmVectorFloatMulAdd");
      EmitFloatVectorOperand(Context, Op->Mul1, IROp->Size, "WasmVectorFloatMulAdd");
      EmitFloatVectorOperand(Context, Op->Mul2, IROp->Size, "WasmVectorFloatMulAdd");
      EmitNativeVectorFloatBinaryOp(Function, FloatBinaryKind::Mul, IsF32);
      EmitNativeVectorFloatBinaryOp(Function, Op->Subtract ? FloatBinaryKind::Sub : FloatBinaryKind::Add, IsF32);
    }
    ClearUnusedFloatVectorLanes(Function, IROp->Size);
    Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
  };

  if (Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath) {
    EmitNativeVecMulAdd();
    return;
  }

  const uint32_t Import = RequireSSEFloatImport(Context, IsF32);
  // Z3-w339: Under !NativeFloatMath, route all fused-shape vector mul-add ops
  // through the exact runtime helpers so sticky MXCSR flags match x86 SSE.
  EmitFloatVectorOperand(Context, Op->Mul1, IROp->Size, "WasmVectorFloatMulAdd");
  Function.LocalSet(WasmSystemVectorLocal);
  EmitFloatVectorOperand(Context, Op->Mul2, IROp->Size, "WasmVectorFloatMulAdd");
  Function.LocalSet(WasmSecondaryVectorLocal);
  if (((IsF32 && LaneCount == 4) || (!IsF32 && LaneCount == 2)) && Context.FastMem != nullptr) {
    const auto SlowKind = IsF32 ? WasmFastMemKind::VectorFloatBinaryF32Slow : WasmFastMemKind::VectorFloatBinaryF64Slow;
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(WasmSSEOperation::Multiply));
    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalGet(WasmSecondaryVectorLocal);
    Require(Context.EmitFastMemCall(SlowKind, Import), "Wasm64 could not emit FMA mul slow helper call");
    Function.LocalSet(WasmSecondaryVectorLocal);
    EmitSSEStoredFaultExitIf(Context);

    EmitFloatVectorOperand(Context, Op->Acc, IROp->Size, "WasmVectorFloatMulAdd");
    Function.LocalSet(WasmSystemVectorLocal);
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(Op->Subtract ? WasmSSEOperation::Subtract : WasmSSEOperation::Add));
    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalGet(WasmSecondaryVectorLocal);
    Require(Context.EmitFastMemCall(SlowKind, Import), "Wasm64 could not emit FMA add slow helper call");
    if (DeadResult) {
      Function.Drop();
    } else {
      Function.LocalSet(WasmSystemVectorLocal);
    }
    EmitSSEStoredFaultExitIf(Context);
  } else {
    EmitVectorFloatBinaryLanes(Context, ElementBytes, LaneCount, WasmSSEOperation::Multiply, Import, "WasmVectorFloatMulAdd");
    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalSet(WasmSecondaryVectorLocal);
    EmitFloatVectorOperand(Context, Op->Acc, IROp->Size, "WasmVectorFloatMulAdd");
    Function.LocalSet(WasmSystemVectorLocal);
    EmitVectorFloatBinaryLanes(Context, ElementBytes, LaneCount,
                               Op->Subtract ? WasmSSEOperation::Subtract : WasmSSEOperation::Add,
                               Import, "WasmVectorFloatMulAdd");
  }
  if (!DeadResult) {
    Function.LocalGet(WasmSystemVectorLocal);
    ClearUnusedFloatVectorLanes(Function, IROp->Size);
    Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
    UpdateFlushedF32XmmDest(Context, CodeNode, false);
  }
}
} // namespace FEXCore::CPU::Wasm64
