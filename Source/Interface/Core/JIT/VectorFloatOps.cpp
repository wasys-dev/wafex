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
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR for vector float fast-path");
    Function.I64Const(0xFFC0);
    Function.I64And();
    Function.I64Const(0x1F80);
    Function.I64Eq();
  }

  // Z3-w332: Push i32 == 1 iff any lane in VecLocal has 0 < |lane| <= min_normal
  // (subnormal or exact min_normal boundary where tiny-before-rounding FTZ or
  // UE|PE flags must match x86 SSE). Uses WasmMemoryVectorLocal only.
  void EmitAnyLaneTinyOrMinNormal(CodeEmitter::FunctionEmitter& Function, uint32_t VecLocal, bool IsF32) {
    Function.LocalGet(VecLocal);
    if (IsF32) {
      Function.I32Const(INT32_C(0x7fffffff));
      Function.I32x4Splat();
      Function.V128And();
      Function.LocalTee(WasmMemoryVectorLocal);
      Function.I32Const(0);
      Function.I32x4Splat();
      Function.I32x4GtS();
      Function.I32Const(INT32_C(0x00800001));
      Function.I32x4Splat();
      Function.LocalGet(WasmMemoryVectorLocal);
      Function.I32x4GtS();
      Function.V128And();
    } else {
      Function.I64Const(INT64_C(0x7fffffffffffffff));
      Function.I64x2Splat();
      Function.V128And();
      Function.LocalTee(WasmMemoryVectorLocal);
      Function.I64Const(0);
      Function.I64x2Splat();
      Function.I64x2GtS();
      Function.I64Const(INT64_C(0x0010000000000001));
      Function.I64x2Splat();
      Function.LocalGet(WasmMemoryVectorLocal);
      Function.I64x2GtS();
      Function.V128And();
    }
    Function.LocalTee(WasmMemoryVectorLocal);
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract low underflow-boundary mask");
    Function.LocalGet(WasmMemoryVectorLocal);
    Require(Function.I64x2ExtractLane(1), "Wasm64 could not extract high underflow-boundary mask");
    Function.I64Or();
    Function.I64Eqz();
    Function.I32Eqz();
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

  inline bool IsFlushedF32XmmOperand(const LoweringContext& Context, IR::OrderedNodeWrapper Value) {
    // H3-w291: Post-RA PhysicalRegister operands (incl. FPRFixed xmm0..xmm15)
    // are encoded as immediate OrderedNodeWrappers (matching VectorOps.cpp:161).
    // Skipping IsImmediate() caused 100% of flushed operands in embree_6d0924 to miss!
    if (Value.IsInvalid()) {
      return false;
    }
    const IR::PhysicalRegister Reg = Value.IsImmediate()
      ? IR::PhysicalRegister {Value}
      : IR::PhysicalRegister {Context.IR.GetNode(Value)};
    const auto Bit = LoweringContext::FlushedF32XmmBit(Reg);
    return Bit.has_value() && (Context.FlushedF32XmmMask & (UINT64_C(1) << *Bit)) != 0;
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

  void EmitFlushSubnormalsHelper(LoweringContext& Context, uint32_t SrcLocal, bool IsF32) {
    if (Context.FastMem != nullptr) {
      Context.Function.LocalGet(SrcLocal);
      Context.FastMem->EmitCall(Context.Function,
                                IsF32 ? WasmFastMemKind::FlushSubnormalsF32 : WasmFastMemKind::FlushSubnormalsF64, 0u);
      return;
    }
    EmitFlushSubnormalsToZero(Context.Function, SrcLocal, IsF32);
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
    // H2-w350: Under !WritesMXCSR (HasHoistedDefaultMxcsr), Flush(Flush(x)) == Flush(x)
    // lets us skip input FlushSubnormalsF32 calls for operands already written by a
    // prior 0x9FC0-flushed f32x4 op in this BB. Output flush always remains.
    const bool TrackFlushedF32 = Context.HasHoistedDefaultMxcsr && IsF32 && LaneCount == 4 && Context.FastMem != nullptr;
    const bool Src1Flushed = TrackFlushedF32 && !DeadResult && IsFlushedF32XmmOperand(Context, Op->Vector1);
    const bool Src2Flushed = TrackFlushedF32 && !DeadResult && IsFlushedF32XmmOperand(Context, Op->Vector2);

    // H2-w352: Hoisted contiguous pure-f32x4 run dispatch (zero per-op diamonds).
    // H3-w298: In Mode 1 (0x1F80) and Mode 2 (0x9FC0), EmitFloatVectorOperand is a
    // pure LocalGet with zero side effects or traps; Wasm evaluates both operands
    // before writing Dest, so snapshotting through WasmSystemVectorLocal /
    // WasmSecondaryVectorLocal is dead (-4 ops / -8 B per f32x4 op on each path).
    if (Context.ForcedMxcsrRunMode != 0) {
      if (Context.ForcedMxcsrRunMode == 1) {
        if (!DeadResult) {
          EmitFloatVectorOperand(Context, Op->Vector1, IROp->Size, Operation);
          EmitFloatVectorOperand(Context, Op->Vector2, IROp->Size, Operation);
          EmitNativeVectorFloatBinaryOp(Function, Kind, IsF32);
          Function.LocalSet(WasmMemFastVecLocal);
          EmitAnyLaneTinyOrMinNormal(Function, WasmMemFastVecLocal, IsF32);
          Function.If();
          EmitFloatVectorOperand(Context, Op->Vector1, IROp->Size, Operation);
          Function.LocalSet(WasmSystemVectorLocal);
          EmitFloatVectorOperand(Context, Op->Vector2, IROp->Size, Operation);
          Function.LocalSet(WasmSecondaryVectorLocal);
          Function.LocalGet(WasmStateParameter);
          Function.I32Const(static_cast<int32_t>(RuntimeOperation(Kind)));
          Function.LocalGet(WasmSystemVectorLocal);
          Function.LocalGet(WasmSecondaryVectorLocal);
          Require(Context.EmitFastMemCall(WasmFastMemKind::VectorFloatBinaryF32Slow, Import),
                  "Wasm64 could not emit hoisted VF slow helper call");
          ClearUnusedFloatVectorLanes(Function, IROp->Size);
          Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
          EmitSSEStoredFaultExitIf(Context);
          Function.Else();
          Function.LocalGet(WasmMemFastVecLocal);
          ClearUnusedFloatVectorLanes(Function, IROp->Size);
          Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
          Function.End();
        }
        return;
      }
      if (Context.ForcedMxcsrRunMode == 2) {
        if (!DeadResult) {
          // H3-w306: Deduplicate FTZ input flush when Vector1 == Vector2 (e.g. mulps x, x).
          const bool SameVec = IsSameOperand(Op->Vector1, Op->Vector2);
          EmitFloatVectorOperand(Context, Op->Vector1, IROp->Size, Operation);
          if (!Src1Flushed) {
            Context.FastMem->EmitCall(Function,
                                      IsF32 ? WasmFastMemKind::FlushSubnormalsF32 : WasmFastMemKind::FlushSubnormalsF64, 0u);
            if (SameVec) {
              Function.LocalTee(WasmMemFastVecLocal);
              Function.LocalGet(WasmMemFastVecLocal);
            }
          } else if (SameVec) {
            EmitFloatVectorOperand(Context, Op->Vector1, IROp->Size, Operation);
          }
          if (!SameVec) {
            EmitFloatVectorOperand(Context, Op->Vector2, IROp->Size, Operation);
            if (!Src2Flushed) {
              Context.FastMem->EmitCall(Function,
                                        IsF32 ? WasmFastMemKind::FlushSubnormalsF32 : WasmFastMemKind::FlushSubnormalsF64, 0u);
            }
          }
          EmitNativeVectorFloatBinaryOp(Function, Kind, IsF32);
          Function.LocalSet(WasmMemFastVecLocal);
          EmitAnyLaneTinyOrMinNormal(Function, WasmMemFastVecLocal, IsF32);
          Function.If();
          EmitFloatVectorOperand(Context, Op->Vector1, IROp->Size, Operation);
          Function.LocalSet(WasmSystemVectorLocal);
          EmitFloatVectorOperand(Context, Op->Vector2, IROp->Size, Operation);
          Function.LocalSet(WasmSecondaryVectorLocal);
          Function.LocalGet(WasmStateParameter);
          Function.I32Const(static_cast<int32_t>(RuntimeOperation(Kind)));
          Function.LocalGet(WasmSystemVectorLocal);
          Function.LocalGet(WasmSecondaryVectorLocal);
          Require(Context.EmitFastMemCall(WasmFastMemKind::VectorFloatBinaryF32Slow, Import),
                  "Wasm64 could not emit hoisted VF slow helper call");
          ClearUnusedFloatVectorLanes(Function, IROp->Size);
          Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
          EmitSSEStoredFaultExitIf(Context);
          Function.Else();
          Function.LocalGet(WasmMemFastVecLocal);
          ClearUnusedFloatVectorLanes(Function, IROp->Size);
          Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
          Function.End();
          UpdateFlushedF32XmmDest(Context, CodeNode, TrackFlushedF32);
        }
        return;
      }
      // Mode 3: guaranteed slow path (MXCSR neither 0x1F80 nor 0x9FC0).
      EmitFloatVectorOperand(Context, Op->Vector1, IROp->Size, Operation);
      Function.LocalSet(WasmSystemVectorLocal);
      EmitFloatVectorOperand(Context, Op->Vector2, IROp->Size, Operation);
      Function.LocalSet(WasmSecondaryVectorLocal);
      Function.LocalGet(WasmStateParameter);
      Function.I32Const(static_cast<int32_t>(RuntimeOperation(Kind)));
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalGet(WasmSecondaryVectorLocal);
      Require(Context.EmitFastMemCall(WasmFastMemKind::VectorFloatBinaryF32Slow, Import),
              "Wasm64 could not emit hoisted VF slow helper call");
      if (DeadResult) {
        Function.Drop();
      } else {
        ClearUnusedFloatVectorLanes(Function, IROp->Size);
        Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
        UpdateFlushedF32XmmDest(Context, CodeNode, false);
      }
      EmitSSEStoredFaultExitIf(Context);
      return;
    }

    // Snapshot both vectors before executing any lane so source/destination
    // aliases remain safe. The runtime helper applies guest MXCSR behavior and
    // returns each lane's result and exception flags.
    EmitFloatVectorOperand(Context, Op->Vector1, IROp->Size, Operation);
    Function.LocalSet(WasmSystemVectorLocal);
    EmitFloatVectorOperand(Context, Op->Vector2, IROp->Size, Operation);
    Function.LocalSet(WasmSecondaryVectorLocal);

    auto EmitBoundaryFallbackOrCommit = [&]() {
      EmitAnyLaneTinyOrMinNormal(Function, WasmMemFastVecLocal, IsF32);
      Function.If();
      if (((IsF32 && LaneCount == 4) || (!IsF32 && LaneCount == 2)) && Context.FastMem != nullptr) {
        Function.LocalGet(WasmStateParameter);
        Function.I32Const(static_cast<int32_t>(RuntimeOperation(Kind)));
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmSecondaryVectorLocal);
        Require(Context.EmitFastMemCall(
                  IsF32 ? WasmFastMemKind::VectorFloatBinaryF32Slow : WasmFastMemKind::VectorFloatBinaryF64Slow, Import),
                "Wasm64 could not emit VF slow helper call");
        Function.LocalSet(WasmSystemVectorLocal);
        EmitSSEStoredFaultExitIf(Context);
      } else {
        EmitVectorFloatBinaryLanes(Context, ElementBytes, LaneCount, RuntimeOperation(Kind), Import, Operation);
      }
      Function.Else();
      Function.LocalGet(WasmMemFastVecLocal);
      Function.LocalSet(WasmSystemVectorLocal);
      Function.End();
    };

    EmitCheckDefaultMXCSR(Context);
    Function.IfLikely();
    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalGet(WasmSecondaryVectorLocal);
      EmitNativeVectorFloatBinaryOp(Function, Kind, IsF32);
      Function.LocalSet(WasmMemFastVecLocal);
      EmitBoundaryFallbackOrCommit();
    }
    Function.Else();
    // Fast IEEE-754 FTZ+DAZ path for MXCSR 0x9FC0; fall back to runtime helper
    // on subnormals or exact min_normal boundary so tiny-before-rounding FTZ
    // and UE|PE flags match x86 SSE (Z3-w332).
    EmitCheckFtzDazMXCSR(Context);
    Function.IfLikely();
    if (!DeadResult) {
      if (Src1Flushed) {
        Function.LocalGet(WasmSystemVectorLocal);
      } else {
        EmitFlushSubnormalsHelper(Context, WasmSystemVectorLocal, IsF32);
      }
      if (Src2Flushed) {
        Function.LocalGet(WasmSecondaryVectorLocal);
      } else {
        EmitFlushSubnormalsHelper(Context, WasmSecondaryVectorLocal, IsF32);
      }
      EmitNativeVectorFloatBinaryOp(Function, Kind, IsF32);
      Function.LocalSet(WasmMemFastVecLocal);
      EmitBoundaryFallbackOrCommit();
    }
    Function.Else();
    if (((IsF32 && LaneCount == 4) || (!IsF32 && LaneCount == 2)) && Context.FastMem != nullptr) {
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
    Function.End();
    Function.End();

    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      ClearUnusedFloatVectorLanes(Function, IROp->Size);
      Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
      UpdateFlushedF32XmmDest(Context, CodeNode, TrackFlushedF32);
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
    const bool TrackFlushedF32 = Context.HasHoistedDefaultMxcsr && IsF32 && LaneCount == 4 && Context.FastMem != nullptr;
    const bool SrcFlushed = TrackFlushedF32 && !DeadResult && IsFlushedF32XmmOperand(Context, Op->Vector);

    // H2-w352: Hoisted contiguous pure-f32x4 run dispatch (zero per-op diamonds).
    // H3-w298: Direct stack operand in Mode 1/2 skips dead WasmSystemVectorLocal round-trip.
    if (Context.ForcedMxcsrRunMode != 0) {
      if (Context.ForcedMxcsrRunMode == 1) {
        if (!DeadResult) {
          EmitFloatVectorOperand(Context, Op->Vector, IROp->Size, "VFSqrt");
          Function.F32x4Sqrt();
          ClearUnusedFloatVectorLanes(Function, IROp->Size);
          Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
        }
        return;
      }
      if (Context.ForcedMxcsrRunMode == 2) {
        if (!DeadResult) {
          EmitFloatVectorOperand(Context, Op->Vector, IROp->Size, "VFSqrt");
          if (!SrcFlushed) {
            Context.FastMem->EmitCall(Function,
                                      IsF32 ? WasmFastMemKind::FlushSubnormalsF32 : WasmFastMemKind::FlushSubnormalsF64, 0u);
          }
          Function.F32x4Sqrt();
          Context.FastMem->EmitCall(Function, WasmFastMemKind::FlushSubnormalsF32, 0u);
          ClearUnusedFloatVectorLanes(Function, IROp->Size);
          Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
          UpdateFlushedF32XmmDest(Context, CodeNode, TrackFlushedF32);
        }
        return;
      }
      // Mode 3: guaranteed slow path (MXCSR neither 0x1F80 nor 0x9FC0).
      EmitFloatVectorOperand(Context, Op->Vector, IROp->Size, "VFSqrt");
      Function.LocalSet(WasmSystemVectorLocal);
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmSystemVectorLocal);
      Require(Context.EmitFastMemCall(WasmFastMemKind::VectorFloatSqrtF32Slow, Import),
              "Wasm64 could not emit hoisted VFSqrt slow helper call");
      if (DeadResult) {
        Function.Drop();
      } else {
        ClearUnusedFloatVectorLanes(Function, IROp->Size);
        Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
        UpdateFlushedF32XmmDest(Context, CodeNode, false);
      }
      EmitSSEStoredFaultExitIf(Context);
      return;
    }

    // The source helper clears inactive lanes. Keep the original vector in the
    // system local and replace active lanes only after each runtime result.
    EmitFloatVectorOperand(Context, Op->Vector, IROp->Size, "VFSqrt");
    Function.LocalSet(WasmSystemVectorLocal);

    EmitCheckDefaultMXCSR(Context);
    Function.IfLikely();
    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      if (IsF32) {
        Function.F32x4Sqrt();
      } else {
        Function.F64x2Sqrt();
      }
      Function.LocalSet(WasmSystemVectorLocal);
    }
    Function.Else();
    EmitCheckFtzDazMXCSR(Context);
    Function.IfLikely();
    if (!DeadResult) {
      if (SrcFlushed) {
        Function.LocalGet(WasmSystemVectorLocal);
      } else {
        EmitFlushSubnormalsHelper(Context, WasmSystemVectorLocal, IsF32);
      }
      if (IsF32) {
        Function.F32x4Sqrt();
      } else {
        Function.F64x2Sqrt();
      }
      if (Context.FastMem != nullptr) {
        Context.FastMem->EmitCall(Function,
                                  IsF32 ? WasmFastMemKind::FlushSubnormalsF32 : WasmFastMemKind::FlushSubnormalsF64, 0u);
      } else {
        Function.LocalSet(WasmMemFastVecLocal);
        EmitFlushSubnormalsToZero(Function, WasmMemFastVecLocal, IsF32);
      }
      Function.LocalSet(WasmSystemVectorLocal);
    }
    Function.Else();
    if (((IsF32 && LaneCount == 4) || (!IsF32 && LaneCount == 2)) && Context.FastMem != nullptr) {
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmSystemVectorLocal);
      Require(Context.EmitFastMemCall(
                IsF32 ? WasmFastMemKind::VectorFloatSqrtF32Slow : WasmFastMemKind::VectorFloatSqrtF64Slow, Import),
              "Wasm64 could not emit VF sqrt slow helper call");
      if (DeadResult) {
        Function.Drop();
      } else {
        Function.LocalSet(WasmSystemVectorLocal);
      }
      EmitSSEStoredFaultExitIf(Context);
    } else {
      EmitVectorFloatSqrtLanes(Context, ElementBytes, LaneCount, Import);
    }
    Function.End();
    Function.End();

    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      ClearUnusedFloatVectorLanes(Function, IROp->Size);
      Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
      UpdateFlushedF32XmmDest(Context, CodeNode, TrackFlushedF32);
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
  EmitCheckDefaultMXCSR(Context);
  Function.IfLikely();
  EmitNativeVecMulAdd();
  Function.Else();
  Function.LocalGet(WasmStateParameter);
  Require(Function.I32Load(MXCSROffset, 2), "Wasm64 could not load MXCSR for vector FMA FTZ/DAZ fast-path");
  Function.I32Const(0xFFC0);
  Function.I32And();
  Function.I32Const(0x9FC0);
  Function.I32Eq();
  Function.IfLikely();
  if (!DeadResult) {
    // H3-w278: Reuse H3-w274 uint64_t FlushedF32XmmMask (FPR + FPRFixed) to
    // skip redundant input flushes on already-flushed 0x9FC0 f32x4 operands.
    const bool TrackFlushedF32 = Context.HasHoistedDefaultMxcsr && IsF32 && LaneCount == 4 && Context.FastMem != nullptr;
    const bool Mul1Flushed = TrackFlushedF32 && IsFlushedF32XmmOperand(Context, Op->Mul1);
    const bool Mul2Flushed = TrackFlushedF32 && IsFlushedF32XmmOperand(Context, Op->Mul2);
    const bool AccFlushed = TrackFlushedF32 && IsFlushedF32XmmOperand(Context, Op->Acc);
    auto EmitMaybeFlush = [&](uint32_t Local, bool AlreadyFlushed) {
      if (AlreadyFlushed) Function.LocalGet(Local);
      else EmitFlushSubnormalsHelper(Context, Local, IsF32);
    };
    EmitFloatVectorOperand(Context, Op->Mul1, IROp->Size, "WasmVectorFloatMulAdd");
    Function.LocalSet(WasmSystemVectorLocal);
    EmitFloatVectorOperand(Context, Op->Mul2, IROp->Size, "WasmVectorFloatMulAdd");
    Function.LocalSet(WasmSecondaryVectorLocal);
    EmitFloatVectorOperand(Context, Op->Acc, IROp->Size, "WasmVectorFloatMulAdd");
    Function.LocalSet(WasmMemFastVecLocal);
    if (Context.SystemImports != nullptr && Context.SystemImports->UseRelaxedFma) {
      EmitMaybeFlush(WasmSystemVectorLocal, Mul1Flushed);
      EmitMaybeFlush(WasmSecondaryVectorLocal, Mul2Flushed);
      EmitMaybeFlush(WasmMemFastVecLocal, AccFlushed);
      if (IsF32) {
        if (Op->Subtract) Function.F32x4RelaxedNmadd();
        else Function.F32x4RelaxedMadd();
      } else {
        if (Op->Subtract) Function.F64x2RelaxedNmadd();
        else Function.F64x2RelaxedMadd();
      }
    } else {
      EmitMaybeFlush(WasmMemFastVecLocal, AccFlushed);
      EmitMaybeFlush(WasmSystemVectorLocal, Mul1Flushed);
      EmitMaybeFlush(WasmSecondaryVectorLocal, Mul2Flushed);
      EmitNativeVectorFloatBinaryOp(Function, FloatBinaryKind::Mul, IsF32);
      EmitNativeVectorFloatBinaryOp(Function, Op->Subtract ? FloatBinaryKind::Sub : FloatBinaryKind::Add, IsF32);
    }
    Function.LocalSet(WasmMemFastVecLocal);
    EmitFlushSubnormalsHelper(Context, WasmMemFastVecLocal, IsF32);
    ClearUnusedFloatVectorLanes(Function, IROp->Size);
    Function.LocalSet(VectorFloatDestinationLocal(CodeNode));
    UpdateFlushedF32XmmDest(Context, CodeNode, TrackFlushedF32);
  }
  Function.Else();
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
  }
  Function.End();
  Function.End();
}
} // namespace FEXCore::CPU::Wasm64
