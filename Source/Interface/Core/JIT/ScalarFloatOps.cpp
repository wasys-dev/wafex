// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "Interface/Core/Helpers/SSEFloat.h"
#include "SSEExceptionOps.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace FEXCore::CPU::Wasm64 {
namespace {
  bool IsDeadScalarFloatResult(IR::Ref CodeNode, std::string_view Operation) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  bool ValidateScalarFloatSizes(const IR::IROp_Header* IROp, std::string_view OpLabel) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} currently supports only 128-bit vectors (got {} bits)",
            OpLabel, static_cast<uint8_t>(IROp->Size) * 8);
    const bool IsF32 = IROp->ElementSize == IR::OpSize::i32Bit;
    const bool IsF64 = IROp->ElementSize == IR::OpSize::i64Bit;
    Require(IsF32 || IsF64, "Wasm64 {} supports only f32/f64 elements (got {} bits)",
            OpLabel, static_cast<uint8_t>(IROp->ElementSize) * 8);
    return IsF32;
  }

  uint32_t ScalarFloatDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 scalar float result FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 scalar float fixed FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 scalar float result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  void EmitScalarFloatLaneBits(CodeEmitter::FunctionEmitter& Function, bool IsF32) {
    if (IsF32) {
      Require(Function.I32x4ExtractLane(0), "Wasm64 could not extract scalar f32 arithmetic bits");
      Function.I64ExtendI32U();
    } else {
      Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract scalar f64 arithmetic bits");
    }
  }

  void EmitScalarFloatBits(LoweringContext& Context, IR::OrderedNodeWrapper Vector, bool IsF32) {
    EmitFPRValue(Context.Function, Context.IR, Vector);
    EmitScalarFloatLaneBits(Context.Function, IsF32);
  }

  WasmSSEOperation ScalarFloatOperation(IR::IROps Opcode) {
    switch (Opcode) {
    case IR::IROps::OP_VFADDSCALARINSERT: return WasmSSEOperation::Add;
    case IR::IROps::OP_VFSUBSCALARINSERT: return WasmSSEOperation::Subtract;
    case IR::IROps::OP_VFMULSCALARINSERT: return WasmSSEOperation::Multiply;
    case IR::IROps::OP_VFDIVSCALARINSERT: return WasmSSEOperation::Divide;
    default:
      Require(false, "Wasm64 scalar float arithmetic has unexpected opcode {}", static_cast<uint32_t>(Opcode));
      return WasmSSEOperation::Add;
    }
  }

  uint32_t RequireSSEFloatImport(LoweringContext& Context, bool IsF32) {
    Require(Context.SystemImports != nullptr, "Wasm64 scalar float arithmetic has no system import table");
    const auto& Import = IsF32 ? Context.SystemImports->SSEFloat32 : Context.SystemImports->SSEFloat64;
    Require(Import.has_value(), "Wasm64 scalar {} arithmetic has no SSE runtime import", IsF32 ? "f32" : "f64");
    return *Import;
  }

  template <typename EmitOperandsFn>
  void EmitScalarFloatCallAndInsert(LoweringContext& Context, IR::Ref CodeNode, bool IsF32, uint32_t Import,
                                    WasmSSEOperation Operation, bool DeadResult, EmitOperandsFn&& EmitOperands) {
    auto& Function = Context.Function;
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(Operation));
    EmitOperands();
    Context.CallImport(Import);
    Function.LocalSet(WasmSecondaryVectorLocal);

    if (!DeadResult) {
      Function.LocalGet(WasmSecondaryVectorLocal);
      Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract scalar SSE arithmetic result bits");
      Function.LocalSet(WasmArithmeticResultLocal);
    }
    Function.LocalGet(WasmSecondaryVectorLocal);
    Require(Function.I64x2ExtractLane(1), "Wasm64 could not extract scalar SSE arithmetic flags");
    Function.LocalSet(WasmForeignGenerationLocal);
    EmitSSEArithmeticExceptionIf(Context, WasmForeignGenerationLocal);

    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalGet(WasmArithmeticResultLocal);
      if (IsF32) {
        Function.I32WrapI64();
        Require(Function.I32x4ReplaceLane(0), "Wasm64 could not insert scalar f32 arithmetic result");
      } else {
        Require(Function.I64x2ReplaceLane(0), "Wasm64 could not insert scalar f64 arithmetic result");
      }
      Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
    }
  }

  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);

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
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR for scalar float fast-path");
    Function.I64Const(0xFFC0);
    Function.I64And();
    Function.I64Const(0x1F80);
    Function.I64Eq();
  }

  void EmitScalarFloatLaneValue(CodeEmitter::FunctionEmitter& Function, bool IsF32) {
    if (IsF32) {
      Require(Function.F32x4ExtractLane(0), "Wasm64 could not extract scalar f32 operand");
    } else {
      Require(Function.F64x2ExtractLane(0), "Wasm64 could not extract scalar f64 operand");
    }
  }

  void EmitInsertScalarFloatResult(CodeEmitter::FunctionEmitter& Function, bool IsF32) {
    if (IsF32) {
      Require(Function.F32x4ReplaceLane(0), "Wasm64 could not insert native scalar f32 result");
    } else {
      Require(Function.F64x2ReplaceLane(0), "Wasm64 could not insert native scalar f64 result");
    }
  }

  // Z3-w331: Capture native scalar float result bits into WasmArithmeticResultLocal
  // and push i32 == 1 iff 0 < |result| <= min_normal (subnormal or exact min_normal
  // boundary where tiny-before-rounding FTZ or UE|PE flags must match x86 SSE).
  void EmitCaptureAndCheckUnderflowBoundary(CodeEmitter::FunctionEmitter& Function, bool IsF32) {
    if (IsF32) {
      Function.I32ReinterpretF32();
      Function.I64ExtendI32U();
      Function.LocalTee(WasmArithmeticResultLocal);
      Function.I64Const(0x7FFFFFFF);
      Function.I64And();
      Function.I64Const(1);
      Function.I64Sub();
      Function.I64Const(0x00800000);
      Function.I64LtU();
    } else {
      Function.I64ReinterpretF64();
      Function.LocalTee(WasmArithmeticResultLocal);
      Function.I64Const(INT64_C(0x7FFFFFFFFFFFFFFF));
      Function.I64And();
      Function.I64Const(1);
      Function.I64Sub();
      Function.I64Const(INT64_C(0x0010000000000000));
      Function.I64LtU();
    }
  }

  void EmitInsertScalarFloatResultBits(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, bool IsF32) {
    Function.LocalGet(BitsLocal);
    if (IsF32) {
      Function.I32WrapI64();
      Require(Function.I32x4ReplaceLane(0), "Wasm64 could not insert native scalar f32 result bits");
    } else {
      Require(Function.I64x2ReplaceLane(0), "Wasm64 could not insert native scalar f64 result bits");
    }
  }

  void EmitNativeScalarFloatBinaryOp(CodeEmitter::FunctionEmitter& Function, IR::IROps Opcode, bool IsF32) {
    switch (Opcode) {
    case IR::IROps::OP_VFADDSCALARINSERT:
      if (IsF32) {
        Function.F32Add();
      } else {
        Function.F64Add();
      }
      return;
    case IR::IROps::OP_VFSUBSCALARINSERT:
      if (IsF32) {
        Function.F32Sub();
      } else {
        Function.F64Sub();
      }
      return;
    case IR::IROps::OP_VFMULSCALARINSERT:
      if (IsF32) {
        Function.F32Mul();
      } else {
        Function.F64Mul();
      }
      return;
    case IR::IROps::OP_VFDIVSCALARINSERT:
      if (IsF32) {
        Function.F32Div();
      } else {
        Function.F64Div();
      }
      return;
    default:
      Require(false, "Wasm64 scalar float arithmetic has unexpected opcode {}", static_cast<uint32_t>(Opcode));
      return;
    }
  }

  void EmitScalarFloatValueFromBits(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, bool IsF32) {
    Function.LocalGet(BitsLocal);
    if (IsF32) {
      Function.I32WrapI64();
      Function.F32ReinterpretI32();
    } else {
      Function.F64ReinterpretI64();
    }
  }

  void EmitScalarFloatBitsAreNormalFinite(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, bool IsF32) {
    const uint64_t MagnitudeMask = IsF32 ? UINT64_C(0x7fffffff) : UINT64_C(0x7fffffffffffffff);
    const uint64_t MinNormal = IsF32 ? UINT64_C(0x00800000) : UINT64_C(0x0010000000000000);
    const uint64_t Infinity = IsF32 ? UINT64_C(0x7f800000) : UINT64_C(0x7ff0000000000000);

    // Strictly above MIN_NORMAL excludes zero, subnormals, and the boundary
    // where a rounded result could underflow. Below infinity also excludes
    // infinities and all NaNs.
    Function.LocalGet(BitsLocal);
    Function.I64Const(static_cast<int64_t>(MagnitudeMask));
    Function.I64And();
    Function.I64Const(static_cast<int64_t>(MinNormal));
    Function.I64GtU();
    Function.LocalGet(BitsLocal);
    Function.I64Const(static_cast<int64_t>(MagnitudeMask));
    Function.I64And();
    Function.I64Const(static_cast<int64_t>(Infinity));
    Function.I64LtU();
    Function.I32And();
  }

  void EmitX86ScalarFloatBinarySafeFastPath(LoweringContext& Context, IR::Ref CodeNode, bool IsF32,
                                            IR::OrderedNodeWrapper Vector1, IR::OrderedNodeWrapper Vector2,
                                            bool SameOperand, bool DeadResult, IR::IROps Opcode,
                                            uint32_t Import, WasmSSEOperation Operation) {
    auto& Function = Context.Function;

    // Keep the source vector available for both the scalar insert and exact
    // fallback, including destination/source aliasing.
    if (!DeadResult) {
      EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
      Function.LocalSet(WasmSystemVectorLocal);
    }

    // The fast result is accepted only for RN, masked exceptions, PE already
    // sticky, and finite normal inputs and output. Every rejected case calls
    // the SSE helper, including dead results that still need MXCSR updates.
    Function.I64Const(0);
    Function.LocalSet(WasmScratchLocal2);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR for scalar float safe fast-path");
    Function.I64Const(0xFFE0); // FTZ, DAZ, RC, exception masks, and PE sticky.
    Function.I64And();
    Function.I64Const(0x1FA0); // DAZ off, RN, all exceptions masked, PE already set.
    Function.I64Eq();
    Function.IfLikely();
    if (DeadResult) {
      EmitScalarFloatBits(Context, Vector1, IsF32);
    } else {
      Function.LocalGet(WasmSystemVectorLocal);
      EmitScalarFloatLaneBits(Function, IsF32);
    }
    Function.LocalSet(WasmScratchLocal0);
    if (SameOperand) {
      Function.LocalGet(WasmScratchLocal0);
    } else {
      EmitScalarFloatBits(Context, Vector2, IsF32);
    }
    Function.LocalSet(WasmScratchLocal1);
    EmitScalarFloatBitsAreNormalFinite(Function, WasmScratchLocal0, IsF32);
    EmitScalarFloatBitsAreNormalFinite(Function, WasmScratchLocal1, IsF32);
    Function.I32And();
    Function.IfLikely();
    EmitScalarFloatValueFromBits(Function, WasmScratchLocal0, IsF32);
    EmitScalarFloatValueFromBits(Function, WasmScratchLocal1, IsF32);
    EmitNativeScalarFloatBinaryOp(Function, Opcode, IsF32);
    if (IsF32) {
      Function.I32ReinterpretF32();
      Function.I64ExtendI32U();
    } else {
      Function.I64ReinterpretF64();
    }
    Function.LocalSet(WasmArithmeticResultLocal);
    EmitScalarFloatBitsAreNormalFinite(Function, WasmArithmeticResultLocal, IsF32);
    Function.IfLikely();
    Function.I64Const(1);
    Function.LocalSet(WasmScratchLocal2);
    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      EmitInsertScalarFloatResultBits(Function, WasmArithmeticResultLocal, IsF32);
      Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
    }
    Function.End();
    Function.End();
    Function.End();

    Function.LocalGet(WasmScratchLocal2);
    Function.I64Eqz();
    Function.If();
    EmitScalarFloatCallAndInsert(Context, CodeNode, IsF32, Import, Operation, DeadResult, [&]() {
      if (!DeadResult) {
        Function.LocalGet(WasmSystemVectorLocal);
        EmitScalarFloatLaneBits(Function, IsF32);
        if (SameOperand) {
          Function.LocalGet(WasmSystemVectorLocal);
          EmitScalarFloatLaneBits(Function, IsF32);
        } else {
          EmitScalarFloatBits(Context, Vector2, IsF32);
        }
      } else {
        EmitScalarFloatBits(Context, Vector1, IsF32);
        if (SameOperand) {
          EmitScalarFloatBits(Context, Vector1, IsF32);
        } else {
          EmitScalarFloatBits(Context, Vector2, IsF32);
        }
      }
    });
    Function.End();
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

  // H3-w299: Flush a scalar float result directly on the Wasm stack without
  // round-tripping through WasmSystemVectorLocal / WasmMemFastVecLocal.
  void EmitSplatFlushScalarResult(LoweringContext& Context, bool IsF32) {
    auto& Function = Context.Function;
    if (IsF32) {
      Function.I32ReinterpretF32();
      Function.I32x4Splat();
    } else {
      Function.I64ReinterpretF64();
      Function.I64x2Splat();
    }
    Require(Context.FastMem != nullptr, "Wasm64 hoisted scalar float FTZ requires FastMem helper");
    Context.FastMem->EmitCall(Function,
                              IsF32 ? WasmFastMemKind::FlushSubnormalsF32 : WasmFastMemKind::FlushSubnormalsF64, 0u);
    EmitScalarFloatLaneValue(Function, IsF32);
  }

  bool IsFlushedScalarF32Operand(const LoweringContext& Context, bool IsF32, IR::OrderedNodeWrapper W) noexcept {
    // H3-w291: Handle immediate post-RA PhysicalRegister wrappers (matching VectorOps.cpp:161).
    if (!Context.HasHoistedDefaultMxcsr || !IsF32 || Context.FastMem == nullptr || W.IsInvalid()) {
      return false;
    }
    const IR::PhysicalRegister Reg = W.IsImmediate() ? IR::PhysicalRegister {W} : IR::PhysicalRegister {Context.IR.GetNode(W)};
    const auto Bit = LoweringContext::FlushedF32XmmBit(Reg);
    return Bit.has_value() && (Context.FlushedF32XmmMask & (UINT64_C(1) << *Bit)) != 0;
  }

  void EmitScalarFloatBinary(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, IR::OrderedNodeWrapper Vector1,
                             IR::OrderedNodeWrapper Vector2, bool ZeroUpperBits, IR::IROps Opcode) {
    (void)ZeroUpperBits; // A 128-bit Wasm value has no upper XMM/YMM half to clear.
    const bool IsF32 = ValidateScalarFloatSizes(IROp, "scalar float operations");
    const bool DeadResult = IsDeadScalarFloatResult(CodeNode, IR::GetName(IROp->Op));
    const bool SameOperand = IsSameOperand(Vector1, Vector2);
    auto& Function = Context.Function;

    if (Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath) {
      if (!DeadResult) {
        const bool DirectFPR1 = [&]() {
          if (Vector1.IsImmediate()) {
            const IR::PhysicalRegister Reg1(Vector1);
            return Reg1.AsRegClass() == IR::RegClass::FPR || Reg1.AsRegClass() == IR::RegClass::FPRFixed;
          }
          if (!Vector1.IsPointer()) {
            return false;
          }
          const IR::Ref Node1 = Context.IR.GetNode(Vector1);
          const IR::OpSize Size1 = Context.IR.GetOp<IR::IROp_Header>(Node1)->Size;
          if (Size1 != IR::OpSize::i32Bit && Size1 != IR::OpSize::i64Bit && Size1 != IR::OpSize::i128Bit) {
            return false;
          }
          const IR::PhysicalRegister Reg1(Node1);
          return Reg1.AsRegClass() == IR::RegClass::FPR || Reg1.AsRegClass() == IR::RegClass::FPRFixed;
        }();
        if (DirectFPR1) {
          EmitFPRValue(Function, Context.IR, Vector1);
          EmitFPRValue(Function, Context.IR, Vector1);
          EmitScalarFloatLaneValue(Function, IsF32);
          EmitFPRValue(Function, Context.IR, SameOperand ? Vector1 : Vector2);
        } else {
          EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
          Function.LocalTee(WasmSystemVectorLocal);
          Function.LocalGet(WasmSystemVectorLocal);
          EmitScalarFloatLaneValue(Function, IsF32);
          if (SameOperand) {
            Function.LocalGet(WasmSystemVectorLocal);
          } else {
            EmitFPRValue(Function, Context.IR, Vector2);
          }
        }
        EmitScalarFloatLaneValue(Function, IsF32);
        EmitNativeScalarFloatBinaryOp(Function, Opcode, IsF32);
        EmitInsertScalarFloatResult(Function, IsF32);
        Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
      }
      return;
    }

    const uint32_t Import = RequireSSEFloatImport(Context, IsF32);
    const WasmSSEOperation Operation = ScalarFloatOperation(Opcode);

    if (Context.SystemImports->IsX86Guest) {
      EmitX86ScalarFloatBinarySafeFastPath(Context, CodeNode, IsF32, Vector1, Vector2, SameOperand, DeadResult,
                                           Opcode, Import, Operation);
      return;
    }

    // H3-w299: Hoisted MXCSR run direct-stack lowering (zero scratch-vector spills).
    // Preserves upper 3 lanes of Vector1 untouched and handles D==A, D==B, A==B==D.
    if (Context.ForcedMxcsrRunMode != 0) {
      if (Context.ForcedMxcsrRunMode == 1) {
        if (!DeadResult) {
          EmitFPRValue(Function, Context.IR, Vector1);
          EmitScalarFloatLaneValue(Function, IsF32);
          EmitFPRValue(Function, Context.IR, SameOperand ? Vector1 : Vector2);
          EmitScalarFloatLaneValue(Function, IsF32);
          EmitNativeScalarFloatBinaryOp(Function, Opcode, IsF32);
          EmitCaptureAndCheckUnderflowBoundary(Function, IsF32);
          Function.If();
          EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
          Function.LocalSet(WasmSystemVectorLocal);
          EmitScalarFloatCallAndInsert(Context, CodeNode, IsF32, Import, Operation, false, [&]() {
            Function.LocalGet(WasmSystemVectorLocal);
            EmitScalarFloatLaneBits(Function, IsF32);
            if (SameOperand) {
              Function.LocalGet(WasmSystemVectorLocal);
              EmitScalarFloatLaneBits(Function, IsF32);
            } else {
              EmitScalarFloatBits(Context, Vector2, IsF32);
            }
          });
          Function.Else();
          EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
          EmitInsertScalarFloatResultBits(Function, WasmArithmeticResultLocal, IsF32);
          Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
          Function.End();
        }
        return;
      }
      if (Context.ForcedMxcsrRunMode == 2) {
        if (!DeadResult) {
          Require(Context.FastMem != nullptr, "Wasm64 hoisted scalar float FTZ requires FastMem helper");
          const bool Src1Flushed = IsFlushedScalarF32Operand(Context, IsF32, Vector1);
          const bool Src2Flushed = SameOperand ? Src1Flushed : IsFlushedScalarF32Operand(Context, IsF32, Vector2);
          EmitFPRValue(Function, Context.IR, Vector1);
          if (!Src1Flushed) {
            Context.FastMem->EmitCall(Function,
                                      IsF32 ? WasmFastMemKind::FlushSubnormalsF32 : WasmFastMemKind::FlushSubnormalsF64, 0u);
          }
          EmitScalarFloatLaneValue(Function, IsF32);
          EmitFPRValue(Function, Context.IR, SameOperand ? Vector1 : Vector2);
          if (!Src2Flushed) {
            Context.FastMem->EmitCall(Function,
                                      IsF32 ? WasmFastMemKind::FlushSubnormalsF32 : WasmFastMemKind::FlushSubnormalsF64, 0u);
          }
          EmitScalarFloatLaneValue(Function, IsF32);
          EmitNativeScalarFloatBinaryOp(Function, Opcode, IsF32);
          EmitCaptureAndCheckUnderflowBoundary(Function, IsF32);
          Function.If();
          EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
          Function.LocalSet(WasmSystemVectorLocal);
          EmitScalarFloatCallAndInsert(Context, CodeNode, IsF32, Import, Operation, false, [&]() {
            Function.LocalGet(WasmSystemVectorLocal);
            EmitScalarFloatLaneBits(Function, IsF32);
            if (SameOperand) {
              Function.LocalGet(WasmSystemVectorLocal);
              EmitScalarFloatLaneBits(Function, IsF32);
            } else {
              EmitScalarFloatBits(Context, Vector2, IsF32);
            }
          });
          Function.Else();
          EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
          EmitInsertScalarFloatResultBits(Function, WasmArithmeticResultLocal, IsF32);
          Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
          Function.End();
        }
        return;
      }
      // Mode 3: guaranteed slow path (MXCSR neither 0x1F80 nor 0x9FC0).
      if (!DeadResult) {
        EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
        Function.LocalSet(WasmSystemVectorLocal);
      }
      EmitScalarFloatCallAndInsert(Context, CodeNode, IsF32, Import, Operation, DeadResult, [&]() {
        if (!DeadResult) {
          Function.LocalGet(WasmSystemVectorLocal);
          EmitScalarFloatLaneBits(Function, IsF32);
          if (SameOperand) {
            Function.LocalGet(WasmSystemVectorLocal);
            EmitScalarFloatLaneBits(Function, IsF32);
          } else {
            EmitScalarFloatBits(Context, Vector2, IsF32);
          }
        } else {
          EmitScalarFloatBits(Context, Vector1, IsF32);
          if (SameOperand) {
            EmitScalarFloatBits(Context, Vector1, IsF32);
          } else {
            EmitScalarFloatBits(Context, Vector2, IsF32);
          }
        }
      });
      return;
    }

    // Hold the original Vector1 until exception delivery is checked when the
    // result is live. In VEX forms it may differ from destination on #XM.
    if (!DeadResult) {
      EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
      Function.LocalSet(WasmSystemVectorLocal);
    }

    EmitCheckDefaultMXCSR(Context);
    Function.IfLikely();
    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      EmitScalarFloatLaneValue(Function, IsF32);
      if (SameOperand) {
        Function.LocalGet(WasmSystemVectorLocal);
      } else {
        EmitFPRValue(Function, Context.IR, Vector2);
      }
      EmitScalarFloatLaneValue(Function, IsF32);
      EmitNativeScalarFloatBinaryOp(Function, Opcode, IsF32);
      EmitCaptureAndCheckUnderflowBoundary(Function, IsF32);
      Function.If();
      EmitScalarFloatCallAndInsert(Context, CodeNode, IsF32, Import, Operation, false, [&]() {
        Function.LocalGet(WasmSystemVectorLocal);
        EmitScalarFloatLaneBits(Function, IsF32);
        if (SameOperand) {
          Function.LocalGet(WasmSystemVectorLocal);
          EmitScalarFloatLaneBits(Function, IsF32);
        } else {
          EmitScalarFloatBits(Context, Vector2, IsF32);
        }
      });
      Function.Else();
      Function.LocalGet(WasmSystemVectorLocal);
      EmitInsertScalarFloatResultBits(Function, WasmArithmeticResultLocal, IsF32);
      Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
      Function.End();
    }
    Function.Else();
    // Fast bit-exact IEEE-754 FTZ+DAZ path for MXCSR 0x9FC0 (RNE + all exceptions masked).
    EmitCheckFtzDazMXCSR(Context);
    Function.IfLikely();
    if (!DeadResult) {
      // H3-w306: Reuse H3-w299 direct-stack splat flush & IsFlushedScalarF32Operand
      // on unhoisted 0x9FC0 path, keeping original WasmSystemVectorLocal upper lanes intact.
      const bool Src1Flushed = IsFlushedScalarF32Operand(Context, IsF32, Vector1);
      const bool Src2Flushed = SameOperand ? Src1Flushed : IsFlushedScalarF32Operand(Context, IsF32, Vector2);
      if (Context.FastMem != nullptr) {
        if (Src1Flushed) {
          Function.LocalGet(WasmSystemVectorLocal);
        } else {
          EmitFlushSubnormalsHelper(Context, WasmSystemVectorLocal, IsF32);
        }
        if (SameOperand) {
          if (!Src1Flushed) {
            Function.LocalTee(WasmMemFastVecLocal);
          }
          EmitScalarFloatLaneValue(Function, IsF32);
          Function.LocalGet(Src1Flushed ? WasmSystemVectorLocal : WasmMemFastVecLocal);
        } else {
          EmitScalarFloatLaneValue(Function, IsF32);
          EmitFPRValue(Function, Context.IR, Vector2);
          if (!Src2Flushed) {
            Context.FastMem->EmitCall(Function,
                                      IsF32 ? WasmFastMemKind::FlushSubnormalsF32 : WasmFastMemKind::FlushSubnormalsF64, 0u);
          }
        }
        EmitScalarFloatLaneValue(Function, IsF32);
        EmitNativeScalarFloatBinaryOp(Function, Opcode, IsF32);
      } else {
        EmitFlushSubnormalsHelper(Context, WasmSystemVectorLocal, IsF32);
        Function.LocalSet(WasmMemFastVecLocal);
        if (!SameOperand) {
          EmitFPRValue(Function, Context.IR, Vector2);
          Function.LocalSet(WasmSecondaryVectorLocal);
          EmitFlushSubnormalsHelper(Context, WasmSecondaryVectorLocal, IsF32);
          Function.LocalSet(WasmSecondaryVectorLocal);
        }
        Function.LocalGet(WasmMemFastVecLocal);
        EmitScalarFloatLaneValue(Function, IsF32);
        Function.LocalGet(SameOperand ? WasmMemFastVecLocal : WasmSecondaryVectorLocal);
        EmitScalarFloatLaneValue(Function, IsF32);
        EmitNativeScalarFloatBinaryOp(Function, Opcode, IsF32);
      }
      EmitCaptureAndCheckUnderflowBoundary(Function, IsF32);
      Function.If();
      EmitScalarFloatCallAndInsert(Context, CodeNode, IsF32, Import, Operation, false, [&]() {
        Function.LocalGet(WasmSystemVectorLocal);
        EmitScalarFloatLaneBits(Function, IsF32);
        if (SameOperand) {
          Function.LocalGet(WasmSystemVectorLocal);
          EmitScalarFloatLaneBits(Function, IsF32);
        } else {
          EmitScalarFloatBits(Context, Vector2, IsF32);
        }
      });
      Function.Else();
      Function.LocalGet(WasmSystemVectorLocal);
      EmitInsertScalarFloatResultBits(Function, WasmArithmeticResultLocal, IsF32);
      Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
      Function.End();
    }
    Function.Else();
    EmitScalarFloatCallAndInsert(Context, CodeNode, IsF32, Import, Operation, DeadResult, [&]() {
      if (!DeadResult) {
        Function.LocalGet(WasmSystemVectorLocal);
        EmitScalarFloatLaneBits(Function, IsF32);
        if (SameOperand) {
          Function.LocalGet(WasmSystemVectorLocal);
          EmitScalarFloatLaneBits(Function, IsF32);
        } else {
          EmitScalarFloatBits(Context, Vector2, IsF32);
        }
      } else {
        EmitScalarFloatBits(Context, Vector1, IsF32);
        if (SameOperand) {
          EmitScalarFloatBits(Context, Vector1, IsF32);
        } else {
          EmitScalarFloatBits(Context, Vector2, IsF32);
        }
      }
    });
    Function.End();
    Function.End();
  }

  void EmitScalarFloatSqrt(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, IR::OrderedNodeWrapper Vector1,
                           IR::OrderedNodeWrapper Vector2, bool ZeroUpperBits) {
    (void)ZeroUpperBits; // This flag clears the upper YMM half for 256-bit operations only.
    const bool IsF32 = ValidateScalarFloatSizes(IROp, "scalar sqrt");
    const bool DeadResult = IsDeadScalarFloatResult(CodeNode, IR::GetName(IROp->Op));
    const bool SameOperand = IsSameOperand(Vector1, Vector2);
    auto& Function = Context.Function;

    if (Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath) {
      if (!DeadResult) {
        EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
        EmitFPRValue(Function, Context.IR, SameOperand ? Vector1 : Vector2);
        EmitScalarFloatLaneValue(Function, IsF32);
        if (IsF32) {
          Function.F32Sqrt();
        } else {
          Function.F64Sqrt();
        }
        EmitInsertScalarFloatResult(Function, IsF32);
        Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
      }
      return;
    }

    const uint32_t Import = RequireSSEFloatImport(Context, IsF32);

    // H3-w299: Hoisted MXCSR run direct-stack lowering for sqrtss/sqrtsd
    // (zero WasmSystemVectorLocal / WasmSecondaryVectorLocal / WasmMemFastVecLocal spills).
    if (Context.ForcedMxcsrRunMode != 0) {
      if (Context.ForcedMxcsrRunMode == 1) {
        if (!DeadResult) {
          EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
          EmitFPRValue(Function, Context.IR, SameOperand ? Vector1 : Vector2);
          EmitScalarFloatLaneValue(Function, IsF32);
          if (IsF32) {
            Function.F32Sqrt();
          } else {
            Function.F64Sqrt();
          }
          EmitInsertScalarFloatResult(Function, IsF32);
          Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
        }
        return;
      }
      if (Context.ForcedMxcsrRunMode == 2) {
        if (!DeadResult) {
          Require(Context.FastMem != nullptr, "Wasm64 hoisted scalar sqrt FTZ requires FastMem helper");
          const IR::OrderedNodeWrapper SrcNode = SameOperand ? Vector1 : Vector2;
          const bool SrcFlushed = IsFlushedScalarF32Operand(Context, IsF32, SrcNode);
          EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
          EmitFPRValue(Function, Context.IR, SrcNode);
          if (!SrcFlushed) {
            Context.FastMem->EmitCall(Function,
                                      IsF32 ? WasmFastMemKind::FlushSubnormalsF32 : WasmFastMemKind::FlushSubnormalsF64, 0u);
          }
          EmitScalarFloatLaneValue(Function, IsF32);
          if (IsF32) {
            Function.F32Sqrt();
          } else {
            Function.F64Sqrt();
          }
          EmitSplatFlushScalarResult(Context, IsF32);
          EmitInsertScalarFloatResult(Function, IsF32);
          Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
        }
        return;
      }
      // Mode 3: guaranteed slow path (MXCSR neither 0x1F80 nor 0x9FC0).
      if (!DeadResult) {
        EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
        Function.LocalSet(WasmSystemVectorLocal);
      }
      EmitScalarFloatCallAndInsert(Context, CodeNode, IsF32, Import, WasmSSEOperation::SquareRoot, DeadResult, [&]() {
        if (!DeadResult && SameOperand) {
          Function.LocalGet(WasmSystemVectorLocal);
          EmitScalarFloatLaneBits(Function, IsF32);
        } else {
          EmitScalarFloatBits(Context, Vector2, IsF32);
        }
        Function.I64Const(0);
      });
      return;
    }

    // Vector1 supplies the untouched scalar-result lanes when live. Vector2
    // supplies the sqrt operand; the runtime helper applies MXCSR rules.
    if (!DeadResult) {
      EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
      Function.LocalSet(WasmSystemVectorLocal);
    }

    EmitCheckDefaultMXCSR(Context);
    Function.IfLikely();
    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      if (SameOperand) {
        Function.LocalGet(WasmSystemVectorLocal);
      } else {
        EmitFPRValue(Function, Context.IR, Vector2);
      }
      EmitScalarFloatLaneValue(Function, IsF32);
      if (IsF32) {
        Function.F32Sqrt();
      } else {
        Function.F64Sqrt();
      }
      EmitInsertScalarFloatResult(Function, IsF32);
      Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
    }
    Function.Else();
    EmitCheckFtzDazMXCSR(Context);
    Function.IfLikely();
    if (!DeadResult) {
      // H3-w306: Direct-stack splat flush on unhoisted 0x9FC0 sqrt path.
      const IR::OrderedNodeWrapper SrcNode = SameOperand ? Vector1 : Vector2;
      const bool SrcFlushed = IsFlushedScalarF32Operand(Context, IsF32, SrcNode);
      if (Context.FastMem != nullptr) {
        Function.LocalGet(WasmSystemVectorLocal);
        if (SameOperand) {
          Function.LocalGet(WasmSystemVectorLocal);
        } else {
          EmitFPRValue(Function, Context.IR, Vector2);
        }
        if (!SrcFlushed) {
          Context.FastMem->EmitCall(Function,
                                    IsF32 ? WasmFastMemKind::FlushSubnormalsF32 : WasmFastMemKind::FlushSubnormalsF64, 0u);
        }
        EmitScalarFloatLaneValue(Function, IsF32);
        if (IsF32) {
          Function.F32Sqrt();
        } else {
          Function.F64Sqrt();
        }
        EmitSplatFlushScalarResult(Context, IsF32);
        EmitInsertScalarFloatResult(Function, IsF32);
        Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
      } else {
        if (!SameOperand) {
          EmitFPRValue(Function, Context.IR, Vector2);
          Function.LocalSet(WasmSecondaryVectorLocal);
        }
        EmitFlushSubnormalsHelper(Context, SameOperand ? WasmSystemVectorLocal : WasmSecondaryVectorLocal, IsF32);
        Function.LocalSet(WasmMemFastVecLocal);
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmMemFastVecLocal);
        EmitScalarFloatLaneValue(Function, IsF32);
        if (IsF32) {
          Function.F32Sqrt();
        } else {
          Function.F64Sqrt();
        }
        EmitInsertScalarFloatResult(Function, IsF32);
        Function.LocalSet(WasmMemFastVecLocal);
        Function.LocalGet(WasmSystemVectorLocal);
        EmitFlushSubnormalsHelper(Context, WasmMemFastVecLocal, IsF32);
        EmitScalarFloatLaneValue(Function, IsF32);
        EmitInsertScalarFloatResult(Function, IsF32);
        Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
      }
    }
    Function.Else();
    EmitScalarFloatCallAndInsert(Context, CodeNode, IsF32, Import, WasmSSEOperation::SquareRoot, DeadResult, [&]() {
      if (!DeadResult && SameOperand) {
        Function.LocalGet(WasmSystemVectorLocal);
        EmitScalarFloatLaneBits(Function, IsF32);
      } else {
        EmitScalarFloatBits(Context, Vector2, IsF32);
      }
      Function.I64Const(0);
    });
    Function.End();
    Function.End();
  }

  void EmitScalarFloatConvert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp,
                              const IR::IROp_VFToFScalarInsert* Op) {
    EmitScalarFloatWidthConversion(Context, CodeNode, IROp, Op);
  }
} // namespace

