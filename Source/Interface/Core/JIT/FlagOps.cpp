// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  // C3-w234: Shift/mask carry in i32 before extend (-4 B; -6 B / -1 op when inverted via eqz).
  void EmitFrameCarry(CodeEmitter::FunctionEmitter& Function, bool Invert = false) {
    Function.LocalGet(WasmNZCVLocal);
    Function.I32Const(29);
    Function.I32ShrU();
    Function.I32Const(1);
    Function.I32And();
    if (Invert) {
      Function.I32Eqz();
    }
    Function.I64ExtendI32U();
  }

  // Z2 W630: Pack NZCV directly in i32 (drops 4x I64ExtendI32U, I32WrapI64, and 64-bit shifts).
  void EmitPackedCarryArithmeticFlags(CodeEmitter::FunctionEmitter& Function, uint32_t Width, bool Subtract, bool ZeroRight,
                                      uint32_t LeftLocal, uint32_t RightLocal, uint32_t CarryInLocal, uint32_t ResultLocal) {
    // N = result[Width - 1] in bit 31.
    Function.LocalGet(ResultLocal);
    if (Width == 64) {
      Function.I64Const(0);
      Function.I64LtS();
      Function.I32Const(31);
      Function.I32Shl();
    } else if (Width == 32) {
      Function.I32WrapI64();
      Function.I32Const(INT32_MIN);
      Function.I32And();
    } else {
      Function.I32WrapI64();
      Function.I32Const(Width == 8 ? 127 : 32767);
      Function.I32GtU();
      Function.I32Const(31);
      Function.I32Shl();
    }

    // Z = result == 0 in bit 30. ResultLocal already contains the width-truncated value.
    Function.LocalGet(ResultLocal);
    Function.I64Eqz();
    Function.I32Const(30);
    Function.I32Shl();
    Function.I32Or();

    // C is ARM carry-out for add and ARM no-borrow for subtract in bit 29.
    if (Subtract) {
      // Borrow-out = (A < B) || (borrow-in && A == B).
      Function.LocalGet(LeftLocal);
      Function.LocalGet(RightLocal);
      Function.I64LtU();
      Function.LocalGet(CarryInLocal);
      Function.I32WrapI64();
      Function.LocalGet(LeftLocal);
      Function.LocalGet(RightLocal);
      Function.I64Eq();
      Function.I32And();
      Function.I32Or();
      Function.I32Eqz();
    } else {
      if (ZeroRight) {
        Function.LocalGet(CarryInLocal);
        Function.I32WrapI64();
        Function.LocalGet(ResultLocal);
        Function.I64Eqz();
        Function.I32And();
      } else {
        if (Width < 64) {
          Function.LocalGet(LeftLocal);
          Function.I32WrapI64();
          Function.LocalGet(RightLocal);
          Function.I32WrapI64();
          if (Width == 32) {
            Function.I32Add();
            Function.LocalGet(LeftLocal);
            Function.I32WrapI64();
            Function.I32LtU();
          } else {
            Function.I32Add();
            Function.I32Const(static_cast<int32_t>(Width));
            Function.I32ShrU();
            Function.I32Const(1);
            Function.I32And();
          }
        } else {
          Function.LocalGet(LeftLocal);
          Function.LocalGet(RightLocal);
          Function.I64Add();
          Function.LocalGet(LeftLocal);
          Function.I64LtU();
        }
        Function.LocalGet(CarryInLocal);
        Function.I32WrapI64();
        Function.LocalGet(ResultLocal);
        Function.I64Eqz();
        Function.I32And();
        Function.I32Or();
      }
    }
    Function.I32Const(29);
    Function.I32Shl();
    Function.I32Or();

    // V = ((A ^ B) & (A ^ result))[sign] for subtraction; addition complements first term.
    Function.LocalGet(LeftLocal);
    Function.LocalGet(RightLocal);
    Function.I64Xor();
    if (!Subtract) {
      Function.I64Const(-1);
      Function.I64Xor();
    }
    Function.LocalGet(LeftLocal);
    Function.LocalGet(ResultLocal);
    Function.I64Xor();
    Function.I64And();
    if (Width == 64) {
      Function.I64Const(0);
      Function.I64LtS();
      Function.I32Const(28);
      Function.I32Shl();
    } else if (Width == 32) {
      Function.I32WrapI64();
      Function.I32Const(31);
      Function.I32ShrU();
      Function.I32Const(28);
      Function.I32Shl();
    } else {
      Function.I32WrapI64();
      Function.I32Const(Width == 8 ? 127 : 32767);
      Function.I32GtU();
      Function.I32Const(28);
      Function.I32Shl();
    }
    Function.I32Or();
  }
} // namespace

