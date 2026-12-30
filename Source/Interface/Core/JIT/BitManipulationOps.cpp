// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t GPRDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(Destination.AsRegClass() == IR::RegClass::GPR || Destination.AsRegClass() == IR::RegClass::GPRFixed,
            "Wasm64 scalar bit-manipulation result must use an allocated or fixed GPR local");
    return LocalForRegister(Destination);
  }

  void EmitLowestSetMaskBit(CodeEmitter::FunctionEmitter& Function, uint32_t MaskLocal, uint32_t DestinationLocal) {
    Function.LocalGet(MaskLocal);
    Function.I64Const(0);
    Function.LocalGet(MaskLocal);
    Function.I64Sub();
    Function.I64And();
    Function.LocalSet(DestinationLocal);
  }

  void EmitLoadNormalizedOperands(LoweringContext& Context, IR::OpSize Size, IR::OrderedNodeWrapper First,
                                  IR::OrderedNodeWrapper Second) {
    auto& Function = Context.Function;
    // Save both operands before touching the destination: the IR result may
    // share its physical GPR with either input.
    EmitValue(Function, Context.IR, First, Context.GuestEntry);
    NormalizeIntegerTop(Function, Size);
    Function.LocalSet(WasmScratchLocal0);
    if (IsSameOperand(First, Second)) {
      Function.LocalGet(WasmScratchLocal0);
    } else {
      EmitValue(Function, Context.IR, Second, Context.GuestEntry);
      NormalizeIntegerTop(Function, Size);
    }
    Function.LocalSet(WasmScratchLocal1);
  }

  void EmitParallelBitOp(LoweringContext& Context, const IR::IROp_Header* IROp, IR::OrderedNodeWrapper Input,
                         IR::OrderedNodeWrapper Mask, uint32_t DestinationLocal, bool IsDeposit) {
    auto& Function = Context.Function;
    (void)RequireIntegerBitWidth(IROp->Size);

    EmitLoadNormalizedOperands(Context, IROp->Size, Input, Mask);
    // Adding the lowest set bit clears a whole run. No original bits
    // survive iff there is at most one run, including the empty mask.
    // Wasm ctz(0) = 64 and i64 shifts reduce the count modulo 64.
    Function.LocalGet(WasmScratchLocal1);
    Function.LocalGet(WasmScratchLocal1);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(0);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Sub();
    Function.I64And();
    Function.I64Add();
    Function.I64And();
    Function.I64Eqz();
    Function.IfLikely();
    Function.LocalGet(WasmScratchLocal0);
    if (IsDeposit) {
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Ctz();
      Function.I64Shl();
      Function.LocalGet(WasmScratchLocal1);
      Function.I64And();
    } else {
      Function.LocalGet(WasmScratchLocal1);
      Function.I64And();
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Ctz();
      Function.I64ShrU();
    }
    Function.LocalSet(DestinationLocal);
    Function.Else();
    // Arbitrary sparse controls retain the original bit-by-bit implementation.
    Function.I64Const(0);
    Function.LocalSet(DestinationLocal);
    if (!IsDeposit) {
      Function.I64Const(1);
      Function.LocalSet(WasmScratchLocal2);
    }
    // The contiguous-mask test above already proved the sparse mask is
    // nonzero, so start directly with one iteration and test only after it.
    Require(Function.Loop(), "Wasm64 PEXT/PDEP could not encode its mask-bit loop");
      EmitLowestSetMaskBit(Function, WasmScratchLocal1, WasmArithmeticResultLocal);

      if (IsDeposit) {
        // The low input bit selects whether the mask's low set bit is deposited.
        Function.LocalGet(DestinationLocal);
        Function.I64Const(0);
        Function.LocalGet(WasmScratchLocal0);
        Function.I64Const(1);
        Function.I64And();
        Function.I64Sub();
        Function.LocalGet(WasmArithmeticResultLocal);
        Function.I64And();
        Function.I64Or();
        Function.LocalSet(DestinationLocal);
      } else {
        // Pack each selected input bit into successively higher output positions.
        // Swap select arms so i64.eqz directly chooses outBit (nonzero) vs 0.
        Function.LocalGet(DestinationLocal);
        Function.I64Const(0);
        Function.LocalGet(WasmScratchLocal2);
        Function.LocalGet(WasmScratchLocal0);
        Function.LocalGet(WasmArithmeticResultLocal);
        Function.I64And();
        Function.I64Eqz();
        Function.Select();
        Function.I64Or();
        Function.LocalSet(DestinationLocal);
      }

      if (IsDeposit) {
        Function.LocalGet(WasmScratchLocal0);
        Function.I64Const(1);
        Function.I64ShrU();
        Function.LocalSet(WasmScratchLocal0);
      } else {
        Function.LocalGet(WasmScratchLocal2);
        Function.I64Const(1);
        Function.I64Shl();
        Function.LocalSet(WasmScratchLocal2);
      }
      // The bit consumed above is known set. Clear it and test the remainder.
      Function.LocalGet(WasmScratchLocal1);
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.I64Xor();
      Function.LocalTee(WasmScratchLocal1);
      Function.I64Const(0);
      Function.I64Ne();
      Require(Function.BrIf(0), "Wasm64 PEXT/PDEP could not encode its sparse-mask loop");
    Function.End();
    Function.End();
  }
} // namespace

