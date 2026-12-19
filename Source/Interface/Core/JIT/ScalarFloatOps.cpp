// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "Interface/Core/Helpers/SSEFloat.h"
#include "SSEExceptionOps.h"

#include <cstddef>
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
      return;
    }
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR for scalar float fast-path");
    Function.I64Const(0xFFC0);
    Function.I64And();
    Function.I64Const(0x1F80);
    Function.I64Eq();
  }

  void EmitFlushSubnormalsToZero(CodeEmitter::FunctionEmitter& Function, uint32_t SrcLocal, bool IsF32) {
    static constexpr std::array<uint8_t, 16> F32SignMask = {
      0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x80};
    static constexpr std::array<uint8_t, 16> F32AbsMask = {
      0xFF, 0xFF, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF, 0x7F};
    static constexpr std::array<uint8_t, 16> F32MinNormal = {
      0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x80, 0x00};
    static constexpr std::array<uint8_t, 16> F64SignMask = {
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80};
    static constexpr std::array<uint8_t, 16> F64AbsMask = {
      0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F};
    static constexpr std::array<uint8_t, 16> F64MinNormal = {
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00};
    Function.LocalGet(SrcLocal);
    Function.V128Const(IsF32 ? F32SignMask : F64SignMask);
    Function.V128And();
    Function.LocalGet(SrcLocal);
    Function.LocalGet(SrcLocal);
    Function.V128Const(IsF32 ? F32AbsMask : F64AbsMask);
    Function.V128And();
    Function.V128Const(IsF32 ? F32MinNormal : F64MinNormal);
    if (IsF32) {
      Function.F32x4Lt();
    } else {
      Function.F64x2Lt();
    }
    Function.V128Bitselect();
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
          Function.LocalSet(WasmSystemVectorLocal);
          Function.LocalGet(WasmSystemVectorLocal);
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
      Function.LocalGet(WasmSystemVectorLocal);
      EmitScalarFloatLaneValue(Function, IsF32);
      if (SameOperand) {
        Function.LocalGet(WasmSystemVectorLocal);
      } else {
        EmitFPRValue(Function, Context.IR, Vector2);
      }
      EmitScalarFloatLaneValue(Function, IsF32);
      EmitNativeScalarFloatBinaryOp(Function, Opcode, IsF32);
      EmitInsertScalarFloatResult(Function, IsF32);
      Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
    }
    Function.Else();
    // Fast bit-exact IEEE-754 FTZ+DAZ path for MXCSR 0x9FC0 (RNE + all exceptions masked).
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR for scalar FTZ/DAZ fast-path");
    Function.I64Const(0xFFC0);
    Function.I64And();
    Function.I64Const(0x9FC0);
    Function.I64Eq();
    Function.IfLikely();
    if (!DeadResult) {
      // Flush v1 into WasmMemFastVecLocal and v2 into WasmSecondaryVectorLocal,
      // keeping original WasmSystemVectorLocal intact so upper lanes are never flushed.
      EmitFlushSubnormalsToZero(Function, WasmSystemVectorLocal, IsF32);
      Function.LocalSet(WasmMemFastVecLocal);
      if (!SameOperand) {
        EmitFPRValue(Function, Context.IR, Vector2);
        Function.LocalSet(WasmSecondaryVectorLocal);
        EmitFlushSubnormalsToZero(Function, WasmSecondaryVectorLocal, IsF32);
        Function.LocalSet(WasmSecondaryVectorLocal);
      }
      Function.LocalGet(WasmSystemVectorLocal);
      Function.LocalGet(WasmMemFastVecLocal);
      EmitScalarFloatLaneValue(Function, IsF32);
      Function.LocalGet(SameOperand ? WasmMemFastVecLocal : WasmSecondaryVectorLocal);
      EmitScalarFloatLaneValue(Function, IsF32);
      EmitNativeScalarFloatBinaryOp(Function, Opcode, IsF32);
      EmitInsertScalarFloatResult(Function, IsF32);
      Function.LocalSet(WasmMemFastVecLocal);
      Function.LocalGet(WasmSystemVectorLocal);
      EmitFlushSubnormalsToZero(Function, WasmMemFastVecLocal, IsF32);
      EmitScalarFloatLaneValue(Function, IsF32);
      EmitInsertScalarFloatResult(Function, IsF32);
      Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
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
        Function.LocalSet(WasmSystemVectorLocal);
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
      return;
    }

    const uint32_t Import = RequireSSEFloatImport(Context, IsF32);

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
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR for scalar sqrt FTZ/DAZ fast-path");
    Function.I64Const(0xFFC0);
    Function.I64And();
    Function.I64Const(0x9FC0);
    Function.I64Eq();
    Function.IfLikely();
    if (!DeadResult) {
      if (!SameOperand) {
        EmitFPRValue(Function, Context.IR, Vector2);
        Function.LocalSet(WasmSecondaryVectorLocal);
      }
      EmitFlushSubnormalsToZero(Function, SameOperand ? WasmSystemVectorLocal : WasmSecondaryVectorLocal, IsF32);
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
      EmitFlushSubnormalsToZero(Function, WasmMemFastVecLocal, IsF32);
      EmitScalarFloatLaneValue(Function, IsF32);
      EmitInsertScalarFloatResult(Function, IsF32);
      Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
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
  Function.LocalSet(WasmSecondaryVectorLocal);
  Function.LocalGet(WasmSecondaryVectorLocal);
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
