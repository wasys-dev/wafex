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

  void EmitScalarF32Bits(LoweringContext& Context, IR::OrderedNodeWrapper Vector) {
    EmitFPRValue(Context.Function, Context.IR, Vector);
    Require(Context.Function.I64x2ExtractLane(0), "Wasm64 could not extract scalar f32 bits");
    Context.Function.I32WrapI64();
  }

  void EmitScalarF64Bits(LoweringContext& Context, IR::OrderedNodeWrapper Vector) {
    EmitFPRValue(Context.Function, Context.IR, Vector);
    Require(Context.Function.I64x2ExtractLane(0), "Wasm64 could not extract scalar f64 bits");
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

  void EmitScalarFloatMinMax(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, IR::OrderedNodeWrapper Vector1,
                             IR::OrderedNodeWrapper Vector2, bool IsMin, bool ZeroUpperBits) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 scalar float min/max currently supports only 128-bit vectors (got {} bits)",
            static_cast<uint8_t>(IROp->Size) * 8);
    (void)ZeroUpperBits; // A 128-bit Wasm vector has no upper YMM half to clear.

    const bool DeadResult = IsDeadScalarFloatMinMaxResult(CodeNode, IR::GetName(IROp->Op));
    const uint32_t DestinationLocal = DeadResult ? 0 : ScalarFloatMinMaxDestinationLocal(CodeNode);
    const bool SameOperand = IsSameOperand(Vector1, Vector2);
    auto& Function = Context.Function;

    // Keep Vector1 on the operand stack as the upper-lane snapshot when live
    // until scalar inputs are captured. Safe when destination aliases inputs.
    if (!DeadResult) {
      EmitFPRValue(Function, Context.IR, Vector1);
    }
    const bool IsF32 = IROp->ElementSize == IR::OpSize::i32Bit;
    if (IsF32) {
      EmitScalarF32Bits(Context, Vector1);
      Function.I64ExtendI32U();
      Function.LocalSet(WasmScratchLocal0);
      if (!SameOperand) {
        EmitScalarF32Bits(Context, Vector2);
        Function.I64ExtendI32U();
        Function.LocalSet(WasmScratchLocal1);
      }
    } else if (IROp->ElementSize == IR::OpSize::i64Bit) {
      EmitScalarF64Bits(Context, Vector1);
      Function.LocalSet(WasmScratchLocal0);
      if (!SameOperand) {
        EmitScalarF64Bits(Context, Vector2);
        Function.LocalSet(WasmScratchLocal1);
      }
    } else {
      Require(false, "Wasm64 scalar float min/max supports only f32/f64 elements (got {} bits)", static_cast<uint8_t>(IROp->ElementSize) * 8);
      return;
    }

    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR for scalar float min/max");
    Function.LocalSet(WasmScratchLocal2);
    EmitScalarMinMaxMXCSRFlags(Context, IsF32, SameOperand);
    EmitSSEArithmeticExceptionIf(Context, WasmArithmeticResultLocal);

    if (DeadResult) {
      return;
    }

    if (SameOperand) {
      EmitDAZNormalizedBits(Function, WasmScratchLocal0, IsF32);
      if (IsF32) {
        Function.I32WrapI64();
        Require(Function.I32x4ReplaceLane(0), "Wasm64 could not insert scalar f32 min/max result lane");
      } else {
        Require(Function.I64x2ReplaceLane(0), "Wasm64 could not insert scalar f64 min/max result lane");
      }
      Function.LocalSet(DestinationLocal);
      return;
    }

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
