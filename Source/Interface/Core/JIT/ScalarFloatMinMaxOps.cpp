// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "SSEExceptionOps.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
  constexpr uint64_t DAZMask = 1U << 6;

  bool IsDeadScalarFloatMinMaxResult(IR::Ref CodeNode, std::string_view Operation) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  uint32_t ScalarFloatMinMaxDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 scalar float min/max FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 scalar float min/max fixed FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 scalar float min/max result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  void EmitScalarF32Value(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal) {
    Function.LocalGet(BitsLocal);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
  }

  void EmitScalarF64Value(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal) {
    Function.LocalGet(BitsLocal);
    Function.F64ReinterpretI64();
  }

  void EmitIsDenormal(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, bool IsF32) {
    const uint64_t ExponentMask = IsF32 ? 0x7f80'0000ULL : 0x7ff0'0000'0000'0000ULL;
    const uint64_t FractionMask = IsF32 ? 0x007f'ffffULL : 0x000f'ffff'ffff'ffffULL;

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

  void EmitIsNaN(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, bool IsF32) {
    const uint64_t ExponentMask = IsF32 ? 0x7f80'0000ULL : 0x7ff0'0000'0000'0000ULL;
    const uint64_t FractionMask = IsF32 ? 0x007f'ffffULL : 0x000f'ffff'ffff'ffffULL;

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

  void EmitDAZNormalizedBits(CodeEmitter::FunctionEmitter& Function, uint32_t BitsLocal, bool IsF32) {
    const uint64_t SignMask = IsF32 ? 0x8000'0000ULL : 0x8000'0000'0000'0000ULL;

    // With DAZ enabled, an input denormal participates as a signed zero and
    // the zero bits, rather than the original denormal payload, are returned.
    Function.LocalGet(BitsLocal);
    Function.I64Const(std::bit_cast<int64_t>(SignMask));
    Function.I64And();
    Function.LocalGet(BitsLocal);
    EmitIsDenormal(Function, BitsLocal, IsF32);
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(static_cast<int64_t>(DAZMask));
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();
    Function.Select();
  }

  void EmitScalarMinMaxMXCSRFlags(LoweringContext& Context, bool IsF32, bool SameOperand) {
    auto& Function = Context.Function;

    // Native scalar MIN/MAX set IE for either quiet or signaling NaNs. They set
    // DE for denormal operands when DAZ is clear and neither input is NaN.
    // Preserve previously sticky bits; the new flags remain in the scratch local
    // so the caller can deliver an unmasked exception before committing output.
    EmitIsNaN(Function, WasmScratchLocal0, IsF32);
    if (!SameOperand) {
      EmitIsNaN(Function, WasmScratchLocal1, IsF32);
      Function.I32Or();
    }
    Function.I64ExtendI32U();
    Function.LocalSet(WasmArithmeticResultLocal);

    EmitIsDenormal(Function, WasmScratchLocal0, IsF32);
    if (!SameOperand) {
      EmitIsDenormal(Function, WasmScratchLocal1, IsF32);
      Function.I32Or();
    }
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(static_cast<int64_t>(DAZMask));
    Function.I64And();
    Function.I64Eqz();
    Function.I32And();
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Eqz();
    Function.I32And();
    Function.I32Const(1);
    Function.I32Shl();

    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I32WrapI64();
    Function.I32Or();
    Function.I64ExtendI32U();
    Function.LocalSet(WasmArithmeticResultLocal);

    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal2);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Or();
    Require(Function.I64Store32(MXCSROffset), "Wasm64 could not store scalar min/max MXCSR exception flags");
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
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR for scalar float min/max fast-path");
    Function.I64Const(0xFFC0);
    Function.I64And();
    Function.I64Const(0x1F80);
    Function.I64Eq();
  }

  void EmitScalarFloatMinMax(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, IR::OrderedNodeWrapper Vector1,
                             IR::OrderedNodeWrapper Vector2, bool IsMin, bool ZeroUpperBits) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 scalar float min/max currently supports only 128-bit vectors (got {} bits)",
            static_cast<uint8_t>(IROp->Size) * 8);
    (void)ZeroUpperBits; // A 128-bit Wasm vector has no upper YMM half to clear.

    const bool DeadResult = IsDeadScalarFloatMinMaxResult(CodeNode, IR::GetName(IROp->Op));
    const uint32_t DestinationLocal = DeadResult ? 0 : ScalarFloatMinMaxDestinationLocal(CodeNode);
    const bool SameOperand = IsSameOperand(Vector1, Vector2);
    auto& Function = Context.Function;
    const bool IsF32 = IROp->ElementSize == IR::OpSize::i32Bit;
    Require(IsF32 || IROp->ElementSize == IR::OpSize::i64Bit, "Wasm64 scalar float min/max supports only f32/f64 elements (got {} bits)",
            static_cast<uint8_t>(IROp->ElementSize) * 8);

    if (Context.SystemImports && Context.SystemImports->NativeFloatMath) {
      if (DeadResult) {
        return;
      }
      if (SameOperand) {
        EmitFPRValue(Function, Context.IR, Vector1);
      } else {
        EmitFPRValue(Function, Context.IR, Vector1);
        EmitFPRValue(Function, Context.IR, Vector2);
        EmitFPRValue(Function, Context.IR, Vector1);
        if (IsF32) {
          if (IsMin) {
            Function.F32x4PMin();
          } else {
            Function.F32x4PMax();
          }
          Require(Function.F32x4ExtractLane(0), "Wasm64 could not extract fast scalar f32 min/max lane");
          Require(Function.F32x4ReplaceLane(0), "Wasm64 could not insert fast scalar f32 min/max result lane");
        } else {
          if (IsMin) {
            Function.F64x2PMin();
          } else {
            Function.F64x2PMax();
          }
          Require(Function.F64x2ExtractLane(0), "Wasm64 could not extract fast scalar f64 min/max lane");
          Require(Function.F64x2ReplaceLane(0), "Wasm64 could not insert fast scalar f64 min/max result lane");
        }
      }
      Function.LocalSet(DestinationLocal);
      return;
    }

    EmitFPRValue(Function, Context.IR, Vector1);
    Function.LocalSet(WasmSystemVectorLocal);
    if (!SameOperand) {
      EmitFPRValue(Function, Context.IR, Vector2);
      Function.LocalSet(WasmSecondaryVectorLocal);
    }

    auto EmitFastBody = [&]() {
      if (DeadResult) {
        return;
      }
      if (SameOperand) {
        Function.LocalGet(WasmSystemVectorLocal);
      } else {
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmSecondaryVectorLocal);
        Function.LocalGet(WasmSystemVectorLocal);
        if (IsF32) {
          if (IsMin) {
            Function.F32x4PMin();
          } else {
            Function.F32x4PMax();
          }
          Require(Function.F32x4ExtractLane(0), "Wasm64 could not extract fast scalar f32 min/max lane");
          Require(Function.F32x4ReplaceLane(0), "Wasm64 could not insert fast scalar f32 min/max result lane");
        } else {
          if (IsMin) {
            Function.F64x2PMin();
          } else {
            Function.F64x2PMax();
          }
          Require(Function.F64x2ExtractLane(0), "Wasm64 could not extract fast scalar f64 min/max lane");
          Require(Function.F64x2ReplaceLane(0), "Wasm64 could not insert fast scalar f64 min/max result lane");
        }
      }
      Function.LocalSet(DestinationLocal);
    };

    EmitCheckDefaultMXCSR(Context);
    Function.IfLikely();
    EmitFastBody();
    Function.Else();
    // x86 minss/maxss/minsd/maxsd under MXCSR=0x9FC0 (DAZ=1) flush lane-0 subnormals
    // to signed zero before compare and return the DAZ-flushed selected lane (upper lanes untouched).
    EmitCheckFtzDazMXCSR(Context);
    Function.IfLikely();
    if (!DeadResult) {
      if (SameOperand) {
        Function.LocalGet(WasmSystemVectorLocal);
        EmitFlushSubnormals(Context, WasmSystemVectorLocal, IsF32);
        if (IsF32) {
          Require(Function.F32x4ExtractLane(0), "Wasm64 could not extract DAZ flushed scalar f32 min/max lane");
          Require(Function.F32x4ReplaceLane(0), "Wasm64 could not insert DAZ flushed scalar f32 min/max result lane");
        } else {
          Require(Function.F64x2ExtractLane(0), "Wasm64 could not extract DAZ flushed scalar f64 min/max lane");
          Require(Function.F64x2ReplaceLane(0), "Wasm64 could not insert DAZ flushed scalar f64 min/max result lane");
        }
      } else {
        // H3-w287: Read-only input-flush elision using H3-w274 FlushedF32XmmMask.
        auto IsFlushedF32Op = [&](IR::OrderedNodeWrapper W) noexcept -> bool {
          if (!IsF32 || W.IsInvalid()) return false;
          const IR::PhysicalRegister Reg = W.IsImmediate() ? IR::PhysicalRegister {W} : IR::PhysicalRegister {Context.IR.GetNode(W)};
          const auto Bit = LoweringContext::FlushedF32XmmBit(Reg);
          return Bit.has_value() && (Context.FlushedF32XmmMask & (UINT64_C(1) << *Bit)) != 0;
        };
        // H3-w307: Deduplicate FTZ input flush when Vector1 == Vector2 (minss/maxss x, x).
        const bool SameVec = IsSameOperand(Vector1, Vector2);
        if (IsFlushedF32Op(Vector1)) {
          Function.LocalGet(WasmSystemVectorLocal);
        } else {
          EmitFlushSubnormals(Context, WasmSystemVectorLocal, IsF32);
        }
        Function.LocalSet(WasmMemFastVecLocal);
        if (SameVec) {
          Function.LocalGet(WasmMemFastVecLocal);
          Function.LocalSet(WasmSecondaryVectorLocal);
        } else if (!IsFlushedF32Op(Vector2)) {
          EmitFlushSubnormals(Context, WasmSecondaryVectorLocal, IsF32);
          Function.LocalSet(WasmSecondaryVectorLocal);
        }
        Function.LocalGet(WasmSystemVectorLocal);
        Function.LocalGet(WasmMemFastVecLocal);
        if (IsF32) {
          Require(Function.F32x4ExtractLane(0), "Wasm64 could not extract DAZ flushed scalar f32 min/max lane");
          Function.LocalGet(WasmSecondaryVectorLocal);
          Require(Function.F32x4ExtractLane(0), "Wasm64 could not extract DAZ flushed scalar f32 min/max lane");
          Function.LocalGet(WasmMemFastVecLocal);
          Require(Function.F32x4ExtractLane(0), "Wasm64 could not extract DAZ flushed f32 min/max lane");
          Function.LocalGet(WasmSecondaryVectorLocal);
          Require(Function.F32x4ExtractLane(0), "Wasm64 could not extract DAZ flushed f32 min/max lane");
          if (IsMin) Function.F32Lt(); else Function.F32Gt();
          Function.Select();
          Require(Function.F32x4ReplaceLane(0), "Wasm64 could not insert DAZ scalar f32 min/max result lane");
        } else {
          Require(Function.F64x2ExtractLane(0), "Wasm64 could not extract DAZ flushed scalar f64 min/max lane");
          Function.LocalGet(WasmSecondaryVectorLocal);
          Require(Function.F64x2ExtractLane(0), "Wasm64 could not extract DAZ flushed scalar f64 min/max lane");
          Function.LocalGet(WasmMemFastVecLocal);
          Require(Function.F64x2ExtractLane(0), "Wasm64 could not extract DAZ flushed f64 min/max lane");
          Function.LocalGet(WasmSecondaryVectorLocal);
          Require(Function.F64x2ExtractLane(0), "Wasm64 could not extract DAZ flushed f64 min/max lane");
          if (IsMin) Function.F64Lt(); else Function.F64Gt();
          Function.Select();
          Require(Function.F64x2ReplaceLane(0), "Wasm64 could not insert DAZ scalar f64 min/max result lane");
        }
      }
      Function.LocalSet(DestinationLocal);
    }
    Function.Else();

    // Keep Vector1 on the operand stack as the upper-lane snapshot when live
    // until scalar inputs are captured. Safe when destination aliases inputs.
    if (!DeadResult) {
      Function.LocalGet(WasmSystemVectorLocal);
    }
    if (IsF32) {
      Function.LocalGet(WasmSystemVectorLocal);
      Require(Function.I32x4ExtractLane(0), "Wasm64 could not extract scalar f32 bits");
      Function.I64ExtendI32U();
      Function.LocalSet(WasmScratchLocal0);
      if (!SameOperand) {
        Function.LocalGet(WasmSecondaryVectorLocal);
        Require(Function.I32x4ExtractLane(0), "Wasm64 could not extract scalar f32 bits");
        Function.I64ExtendI32U();
        Function.LocalSet(WasmScratchLocal1);
      }
    } else {
      Function.LocalGet(WasmSystemVectorLocal);
      Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract scalar f64 bits");
      Function.LocalSet(WasmScratchLocal0);
      if (!SameOperand) {
        Function.LocalGet(WasmSecondaryVectorLocal);
        Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract scalar f64 bits");
        Function.LocalSet(WasmScratchLocal1);
      }
    }

    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR for scalar float min/max");
    Function.LocalSet(WasmScratchLocal2);
    EmitScalarMinMaxMXCSRFlags(Context, IsF32, SameOperand);
    EmitSSEArithmeticExceptionIf(Context, WasmArithmeticResultLocal);

    if (DeadResult) {
      // Nothing to write; exit Else block cleanly.
    } else if (SameOperand) {
      EmitDAZNormalizedBits(Function, WasmScratchLocal0, IsF32);
      if (IsF32) {
        Function.I32WrapI64();
        Require(Function.I32x4ReplaceLane(0), "Wasm64 could not insert scalar f32 min/max result lane");
      } else {
        Require(Function.I64x2ReplaceLane(0), "Wasm64 could not insert scalar f64 min/max result lane");
      }
      Function.LocalSet(DestinationLocal);
    } else {
      EmitDAZNormalizedBits(Function, WasmScratchLocal0, IsF32);
      Function.LocalSet(WasmScratchLocal0);
      EmitDAZNormalizedBits(Function, WasmScratchLocal1, IsF32);
      Function.LocalSet(WasmScratchLocal1);

      Function.LocalGet(WasmScratchLocal0);
      Function.LocalGet(WasmScratchLocal1);
      if (IsF32) {
        EmitScalarF32Value(Function, WasmScratchLocal0);
        EmitScalarF32Value(Function, WasmScratchLocal1);
        if (IsMin) {
          Function.F32Lt();
        } else {
          Function.F32Gt();
        }
        Function.Select();
        Function.I32WrapI64();
        Require(Function.I32x4ReplaceLane(0), "Wasm64 could not insert scalar f32 min/max result lane");
      } else {
        EmitScalarF64Value(Function, WasmScratchLocal0);
        EmitScalarF64Value(Function, WasmScratchLocal1);
        if (IsMin) {
          Function.F64Lt();
        } else {
          Function.F64Gt();
        }
        Function.Select();
        Require(Function.I64x2ReplaceLane(0), "Wasm64 could not insert scalar f64 min/max result lane");
      }

      Function.LocalSet(DestinationLocal);
    }
    Function.End();
    Function.End();
  }
} // namespace

void EmitScalarFloatMinMax(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VFMINSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFMinScalarInsert>(CodeNode);
    EmitScalarFloatMinMax(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, true, Op->ZeroUpperBits);
    return;
  }
  case IR::IROps::OP_VFMAXSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFMaxScalarInsert>(CodeNode);
    EmitScalarFloatMinMax(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, false, Op->ZeroUpperBits);
    return;
  }
  default: Require(false, "Wasm64 scalar float min/max lowering received unsupported opcode {}", static_cast<uint32_t>(IROp->Op)); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