void EmitScalarFloat(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VFADDSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFAddScalarInsert>(CodeNode);
    EmitScalarFloatBinary(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, Op->ZeroUpperBits, IROp->Op);
    return;
  }
  case IR::IROps::OP_VFSUBSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFSubScalarInsert>(CodeNode);
    EmitScalarFloatBinary(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, Op->ZeroUpperBits, IROp->Op);
    return;
  }
  case IR::IROps::OP_VFMULSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFMulScalarInsert>(CodeNode);
    EmitScalarFloatBinary(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, Op->ZeroUpperBits, IROp->Op);
    return;
  }
  case IR::IROps::OP_VFDIVSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFDivScalarInsert>(CodeNode);
    EmitScalarFloatBinary(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, Op->ZeroUpperBits, IROp->Op);
    return;
  }
  case IR::IROps::OP_VFSQRTSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFSqrtScalarInsert>(CodeNode);
    EmitScalarFloatSqrt(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, Op->ZeroUpperBits);
    return;
  }
  case IR::IROps::OP_VFTOFSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFToFScalarInsert>(CodeNode);
    EmitScalarFloatConvert(Context, CodeNode, IROp, Op);
    return;
  }
  default: Require(false, "Wasm64 scalar float lowering received unsupported opcode {}", static_cast<uint32_t>(IROp->Op)); return;
  }
}

