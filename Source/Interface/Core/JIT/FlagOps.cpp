// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t NZCVOffset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_NZCV_LOC]);

  void EmitMaskToWidth(CodeEmitter::FunctionEmitter& Function, uint32_t Width) {
    if (Width < 64) {
      Function.I64Const(static_cast<int64_t>(LowBitsMask(Width)));
      Function.I64And();
    }
  }

  void EmitPackedNZ(CodeEmitter::FunctionEmitter& Function, uint32_t Width, uint32_t ResultLocal, bool IncludeN) {
    // ResultLocal already contains the width-truncated value.
    if (IncludeN) {
      Function.LocalGet(ResultLocal);
      Function.I64Const(Width - 1);
      Function.I64ShrU();
      Function.I64Const(1);
      Function.I64And();
      Function.I64Const(31);
      Function.I64Shl();
    }

    Function.LocalGet(ResultLocal);
    Function.I64Eqz();
    Function.I64ExtendI32U();
    Function.I64Const(30);
    Function.I64Shl();
    if (IncludeN) {
      Function.I64Or();
    }
  }

  void EmitFrameCarry(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(NZCVOffset), "Wasm64 could not load packed NZCV for carry arithmetic");
    Function.I64Const(1u << 29);
    Function.I64And();
    Function.I64Const(29);
    Function.I64ShrU();
  }

  void EmitPackedCarryArithmeticFlags(CodeEmitter::FunctionEmitter& Function, uint32_t Width, bool Subtract, bool ZeroRight,
                                      uint32_t LeftLocal, uint32_t RightLocal, uint32_t CarryInLocal, uint32_t ResultLocal) {
    EmitPackedNZ(Function, Width, ResultLocal, true);

    // C is ARM carry-out for add and ARM no-borrow for subtract. These IR
    // operations consume ARM NZCV carry directly; the x86 CF inversion is
    // represented explicitly by CarryInvert/AdcZero in the IR stream.
    if (Subtract) {
      // Borrow-out = (A < B) || (borrow-in && A == B).
      Function.LocalGet(LeftLocal);
      Function.LocalGet(RightLocal);
      Function.I64LtU();
      Function.I64ExtendI32U();
      Function.LocalGet(CarryInLocal);
      Function.LocalGet(LeftLocal);
      Function.LocalGet(RightLocal);
      Function.I64Eq();
      Function.I64ExtendI32U();
      Function.I64And();
      Function.I64Or();
      Function.I64Eqz();
      Function.I64ExtendI32U();
    } else {
      if (ZeroRight) {
        Function.I64Const(0);
      } else if (Width < 64) {
        // Zero-extended 8/16/32-bit operands sum to at most Width + 1 bits, so
        // bit Width holds the carry-out of A + B before adding carry-in.
        Function.LocalGet(LeftLocal);
        Function.LocalGet(RightLocal);
        Function.I64Add();
        Function.I64Const(Width);
        Function.I64ShrU();
        Function.I64Const(1);
        Function.I64And();
      } else {
        // Carry from A + B before adding the carry-in.
        Function.LocalGet(LeftLocal);
        Function.LocalGet(RightLocal);
        Function.I64Add();
        Function.LocalGet(LeftLocal);
        Function.I64LtU();
        Function.I64ExtendI32U();
      }

      // Adding carry-in to an all-ones partial sum creates a second carry.
      Function.LocalGet(CarryInLocal);
      Function.LocalGet(ResultLocal);
      Function.I64Eqz();
      Function.I64ExtendI32U();
      Function.I64And();
      Function.I64Or();
    }
    Function.I64Const(29);
    Function.I64Shl();
    Function.I64Or();

    // V = ((A ^ B) & (A ^ result))[sign] for subtraction. Addition complements
    // the first term. This remains valid when the carry/borrow input is nonzero.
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
    Function.I64Const(Width - 1);
    Function.I64ShrU();
    Function.I64Const(1);
    Function.I64And();
    Function.I64Const(28);
    Function.I64Shl();
    Function.I64Or();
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

  // CMPXCHG8B/16B update only ZF; preserve every other packed flag bit.
  Context.Function.LocalGet(WasmStateParameter);
  Context.Function.LocalGet(WasmStateParameter);
  Require(Context.Function.I64Load32U(NZCVOffset), "Wasm64 could not load packed NZCV for CmpPairZ");
  Context.Function.I64Const(0xbfff'ffff);
  Context.Function.I64And();

  Context.Function.LocalGet(WasmScratchLocal0);
  Context.Function.LocalGet(WasmScratchLocal2);
  Context.Function.I64Eq();
  Context.Function.LocalGet(WasmScratchLocal1);
  Context.Function.LocalGet(WasmArithmeticResultLocal);
  Context.Function.I64Eq();
  Context.Function.I32And();
  Context.Function.I64ExtendI32U();
  Context.Function.I64Const(30);
  Context.Function.I64Shl();
  Context.Function.I64Or();
  Require(Context.Function.I64Store32(NZCVOffset), "Wasm64 could not store packed NZCV for CmpPairZ");
}

void LoweringContext::Op_AndWithFlags(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t Width = RequireIntegerBitWidth(IROp->Size);
  const auto* Op = IR.GetOp<IR::IROp_AndWithFlags>(CodeNode);

  // Read both inputs before writing the destination; RA can tie it to Src1.
  EmitValue(Function, IR, Op->Src1, GuestEntry);
  if (!IsSameOperand(Op->Src1, Op->Src2)) {
    Function.LocalSet(WasmScratchLocal0);
    EmitValue(Function, IR, Op->Src2, GuestEntry);
    Function.LocalGet(WasmScratchLocal0);
    Function.I64And();
  }
  EmitMaskToWidth(Function, Width);
  Function.LocalSet(WasmArithmeticResultLocal);

  // Logical AND sets N/Z and clears C/V. PF and AF are maintained separately
  // by the front-end's raw flag state operations.
  Function.LocalGet(WasmStateParameter);
  EmitPackedNZ(Function, Width, WasmArithmeticResultLocal, true);
  Require(Function.I64Store32(NZCVOffset), "Wasm64 could not store packed NZCV for AndWithFlags");

  Function.LocalGet(WasmArithmeticResultLocal);
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
}

void LoweringContext::Op_CarryArithmetic(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  if (IROp->Op == IR::IROps::OP_CARRYINVERT) {
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(NZCVOffset), "Wasm64 could not load NZCV for CarryInvert");
    Function.I64Const(1u << 29);
    Function.I64Xor();
    Require(Function.I64Store32(NZCVOffset), "Wasm64 could not store NZCV for CarryInvert");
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

  EmitValue(Function, IR, Src1, GuestEntry);
  EmitMaskToWidth(Function, Width);
  Function.LocalSet(WasmScratchLocal0);
  if (!HasSrc2) {
    Function.I64Const(0);
  } else if (IsSameOperand(Src1, Src2)) {
    Function.LocalGet(WasmScratchLocal0);
  } else {
    EmitValue(Function, IR, Src2, GuestEntry);
    EmitMaskToWidth(Function, Width);
  }
  Function.LocalSet(WasmScratchLocal1);

  EmitFrameCarry(Function);
  if (InvertCarryIn) {
    Function.I64Const(1);
    Function.I64Xor();
  }
  Function.LocalSet(WasmScratchLocal2);

  Function.LocalGet(WasmScratchLocal0);
  Function.LocalGet(WasmScratchLocal1);
  if (Subtract) {
    Function.I64Sub();
  } else {
    Function.I64Add();
  }
  Function.LocalGet(WasmScratchLocal2);
  if (Subtract) {
    Function.I64Sub();
  } else {
    Function.I64Add();
  }
  EmitMaskToWidth(Function, Width);
  Function.LocalSet(WasmArithmeticResultLocal);

  if (WriteNZCV) {
    Function.LocalGet(WasmStateParameter);
    EmitPackedCarryArithmeticFlags(Function, Width, Subtract, ZeroRight, WasmScratchLocal0, WasmScratchLocal1, WasmScratchLocal2,
                                   WasmArithmeticResultLocal);
    Require(Function.I64Store32(NZCVOffset), "Wasm64 could not store carry arithmetic NZCV");
  }

  if (HasResult) {
    Function.LocalGet(WasmArithmeticResultLocal);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
  }
}

void LoweringContext::Op_TestFlags(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t Width = RequireIntegerBitWidth(IROp->Size);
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

  EmitValue(Function, IR, Src1, GuestEntry);
  if (!IsSameOperand(Src1, Src2)) {
    Function.LocalSet(WasmScratchLocal0);
    EmitValue(Function, IR, Src2, GuestEntry);
    Function.LocalGet(WasmScratchLocal0);
    Function.I64And();
  }
  EmitMaskToWidth(Function, Width);
  Function.LocalSet(WasmArithmeticResultLocal);

  // TestZ leaves N architecturally undefined; clear it for stable NZCV output.
  // Both operations set C=V=0 and update only the packed NZCV compatibility word.
  Function.LocalGet(WasmStateParameter);
  EmitPackedNZ(Function, Width, WasmArithmeticResultLocal, TestNZ);
  Require(Function.I64Store32(NZCVOffset), "Wasm64 could not store TestNZ/TestZ NZCV");
}

} // namespace FEXCore::CPU::Wasm64
