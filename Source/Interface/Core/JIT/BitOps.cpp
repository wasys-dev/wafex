// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

namespace FEXCore::CPU::Wasm64 {

void LoweringContext::Op_BitCount(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  IR::OrderedNodeWrapper Src;
  const bool IsPopcount = IROp->Op == IR::IROps::OP_POPCOUNT;
  const bool IsFindLSB = IROp->Op == IR::IROps::OP_FINDLSB;
  const bool IsFindMSB = IROp->Op == IR::IROps::OP_FINDMSB;
  const bool IsFindTrailingZeroes = IROp->Op == IR::IROps::OP_FINDTRAILINGZEROES;
  const bool IsCountLeadingZeroes = IROp->Op == IR::IROps::OP_COUNTLEADINGZEROES;

  switch (IROp->Op) {
  case IR::IROps::OP_POPCOUNT: Src = IR.GetOp<IR::IROp_Popcount>(CodeNode)->Src; break;
  case IR::IROps::OP_FINDLSB: Src = IR.GetOp<IR::IROp_FindLSB>(CodeNode)->Src; break;
  case IR::IROps::OP_FINDMSB: Src = IR.GetOp<IR::IROp_FindMSB>(CodeNode)->Src; break;
  case IR::IROps::OP_FINDTRAILINGZEROES: Src = IR.GetOp<IR::IROp_FindTrailingZeroes>(CodeNode)->Src; break;
  case IR::IROps::OP_COUNTLEADINGZEROES: Src = IR.GetOp<IR::IROp_CountLeadingZeroes>(CodeNode)->Src; break;
  default: Require(false, "Wasm64 bit-count lowering received non-bit-count opcode {}", IR::GetName(IROp->Op)); return;
  }

  const uint32_t Width = IR::OpSizeAsBits(IROp->Size);
  const bool HasWidth = Width == 8 || Width == 16 || Width == 32 || Width == 64;
  const bool AllowsEightBit = IsPopcount || IsFindLSB;
  Require(HasWidth && (AllowsEightBit || Width != 8), "Wasm64 bit-count opcode {} does not support i{}", IR::GetName(IROp->Op), Width);

  // FEX permits garbage above Size in a GPR. Mask before every count so the
  // i64 instruction observes exactly the input width.
  EmitValue(Function, IR, Src, GuestEntry);
  const int64_t InputMask = Width == 64 ? -1 : static_cast<int64_t>((uint64_t {1} << Width) - 1);
  Function.I64Const(InputMask);
  Function.I64And();
  Function.LocalSet(WasmScratchLocal0);

  if (IsPopcount) {
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Popcnt();
  } else if (IsFindLSB || IsFindTrailingZeroes) {
    // Both IR operations define no result for FindLSB(0), and return the input
    // width for FindTrailingZeroes(0). Choose the width for both zero cases.
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Ctz();
    Function.LocalSet(WasmScratchLocal1);
    Function.I64Const(Width);
    Function.LocalGet(WasmScratchLocal1);
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Eqz();
    Function.Select();
  } else if (IsFindMSB) {
    // For nonzero x, 63 - clz64(x) is its highest set-bit index at any input
    // width after masking. FindMSB(0) is undefined; return a stable zero.
    Function.I64Const(63);
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Clz();
    Function.I64Sub();
    Function.LocalSet(WasmScratchLocal1);
    Function.I64Const(0);
    Function.LocalGet(WasmScratchLocal1);
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Eqz();
    Function.Select();
  } else if (IsCountLeadingZeroes) {
    // i64.clz already returns Width for zero after masking. Subtract the
    // unused upper part to make smaller input widths report their own count.
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Clz();
    Function.I64Const(64 - Width);
    Function.I64Sub();
  }

  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
  return;
}

} // namespace FEXCore::CPU::Wasm64