void EmitCmpPairZ(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  (void)RequireIntegerBitWidth(IROp->Size);
  const auto* Op = Context.IR.GetOp<IR::IROp_CmpPairZ>(CodeNode);

  EmitValue(Context.Function, Context.IR, Op->Src1Lo, Context.GuestEntry);
  NormalizeIntegerTop(Context.Function, IROp->Size);
  Context.Function.LocalSet(WasmScratchLocal0);

  EmitValue(Context.Function, Context.IR, Op->Src1Hi, Context.GuestEntry);
  NormalizeIntegerTop(Context.Function, IROp->Size);
  Context.Function.LocalSet(WasmScratchLocal1);

  EmitValue(Context.Function, Context.IR, Op->Src2Lo, Context.GuestEntry);
  NormalizeIntegerTop(Context.Function, IROp->Size);
  Context.Function.LocalSet(WasmScratchLocal2);

  EmitValue(Context.Function, Context.IR, Op->Src2Hi, Context.GuestEntry);
  NormalizeIntegerTop(Context.Function, IROp->Size);
  Context.Function.LocalSet(WasmArithmeticResultLocal);

  // CMPXCHG8B/16B update only ZF; preserve every other packed flag bit (pure i32).
  Context.Function.LocalGet(WasmNZCVLocal);
  Context.Function.I32Const(static_cast<int32_t>(0xbfff'ffffu));
  Context.Function.I32And();

  Context.Function.LocalGet(WasmScratchLocal0);
  Context.Function.LocalGet(WasmScratchLocal2);
  Context.Function.I64Eq();
  Context.Function.LocalGet(WasmScratchLocal1);
  Context.Function.LocalGet(WasmArithmeticResultLocal);
  Context.Function.I64Eq();
  Context.Function.I32And();
  Context.Function.I32Const(30);
  Context.Function.I32Shl();
  Context.Function.I32Or();
  Context.Function.LocalSet(WasmNZCVLocal);
}

void LoweringContext::Op_AndWithFlags(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  uint32_t Width;
  switch (IROp->Size) {
  case IR::OpSize::i8Bit: Width = 8; break;
  case IR::OpSize::i16Bit: Width = 16; break;
  case IR::OpSize::i32Bit: Width = 32; break;
  case IR::OpSize::i64Bit: Width = 64; break;
  default: Require(false, "Wasm64 AndWithFlags requires an 8, 16, 32, or 64-bit size"); return;
  }

  const auto* Op = IR.GetOp<IR::IROp_AndWithFlags>(CodeNode);
  const IR::PhysicalRegister Destination(CodeNode);
  Require(!Destination.IsInvalid(), "Wasm64 AndWithFlags has an invalid destination register");
  const bool Same = IsSameOperand(Op->Src1, Op->Src2);

  // Logical AND sets N/Z and clears C/V. PF and AF are maintained separately
  // by the front-end's raw flag state operations.
  // Z2 W623: Evaluate operands directly on the Wasm stack (no Scratch0/1 or
  // double width masks; RA-aliasing safe because both inputs are read before
  // writing Destination). Use pure i32 math + WasmNZCVLocal parking for 8/16/32.
  if (Width <= 32) {
    EmitI32Value(Function, IR, Op->Src1, GuestEntry);
    if (!Same) {
      EmitI32Value(Function, IR, Op->Src2, GuestEntry);
      Function.I32And();
    }
    if (Width < 32) {
      Function.I32Const(static_cast<int32_t>(LowBitsMask(Width)));
      Function.I32And();
    }
    Function.LocalTee(WasmNZCVLocal);
    Function.I64ExtendI32U();
    Function.LocalSet(LocalForRegister(Destination));

    Function.LocalGet(WasmNZCVLocal);
    if (Width == 8) {
      Function.I32Const(127);
      Function.I32GtU();
      Function.I32Const(31);
      Function.I32Shl();
    } else if (Width == 16) {
      Function.I32Const(32767);
      Function.I32GtU();
      Function.I32Const(31);
      Function.I32Shl();
    } else {
      Function.I32Const(INT32_MIN);
      Function.I32And();
    }
    Function.LocalGet(WasmNZCVLocal);
    Function.I32Eqz();
    Function.I32Const(30);
    Function.I32Shl();
    Function.I32Or();
    Function.LocalSet(WasmNZCVLocal);
    return;
  }

  EmitValue(Function, IR, Op->Src1, GuestEntry);
  if (!Same) {
    EmitValue(Function, IR, Op->Src2, GuestEntry);
    Function.I64And();
  }
  Function.LocalTee(WasmArithmeticResultLocal);
  Function.I64Const(0);
  Function.I64LtS();
  Function.I32Const(31);
  Function.I32Shl();
  Function.LocalGet(WasmArithmeticResultLocal);
  Function.I64Eqz();
  Function.I32Const(30);
  Function.I32Shl();
  Function.I32Or();
  Function.LocalSet(WasmNZCVLocal);

  Function.LocalGet(WasmArithmeticResultLocal);
  Function.LocalSet(LocalForRegister(Destination));
}

void LoweringContext::Op_AndNoFlags(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  uint32_t Width;
  switch (IROp->Size) {
  case IR::OpSize::i8Bit: Width = 8; break;
  case IR::OpSize::i16Bit: Width = 16; break;
  case IR::OpSize::i32Bit: Width = 32; break;
  case IR::OpSize::i64Bit: Width = 64; break;
  default: Require(false, "Wasm64 AndNoFlags requires an 8, 16, 32, or 64-bit size"); return;
  }

  const auto* Op = IR.GetOp<IR::IROp_AndWithFlags>(CodeNode);
  if (Width == 32) {
    // H2-w287b: Avoid redundant i32.and and wrap+extend on `test r32, r32`
    // when Src1 == Src2 is already proven ZExt32 (e.g. from i8x16.bitmask).
    if (IsSameOperand(Op->Src1, Op->Src2)) {
      EmitValue(Function, IR, Op->Src1, GuestEntry);
      if (!Function.IsLastEmitZExt32()) {
        NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
      }
      Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
      return;
    }
    EmitI32Value(Function, IR, Op->Src1, GuestEntry);
    EmitI32Value(Function, IR, Op->Src2, GuestEntry);
    Function.I32And();
    Function.I64ExtendI32U();
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }
  const IR::PhysicalRegister Destination(CodeNode);
  Require(!Destination.IsInvalid(), "Wasm64 AndNoFlags has an invalid destination register");
  const bool Same = IsSameOperand(Op->Src1, Op->Src2);
  if (Width < 32) {
    EmitI32Value(Function, IR, Op->Src1, GuestEntry);
    if (!Same) {
      EmitI32Value(Function, IR, Op->Src2, GuestEntry);
      Function.I32And();
    }
    Function.I32Const(static_cast<int32_t>(LowBitsMask(Width)));
    Function.I32And();
    Function.I64ExtendI32U();
    Function.LocalSet(LocalForRegister(Destination));
    return;
  }
  EmitValue(Function, IR, Op->Src1, GuestEntry);
  if (!Same) {
    EmitValue(Function, IR, Op->Src2, GuestEntry);
    Function.I64And();
  }
  Function.LocalSet(LocalForRegister(Destination));
}

void LoweringContext::Op_CarryArithmetic(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  if (IROp->Op == IR::IROps::OP_CARRYINVERT) {
    Function.LocalGet(WasmNZCVLocal);
    Function.I32Const(static_cast<int32_t>(1u << 29));
    Function.I32Xor();
    Function.LocalSet(WasmNZCVLocal);
    return;
  }

  const uint32_t Width = RequireIntegerBitWidth(IROp->Size);
  IR::OrderedNodeWrapper Src1;
  IR::OrderedNodeWrapper Src2;
  bool HasResult = false;
  bool HasSrc2 = true;
  bool Subtract = false;
  bool ZeroRight = false;
  bool InvertCarryIn = false;
  bool WriteNZCV = false;

  switch (IROp->Op) {
  case IR::IROps::OP_ADC: {
    const auto* Op = IR.GetOp<IR::IROp_Adc>(CodeNode);
    Src1 = Op->Src1;
    Src2 = Op->Src2;
    HasResult = true;
    break;
  }
  case IR::IROps::OP_SBB: {
    const auto* Op = IR.GetOp<IR::IROp_Sbb>(CodeNode);
    Src1 = Op->Src1;
    Src2 = Op->Src2;
    HasResult = true;
    Subtract = true;
    InvertCarryIn = true;
    break;
  }
  case IR::IROps::OP_ADCZERO: {
    const auto* Op = IR.GetOp<IR::IROp_AdcZero>(CodeNode);
    Src1 = Op->Src1;
    HasResult = true;
    HasSrc2 = false;
    ZeroRight = true;
    InvertCarryIn = true;
    break;
  }
  case IR::IROps::OP_ADCWITHFLAGS: {
    const auto* Op = IR.GetOp<IR::IROp_AdcWithFlags>(CodeNode);
    Src1 = Op->Src1;
    Src2 = Op->Src2;
    HasResult = true;
    WriteNZCV = true;
    break;
  }
  case IR::IROps::OP_SBBWITHFLAGS: {
    const auto* Op = IR.GetOp<IR::IROp_SbbWithFlags>(CodeNode);
    Src1 = Op->Src1;
    Src2 = Op->Src2;
    HasResult = true;
    Subtract = true;
    InvertCarryIn = true;
    WriteNZCV = true;
    break;
  }
  case IR::IROps::OP_ADCZEROWITHFLAGS: {
    const auto* Op = IR.GetOp<IR::IROp_AdcZeroWithFlags>(CodeNode);
    Src1 = Op->Src1;
    HasResult = true;
    HasSrc2 = false;
    ZeroRight = true;
    InvertCarryIn = true;
    WriteNZCV = true;
    break;
  }
  case IR::IROps::OP_ADCNZCV: {
    const auto* Op = IR.GetOp<IR::IROp_AdcNZCV>(CodeNode);
    Src1 = Op->Src1;
    Src2 = Op->Src2;
    WriteNZCV = true;
    break;
  }
  case IR::IROps::OP_SBBNZCV: {
    const auto* Op = IR.GetOp<IR::IROp_SbbNZCV>(CodeNode);
    Src1 = Op->Src1;
    Src2 = Op->Src2;
    Subtract = true;
    InvertCarryIn = true;
    WriteNZCV = true;
    break;
  }
  default: Require(false, "Wasm64 carry arithmetic received unsupported IR op {}", IR::GetName(IROp->Op)); return;
  }

  const auto MaskToWidth = [&]() {
    if (Width == 32) {
      Function.I32WrapI64();
      Function.I64ExtendI32U();
    } else if (Width < 64) {
      Function.I64Const(static_cast<int64_t>(LowBitsMask(Width)));
      Function.I64And();
    }
  };

  EmitValue(Function, IR, Src1, GuestEntry);
  MaskToWidth();
  Function.LocalSet(WasmScratchLocal0);
  if (HasSrc2) {
    EmitValue(Function, IR, Src2, GuestEntry);
    MaskToWidth();
  } else {
    Function.I64Const(0);
  }
  Function.LocalSet(WasmScratchLocal1);

  EmitFrameCarry(Function, InvertCarryIn);
  Function.LocalSet(WasmScratchLocal2);

  Function.LocalGet(WasmScratchLocal0);
  if (HasSrc2) {
    Function.LocalGet(WasmScratchLocal1);
    if (Subtract) {
      Function.I64Sub();
    } else {
      Function.I64Add();
    }
  }
  Function.LocalGet(WasmScratchLocal2);
  if (Subtract) {
    Function.I64Sub();
  } else {
    Function.I64Add();
  }
  MaskToWidth();
  Function.LocalSet(WasmArithmeticResultLocal);

  if (WriteNZCV) {
    EmitPackedCarryArithmeticFlags(Function, Width, Subtract, ZeroRight, WasmScratchLocal0, WasmScratchLocal1, WasmScratchLocal2,
                                   WasmArithmeticResultLocal);
    Function.LocalSet(WasmNZCVLocal);
  }

  if (HasResult) {
    Function.LocalGet(WasmArithmeticResultLocal);
    // WasmArithmeticResultLocal is already masked to Width (8/16/32/64); no second wrap/extend.
    if (Width == 32) {
      Function.MarkTopZExt32();
    }
    const IR::PhysicalRegister Destination(CodeNode);
    Require(!Destination.IsInvalid(), "Wasm64 carry arithmetic has an invalid destination register");
    Function.LocalSet(LocalForRegister(Destination));
  }
  return;
}

void LoweringContext::Op_TestFlags(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  uint32_t Width;
  switch (IROp->Size) {
  case IR::OpSize::i8Bit: Width = 8; break;
  case IR::OpSize::i16Bit: Width = 16; break;
  case IR::OpSize::i32Bit: Width = 32; break;
  case IR::OpSize::i64Bit: Width = 64; break;
  default: Require(false, "Wasm64 TestNZ/TestZ requires an 8, 16, 32, or 64-bit size"); return;
  }

  const bool TestNZ = IROp->Op == IR::IROps::OP_TESTNZ;
  IR::OrderedNodeWrapper Src1;
  IR::OrderedNodeWrapper Src2;
  if (TestNZ) {
    const auto* Op = IR.GetOp<IR::IROp_TestNZ>(CodeNode);
    Src1 = Op->Src1;
    Src2 = Op->Src2;
  } else {
    Require(IROp->Op == IR::IROps::OP_TESTZ, "Wasm64 test flags received unsupported IR op {}", IR::GetName(IROp->Op));
    const auto* Op = IR.GetOp<IR::IROp_TestZ>(CodeNode);
    Src1 = Op->Src1;
    Src2 = Op->Src2;
  }

  // Z2 W623: Fold self-test (`test r, r`) and keep 8/16/32-bit TestNZ/TestZ in
  // pure i32 (drops i64.and 0xffffffff, i64.eqz, i32.wrap_i64, and i64 spill).
  const bool Same = IsSameOperand(Src1, Src2);
  if (Width <= 32) {
    EmitI32Value(Function, IR, Src1, GuestEntry);
    if (!Same) {
      EmitI32Value(Function, IR, Src2, GuestEntry);
      Function.I32And();
    }
    if (Width < 32) {
      Function.I32Const(static_cast<int32_t>((uint32_t {1} << Width) - 1u));
      Function.I32And();
    }
    if (TestNZ) {
      Function.LocalTee(WasmNZCVLocal);
      if (Width == 8) {
        Function.I32Const(127);
        Function.I32GtU();
        Function.I32Const(31);
        Function.I32Shl();
      } else if (Width == 16) {
        Function.I32Const(32767);
        Function.I32GtU();
        Function.I32Const(31);
        Function.I32Shl();
      } else {
        Function.I32Const(INT32_MIN);
        Function.I32And();
      }
      Function.LocalGet(WasmNZCVLocal);
      Function.I32Eqz();
      Function.I32Const(30);
      Function.I32Shl();
      Function.I32Or();
    } else {
      Function.I32Eqz();
      Function.I32Const(30);
      Function.I32Shl();
    }
    Function.LocalSet(WasmNZCVLocal);
    return;
  }

  EmitValue(Function, IR, Src1, GuestEntry);
  if (!Same) {
    EmitValue(Function, IR, Src2, GuestEntry);
    Function.I64And();
  }

  // TestZ leaves N architecturally undefined; clear it for stable NZCV output.
  // Both operations set C=V=0 and update only the packed NZCV compatibility word.
  if (TestNZ) {
    Function.LocalTee(WasmArithmeticResultLocal);
    Function.I64Const(0);
    Function.I64LtS();
    Function.I32Const(31);
    Function.I32Shl();

    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Eqz();
    Function.I32Const(30);
    Function.I32Shl();
    Function.I32Or();
  } else {
    Function.I64Eqz();
    Function.I32Const(30);
    Function.I32Shl();
  }

  Function.LocalSet(WasmNZCVLocal);
  return;
}

void LoweringContext::Op_RmifNZCV(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Op == IR::IROps::OP_RMIFNZCV, "Wasm64 RmifNZCV received unsupported IR op {}", IR::GetName(IROp->Op));
  const auto* Op = IR.GetOp<IR::IROp_RmifNZCV>(CodeNode);
  const uint32_t Mask4 = static_cast<uint32_t>(Op->Mask) & 0xFu;
  if (Mask4 == 0) {
    return;
  }
  const uint32_t Mask32 = Mask4 << 28;
  const uint32_t Rotate = static_cast<uint32_t>(Op->Rotate) & 63u;

  if (Op->Src.IsInvalid()) {
    if (Mask4 == 0xFu) {
      Function.I32Const(0);
    } else {
      Function.LocalGet(WasmNZCVLocal);
      Function.I32Const(static_cast<int32_t>(~Mask32));
      Function.I32And();
    }
    Function.LocalSet(WasmNZCVLocal);
    return;
  }

  if (Mask4 != 0xFu) {
    Function.LocalGet(WasmNZCVLocal);
    Function.I32Const(static_cast<int32_t>(~Mask32));
    Function.I32And();
  }

  EmitValue(Function, IR, Op->Src, GuestEntry);
  if (Rotate != 0) {
    Function.I64Const(static_cast<int64_t>(Rotate));
    Function.I64Rotr();
  }
  Function.I32WrapI64();
  // C3-w233: Single-bit RmifNZCV avoids 6-byte Mask32 SLEB128 (-1..-4 B).
  if (Mask4 == 0x1u) {
    Function.I32Const(1);
    Function.I32And();
    Function.I32Const(28);
    Function.I32Shl();
    Function.I32Or();
  } else if (Mask4 == 0x8u) {
    Function.I32Const(3);
    Function.I32ShrU();
    Function.I32Const(31);
    Function.I32Shl();
    Function.I32Or();
  } else if (Mask4 == 0x2u || Mask4 == 0x4u) {
    const uint32_t Bit = Mask4 == 0x2u ? 1u : 2u;
    Function.I32Const(static_cast<int32_t>(Bit));
    Function.I32ShrU();
    Function.I32Const(1);
    Function.I32And();
    Function.I32Const(static_cast<int32_t>(28u + Bit));
    Function.I32Shl();
    Function.I32Or();
  } else {
    Function.I32Const(28);
    Function.I32Shl();
    if (Mask4 != 0xFu) {
      Function.I32Const(static_cast<int32_t>(Mask32));
      Function.I32And();
      Function.I32Or();
    }
  }
  Function.LocalSet(WasmNZCVLocal);
}

void LoweringContext::Op_SetSmallNZV(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Op == IR::IROps::OP_SETSMALLNZV, "Wasm64 SetSmallNZV received unsupported IR op {}", IR::GetName(IROp->Op));
  Require(IROp->Size == IR::OpSize::i8Bit || IROp->Size == IR::OpSize::i16Bit,
          "Wasm64 SetSmallNZV requires 8-bit or 16-bit size");
  const auto* Op = IR.GetOp<IR::IROp_SetSmallNZV>(CodeNode);
  const uint32_t Width = IROp->Size == IR::OpSize::i8Bit ? 8u : 16u;
  const uint32_t LowMask = (1u << Width) - 1u;

  // Z2 W630: Cache Op->Src once as i32 (drops 4x i64 reads + 4x i32.wrap_i64).
  uint32_t TempSlot = UINT32_MAX;
  const uint32_t SrcI32 = Function.AllocI32Scratch(TempSlot);
  EmitI32Value(Function, IR, Op->Src, GuestEntry);
  Function.LocalSet(SrcI32);

  // Preserve C (bit 29).
  Function.LocalGet(WasmNZCVLocal);
  Function.I32Const(static_cast<int32_t>(1u << 29));
  Function.I32And();

  // N = bit (Width - 1) -> bit 31.
  Function.LocalGet(SrcI32);
  Function.I32Const(static_cast<int32_t>(32u - Width));
  Function.I32Shl();
  Function.I32Const(static_cast<int32_t>(0x80000000u));
  Function.I32And();
  Function.I32Or();

  // Z = ((Src & LowMask) == 0) -> bit 30.
  Function.LocalGet(SrcI32);
  Function.I32Const(static_cast<int32_t>(LowMask));
  Function.I32And();
  Function.I32Eqz();
  Function.I32Const(30);
  Function.I32Shl();
  Function.I32Or();

  // V = (bit Width ^ bit (Width - 1)) -> bit 28.
  Function.LocalGet(SrcI32);
  Function.I32Const(static_cast<int32_t>(Width));
  Function.I32ShrU();
  Function.LocalGet(SrcI32);
  Function.I32Const(static_cast<int32_t>(Width - 1u));
  Function.I32ShrU();
  Function.I32Xor();
  Function.I32Const(1);
  Function.I32And();
  Function.I32Const(28);
  Function.I32Shl();
  Function.I32Or();

  Function.LocalSet(WasmNZCVLocal);
}

} // namespace FEXCore::CPU::Wasm64
