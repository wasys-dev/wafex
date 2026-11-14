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

  void EmitRemoveLowestSetMaskBit(CodeEmitter::FunctionEmitter& Function, uint32_t MaskLocal) {
    Function.LocalGet(MaskLocal);
    Function.LocalGet(MaskLocal);
    Function.I64Const(1);
    Function.I64Sub();
    Function.I64And();
    Function.LocalSet(MaskLocal);
  }

  void EmitPDep(LoweringContext& Context, const IR::IROp_Header* IROp, const IR::IROp_PDep* Op, uint32_t DestinationLocal) {
    auto& Function = Context.Function;
    const uint32_t Width = RequireIntegerBitWidth(IROp->Size);

    // Save both operands before touching the destination: the IR result may
    // share its physical GPR with either input.
    EmitValue(Function, Context.IR, Op->Input, Context.GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(WasmScratchLocal0);
    EmitValue(Function, Context.IR, Op->Mask, Context.GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(WasmScratchLocal1);
    Function.I64Const(0);
    Function.LocalSet(DestinationLocal);

    // A fixed-width pass over the operand avoids needing a backend loop exit
    // instruction. Empty mask bits yield a zero low-set-bit and do no work.
    for (uint32_t Bit = 0; Bit < Width; ++Bit) {
      EmitLowestSetMaskBit(Function, WasmScratchLocal1, WasmArithmeticResultLocal);

      // The low input bit selects whether the mask's low set bit is deposited.
      Function.I64Const(0);
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(1);
      Function.I64And();
      Function.I64Sub();
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.I64And();
      Function.LocalGet(DestinationLocal);
      Function.I64Or();
      Function.LocalSet(DestinationLocal);

      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(1);
      Function.I64ShrU();
      Function.LocalSet(WasmScratchLocal0);
      EmitRemoveLowestSetMaskBit(Function, WasmScratchLocal1);
    }

    Function.LocalGet(DestinationLocal);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(DestinationLocal);
  }

  void EmitPExt(LoweringContext& Context, const IR::IROp_Header* IROp, const IR::IROp_PExt* Op, uint32_t DestinationLocal) {
    auto& Function = Context.Function;
    const uint32_t Width = RequireIntegerBitWidth(IROp->Size);

    // Both inputs are captured before writing the result so output/input
    // register aliases are safe.
    EmitValue(Function, Context.IR, Op->Input, Context.GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(WasmScratchLocal0);
    EmitValue(Function, Context.IR, Op->Mask, Context.GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(WasmScratchLocal1);
    Function.I64Const(0);
    Function.LocalSet(DestinationLocal);
    Function.I64Const(1);
    Function.LocalSet(WasmScratchLocal2);

    for (uint32_t Bit = 0; Bit < Width; ++Bit) {
      EmitLowestSetMaskBit(Function, WasmScratchLocal1, WasmArithmeticResultLocal);

      // Pack each selected input bit into successively higher output positions.
      Function.I64Const(0);
      Function.LocalGet(WasmScratchLocal0);
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.I64And();
      Function.I64Eqz();
      Function.I32Eqz();
      Function.I64ExtendI32U();
      Function.I64Sub();
      Function.LocalGet(WasmScratchLocal2);
      Function.I64And();
      Function.LocalGet(DestinationLocal);
      Function.I64Or();
      Function.LocalSet(DestinationLocal);

      Function.LocalGet(WasmScratchLocal2);
      Function.I64Const(1);
      Function.I64Shl();
      Function.LocalSet(WasmScratchLocal2);
      EmitRemoveLowestSetMaskBit(Function, WasmScratchLocal1);
    }

    Function.LocalGet(DestinationLocal);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(DestinationLocal);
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

    // Load both halves before writing the result so either operand may alias
    // the destination physical register.
    EmitValue(Function, Context.IR, Op->Upper, Context.GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(WasmScratchLocal0);
    EmitValue(Function, Context.IR, Op->Lower, Context.GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(WasmScratchLocal1);

    if (Op->LSB == 0) {
      Function.LocalGet(WasmScratchLocal1);
    } else {
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Const(Op->LSB);
      Function.I64ShrU();
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(Width - Op->LSB);
      Function.I64Shl();
      Function.I64Or();
    }
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(DestinationLocal);
    return;
  }
  case IR::IROps::OP_PDEP: {
    const auto* Op = Context.IR.GetOp<IR::IROp_PDep>(CodeNode);
    EmitPDep(Context, IROp, Op, DestinationLocal);
    return;
  }
  case IR::IROps::OP_PEXT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_PExt>(CodeNode);
    EmitPExt(Context, IROp, Op, DestinationLocal);
    return;
  }
  case IR::IROps::OP_MASKGENERATEFROMBITWIDTH: {
    const auto* Op = Context.IR.GetOp<IR::IROp_MaskGenerateFromBitWidth>(CodeNode);
    Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 MaskGenerateFromBitWidth produces i64");

    // FEX IR defines a width in [0, 63], with zero meaning all ones. Wasm's
    // i64 shift has the same modulo-64 shift-count behavior as AArch64 LSLV,
    // which also keeps the native result stable outside the IR input range.
    EmitValue(Function, Context.IR, Op->BitWidth, Context.GuestEntry);
    Function.LocalSet(WasmScratchLocal0);
    Function.I64Const(-1);
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Shl();
    Function.I64Const(-1);
    Function.I64Xor();
    Function.LocalSet(WasmArithmeticResultLocal);

    Function.I64Const(-1);
    Function.LocalGet(WasmArithmeticResultLocal);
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
