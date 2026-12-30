// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <bit>
#include <cstdint>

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

  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  const uint64_t InputMask = Width == 64 ? ~uint64_t {0} : ((uint64_t {1} << Width) - 1);

  if (!Src.IsInvalid() && !Src.IsImmediate()) {
    const auto* SrcHeader = IR.GetOp<IR::IROp_Header>(Src);
    uint64_t ConstVal = 0;
    bool IsConst = false;
    if (SrcHeader->Op == IR::IROps::OP_INLINECONSTANT) {
      ConstVal = IR.GetOp<IR::IROp_InlineConstant>(Src)->Constant;
      IsConst = true;
    } else if (SrcHeader->Op == IR::IROps::OP_CONSTANT) {
      ConstVal = IR.GetOp<IR::IROp_Constant>(Src)->Constant;
      IsConst = true;
    }
    if (IsConst) {
      const uint64_t Masked = ConstVal & InputMask;
      uint64_t Result = 0;
      if (IsPopcount) {
        Result = static_cast<uint64_t>(std::popcount(Masked));
      } else if (IsFindLSB || IsFindTrailingZeroes) {
        Result = Masked == 0 ? Width : static_cast<uint64_t>(std::countr_zero(Masked));
      } else if (IsFindMSB) {
        Result = Masked == 0 ? 0 : static_cast<uint64_t>(63 - std::countl_zero(Masked));
      } else if (IsCountLeadingZeroes) {
        Result = static_cast<uint64_t>(std::countl_zero(Masked)) - (64 - Width);
      }
      Function.I64Const(std::bit_cast<int64_t>(Result));
      Function.LocalSet(DestLocal);
      return;
    }
  }

  // FEX permits garbage above Size in a GPR. For FindLSB/FindTrailingZeroes at
  // Width < 64, setting bit Width via OR makes i64.ctz return Width on zero
  // without masking or a zero-check select.
  // Z2 W628: Lower 8/16/32-bit bit-count operations directly in i32 (zero i64 ops).
  EmitValue(Function, IR, Src, GuestEntry);
  if (Width <= 32) {
    Function.I32WrapI64();
    if (IsFindLSB || IsFindTrailingZeroes) {
      if (Width < 32) {
        Function.I32Const(static_cast<int32_t>(uint32_t {1} << Width));
        Function.I32Or();
      }
      Function.I32Ctz();
    } else {
      if (Width < 32) {
        Function.I32Const(static_cast<int32_t>(InputMask));
        Function.I32And();
      }
      if (IsPopcount) {
        Function.I32Popcnt();
      } else if (IsFindMSB) {
        Function.I32Const(1);
        Function.I32Or();
        Function.I32Clz();
        Function.I32Const(31);
        Function.I32Xor();
      } else if (IsCountLeadingZeroes) {
        Function.I32Clz();
        if (Width < 32) {
          Function.I32Const(static_cast<int32_t>(32 - Width));
          Function.I32Sub();
        }
      }
    }
    Function.I64ExtendI32U();
    Function.LocalSet(DestLocal);
    return;
  }
  if (IsFindLSB || IsFindTrailingZeroes) {
    if (Width < 64) {
      Function.I64Const(static_cast<int64_t>(uint64_t {1} << Width));
      Function.I64Or();
    }
    Function.I64Ctz();
    Function.LocalSet(DestLocal);
    return;
  }

  if (Width < 64) {
    Function.I64Const(std::bit_cast<int64_t>(InputMask));
    Function.I64And();
  }

  if (IsPopcount) {
    Function.I64Popcnt();
  } else if (IsFindMSB) {
    // OR 1 maps a zero input to a leading-zero count of 63; XOR 63 then gives a
    // stable zero result. For nonzero masked inputs it returns the MSB index.
    Function.I64Const(1);
    Function.I64Or();
    Function.I64Clz();
    Function.I64Const(63);
    Function.I64Xor();
  } else if (IsCountLeadingZeroes) {
    // i64.clz already returns Width for zero after masking. Subtract the
    // unused upper part to make smaller input widths report their own count.
    Function.I64Clz();
    if (Width < 64) {
      Function.I64Const(64 - Width);
      Function.I64Sub();
    }
  }

  Function.LocalSet(DestLocal);
  return;
}

} // namespace FEXCore::CPU::Wasm64