void EmitWasmFloatMulAdd(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Op = Context.IR.GetOp<IR::IROp_WasmFloatMulAdd>(CodeNode);
  const bool IsF32 = ValidateScalarFloatSizes(IROp, "scalar float mul-add");
  const bool DeadResult = IsDeadScalarFloatResult(CodeNode, IR::GetName(IROp->Op));
  auto& Function = Context.Function;

  auto EmitNativeMulAdd = [&](bool UseCachedAcc) {
    if (DeadResult) return;
    if (UseCachedAcc) {
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalGet(WasmSystemVectorLocal);
    } else {
      EmitFPRValue(Function, Context.IR, Op->Acc);
      EmitFPRValue(Function, Context.IR, Op->Acc);
    }
    EmitScalarFloatLaneValue(Function, IsF32);
    EmitFPRValue(Function, Context.IR, Op->Mul1);
    EmitScalarFloatLaneValue(Function, IsF32);
    EmitFPRValue(Function, Context.IR, Op->Mul2);
    EmitScalarFloatLaneValue(Function, IsF32);
    if (IsF32) {
      Function.F32Mul();
      if (Op->Subtract) Function.F32Sub();
      else Function.F32Add();
    } else {
      Function.F64Mul();
      if (Op->Subtract) Function.F64Sub();
      else Function.F64Add();
    }
    EmitInsertScalarFloatResult(Function, IsF32);
    Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
  };

  if (Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath) {
    if (!DeadResult) {
      const bool DirectFPR = [&]() {
        if (!Op->Acc.IsPointer()) return false;
        const IR::Ref AccNode = Context.IR.GetNode(Op->Acc);
        if (Context.IR.GetOp<IR::IROp_Header>(AccNode)->Size != IR::OpSize::i128Bit) return false;
        const IR::PhysicalRegister Reg(AccNode);
        return Reg.AsRegClass() == IR::RegClass::FPR || Reg.AsRegClass() == IR::RegClass::FPRFixed;
      }();
      if (!DirectFPR) {
        EmitVectorValue(Function, Context.IR, Op->Acc, Context.GuestEntry);
        Function.LocalSet(WasmSystemVectorLocal);
      }
      EmitNativeMulAdd(!DirectFPR);
    }
    return;
  }

  const uint32_t Import = RequireSSEFloatImport(Context, IsF32);
  if (!DeadResult) {
    EmitVectorValue(Function, Context.IR, Op->Acc, Context.GuestEntry);
    Function.LocalSet(WasmSystemVectorLocal);
  }
  EmitCheckDefaultMXCSR(Context);
  Function.IfLikely();
  EmitNativeMulAdd(!DeadResult);
  Function.Else();
  // Non-default MXCSR fallback: Mul1 * Mul2 then Acc +- Prod, preserving exact SSE exception flags.
  Function.LocalGet(WasmStateParameter);
  Function.I32Const(static_cast<int32_t>(WasmSSEOperation::Multiply));
  EmitScalarFloatBits(Context, Op->Mul1, IsF32);
  EmitScalarFloatBits(Context, Op->Mul2, IsF32);
  Context.CallImport(Import);
  Function.LocalTee(WasmSecondaryVectorLocal);
  Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract mul product bits in WasmFloatMulAdd");
  Function.LocalSet(WasmArithmeticResultLocal);
  Function.LocalGet(WasmSecondaryVectorLocal);
  Require(Function.I64x2ExtractLane(1), "Wasm64 could not extract mul flags in WasmFloatMulAdd");
  Function.LocalSet(WasmForeignGenerationLocal);
  EmitSSEArithmeticExceptionIf(Context, WasmForeignGenerationLocal);

  const WasmSSEOperation AddSubOp = Op->Subtract ? WasmSSEOperation::Subtract : WasmSSEOperation::Add;
  EmitScalarFloatCallAndInsert(Context, CodeNode, IsF32, Import, AddSubOp, DeadResult, [&]() {
    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
      EmitScalarFloatLaneBits(Function, IsF32);
    } else {
      EmitScalarFloatBits(Context, Op->Acc, IsF32);
    }
    Function.LocalGet(WasmArithmeticResultLocal);
  });
  Function.End();
}
} // namespace FEXCore::CPU::Wasm64