void EmitBitManipulation(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  auto& Function = Context.Function;
  const uint32_t DestinationLocal = GPRDestinationLocal(CodeNode);

  switch (IROp->Op) {
  case IR::IROps::OP_EXTR: {
    const auto* Op = Context.IR.GetOp<IR::IROp_Extr>(CodeNode);
    const uint32_t Width = RequireIntegerBitWidth(IROp->Size);
    Require(Op->LSB < Width, "Wasm64 Extr LSB {} is outside the i{} result", Op->LSB, Width);

    if (Op->LSB == 0) {
      EmitValue(Function, Context.IR, Op->Lower, Context.GuestEntry);
      NormalizeIntegerTop(Function, IROp->Size);
      Function.LocalSet(DestinationLocal);
      return;
    }

    // Same-operand 32/64-bit EXTR is a native rotate-right (0 scratch locals).
    if (IsSameOperand(Op->Upper, Op->Lower) && (Width == 32 || Width == 64)) {
      if (Width == 32) {
        EmitI32Value(Function, Context.IR, Op->Lower, Context.GuestEntry);
        Function.I32Const(static_cast<int32_t>(Op->LSB));
        Function.I32Rotr();
        Function.I64ExtendI32U();
      } else {
        EmitValue(Function, Context.IR, Op->Lower, Context.GuestEntry);
        Function.I64Const(static_cast<int64_t>(Op->LSB));
        Function.I64Rotr();
      }
      Function.LocalSet(DestinationLocal);
      return;
    }

    // Consume both halves directly on the Wasm operand stack so either operand
    // may alias the destination register with zero scratch round-trips.
    if (Width == 32) {
      EmitI32Value(Function, Context.IR, Op->Lower, Context.GuestEntry);
      Function.I32Const(static_cast<int32_t>(Op->LSB));
      Function.I32ShrU();
      EmitI32Value(Function, Context.IR, Op->Upper, Context.GuestEntry);
      Function.I32Const(static_cast<int32_t>(32 - Op->LSB));
      Function.I32Shl();
      Function.I32Or();
      Function.I64ExtendI32U();
      Function.LocalSet(DestinationLocal);
      return;
    }
    EmitValue(Function, Context.IR, Op->Lower, Context.GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.I64Const(Op->LSB);
    Function.I64ShrU();
    EmitValue(Function, Context.IR, Op->Upper, Context.GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.I64Const(Width - Op->LSB);
    Function.I64Shl();
    Function.I64Or();
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(DestinationLocal);
    return;
  }
  case IR::IROps::OP_PDEP: {
    const auto* Op = Context.IR.GetOp<IR::IROp_PDep>(CodeNode);
    EmitParallelBitOp(Context, IROp, Op->Input, Op->Mask, DestinationLocal, true);
    return;
  }
  case IR::IROps::OP_PEXT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_PExt>(CodeNode);
    EmitParallelBitOp(Context, IROp, Op->Input, Op->Mask, DestinationLocal, false);
    return;
  }
  case IR::IROps::OP_MASKGENERATEFROMBITWIDTH: {
    const auto* Op = Context.IR.GetOp<IR::IROp_MaskGenerateFromBitWidth>(CodeNode);
    Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 MaskGenerateFromBitWidth produces i64");

    // FEX IR defines a width in [0, 63], with zero meaning all ones. Wasm's
    // i64 shift has the same modulo-64 shift-count behavior as AArch64 LSLV,
    // which also keeps the native result stable outside the IR input range.
    if (!Op->BitWidth.IsInvalid() && !Op->BitWidth.IsImmediate()) {
      const auto* WidthHeader = Context.IR.GetOp<IR::IROp_Header>(Op->BitWidth);
      uint64_t BitWidth = 0;
      bool IsConst = false;
      if (WidthHeader->Op == IR::IROps::OP_INLINECONSTANT) {
        BitWidth = Context.IR.GetOp<IR::IROp_InlineConstant>(Op->BitWidth)->Constant;
        IsConst = true;
      } else if (WidthHeader->Op == IR::IROps::OP_CONSTANT) {
        BitWidth = Context.IR.GetOp<IR::IROp_Constant>(Op->BitWidth)->Constant;
        IsConst = true;
      }
      if (IsConst) {
        const uint64_t Mask = BitWidth == 0 ? ~uint64_t {0} : ((~uint64_t {0} << (BitWidth & 63)) ^ ~uint64_t {0});
        Function.I64Const(static_cast<int64_t>(Mask));
        Function.LocalSet(DestinationLocal);
        return;
      }
    }

    EmitValue(Function, Context.IR, Op->BitWidth, Context.GuestEntry);
    Function.LocalSet(WasmScratchLocal0);
    Function.I64Const(-1);
    Function.I64Const(-1);
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Shl();
    Function.I64Const(-1);
    Function.I64Xor();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Eqz();
    Function.Select();
    Function.LocalSet(DestinationLocal);
    return;
  }
  default: Require(false, "Wasm64 bit-manipulation lowering received unsupported opcode {}", IR::GetName(IROp->Op)); return;
  }
}

} // namespace FEXCore::CPU::Wasm64
