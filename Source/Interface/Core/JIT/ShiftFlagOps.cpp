// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstddef>
#include <cstdint>
#include <optional>

namespace FEXCore::CPU::Wasm64 {
namespace {

constexpr uint32_t PackedNMask = 1u << 31;
constexpr uint32_t PackedZMask = 1u << 30;
constexpr uint32_t PackedVMask = 1u << 28;
constexpr uint32_t PackedNZMask = PackedNMask | PackedZMask;
constexpr uint32_t PackedVBit = 28;
constexpr uint32_t PackedCBit = 29;

constexpr uint32_t NZCVOffset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_NZCV_LOC]);

uint32_t RequireFlagWidth(IR::OpSize Size, const char* Operation) {
  switch (Size) {
  case IR::OpSize::i8Bit: return 8;
  case IR::OpSize::i16Bit: return 16;
  case IR::OpSize::i32Bit: return 32;
  case IR::OpSize::i64Bit: return 64;
  default: Require(false, "Wasm64 {} requires an 8, 16, 32, or 64-bit size", Operation); return 0;
  }
}

void EmitMaskedLocal(CodeEmitter::FunctionEmitter& Function, uint32_t Local, uint32_t Width) {
  Function.LocalGet(Local);
  if (Width < 64) {
    Function.I64Const(static_cast<int64_t>(LowBitsMask(Width)));
    Function.I64And();
  }
}

void EmitExtendSignedLocal(CodeEmitter::FunctionEmitter& Function, uint32_t Local, uint32_t Width) {
  EmitMaskedLocal(Function, Local, Width);
  if (Width < 64) {
    const uint32_t ExtensionShift = 64 - Width;
    Function.I64Const(ExtensionShift);
    Function.I64Shl();
    Function.I64Const(ExtensionShift);
    Function.I64ShrS();
  }
}

void EmitExtractBitToPackedFlag(CodeEmitter::FunctionEmitter& Function, uint32_t BitPosition, uint32_t PackedBit,
                                bool Invert = false) {
  if (BitPosition != 0) {
    Function.I64Const(BitPosition);
    Function.I64ShrU();
  }
  Function.I64Const(1);
  Function.I64And();
  if (Invert) {
    Function.I64Const(1);
    Function.I64Xor();
  }
  Function.I64Const(PackedBit);
  Function.I64Shl();
}

void EmitMaskShiftCount(CodeEmitter::FunctionEmitter& Function, uint32_t CountLocal, IR::OpSize Size) {
  Function.LocalGet(CountLocal);
  Function.I64Const(Size == IR::OpSize::i64Bit ? 0x3f : 0x1f);
  Function.I64And();
  Function.LocalSet(CountLocal);
}

std::optional<uint32_t> TryGetMaskedShiftCount(const IR::IRListView& IR, IR::OrderedNodeWrapper Count, IR::OpSize Size) {
  if (Count.IsInvalid() || Count.IsImmediate()) {
    return std::nullopt;
  }
  const auto* Header = IR.GetOp<IR::IROp_Header>(Count);
  uint64_t Value = 0;
  if (Header->Op == IR::IROps::OP_INLINECONSTANT) {
    Value = IR.GetOp<IR::IROp_InlineConstant>(Count)->Constant;
  } else if (Header->Op == IR::IROps::OP_CONSTANT) {
    Value = IR.GetOp<IR::IROp_Constant>(Count)->Constant;
  } else {
    return std::nullopt;
  }
  return static_cast<uint32_t>(Value & (Size == IR::OpSize::i64Bit ? 0x3f : 0x1f));
}

void EmitShiftFlagsCarry(CodeEmitter::FunctionEmitter& Function, uint32_t Width, IR::ShiftType Shift, bool InvertCF,
                         std::optional<uint32_t> ConstCount) {
  if (Shift == IR::ShiftType::LSL && Width < 32) {
    // Native lowering consumes bit Width of the untruncated i32 shift result.
    // At count == Width this is the original bit zero; above Width it is zero.
    Function.LocalGet(WasmScratchLocal0);
    EmitExtractBitToPackedFlag(Function, Width, PackedCBit, InvertCF);
    return;
  }

  if (Shift == IR::ShiftType::LSL) {
    // For i32/i64, CF is Src1[Width - count]. Count is nonzero in this block.
    EmitMaskedLocal(Function, WasmScratchLocal1, Width);
    if (ConstCount) {
      Function.I64Const(static_cast<int64_t>(Width - *ConstCount));
    } else {
      Function.I64Const(Width);
      Function.LocalGet(WasmScratchLocal2);
      Function.I64Sub();
    }
    Function.I64ShrU();
  } else {
    // LSR and ASR take Src1[count - 1]. ASR's source is first sign extended
    // from the IR operation width so counts beyond i8/i16 keep its sign bit.
    if (Shift == IR::ShiftType::ASR) {
      EmitExtendSignedLocal(Function, WasmScratchLocal1, Width);
    } else {
      EmitMaskedLocal(Function, WasmScratchLocal1, Width);
    }
    if (ConstCount) {
      Function.I64Const(static_cast<int64_t>(*ConstCount - 1));
    } else {
      Function.LocalGet(WasmScratchLocal2);
      Function.I64Const(1);
      Function.I64Sub();
    }
    Function.I64ShrU();
  }
  EmitExtractBitToPackedFlag(Function, 0, PackedCBit, InvertCF);
}

void EmitShiftFlagsOverflow(CodeEmitter::FunctionEmitter& Function, uint32_t Width) {
  // The native implementation deterministically chooses bit Width-1 of
  // Src1 XOR Result for LSL/LSR; x86 only defines OF for count one.
  Function.LocalGet(WasmScratchLocal1);
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Xor();
  EmitExtractBitToPackedFlag(Function, Width - 1, PackedVBit);
}

void EmitShiftFlagsNZ(CodeEmitter::FunctionEmitter& Function, uint32_t Width) {
  Function.LocalGet(WasmScratchLocal0);
  EmitExtractBitToPackedFlag(Function, Width - 1, 31);

  EmitMaskedLocal(Function, WasmScratchLocal0, Width);
  Function.I64Eqz();
  Function.I64ExtendI32U();
  Function.I64Const(30);
  Function.I64Shl();
  Function.I64Or();
}

void EmitVariableShiftFlags(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Op = Context.IR.GetOp<IR::IROp_ShiftFlags>(CodeNode);
  const uint32_t Width = RequireFlagWidth(Op->Size, "ShiftFlags");
  Require(Op->Shift == IR::ShiftType::LSL || Op->Shift == IR::ShiftType::LSR || Op->Shift == IR::ShiftType::ASR,
          "Wasm64 ShiftFlags does not support shift type {}", static_cast<uint32_t>(Op->Shift));
  Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 ShiftFlags must return an i64 raw PF value");

  const IR::PhysicalRegister Destination(CodeNode);
  Require(!Destination.IsInvalid(), "Wasm64 ShiftFlags has an invalid destination register");
  const uint32_t DestLocal = LocalForRegister(Destination);
  const std::optional<uint32_t> ConstCount = TryGetMaskedShiftCount(Context.IR, Op->Src2, Op->Size);
  if (ConstCount && *ConstCount == 0) {
    EmitValue(Context.Function, Context.IR, Op->PFInput, Context.GuestEntry);
    Context.Function.LocalSet(DestLocal);
    return;
  }

  // Snapshot every SSA input before writing the output: RA may assign the PF
  // result to any one of these input registers.
  EmitValue(Context.Function, Context.IR, Op->Result, Context.GuestEntry);
  Context.Function.LocalSet(WasmScratchLocal0);
  if (IsSameOperand(Op->Result, Op->Src1)) {
    Context.Function.LocalGet(WasmScratchLocal0);
  } else {
    EmitValue(Context.Function, Context.IR, Op->Src1, Context.GuestEntry);
  }
  Context.Function.LocalSet(WasmScratchLocal1);

  if (ConstCount) {
    EmitMaskedLocal(Context.Function, WasmScratchLocal0, Width);
    Context.Function.LocalSet(DestLocal);
  } else {
    EmitValue(Context.Function, Context.IR, Op->Src2, Context.GuestEntry);
    Context.Function.LocalSet(WasmScratchLocal2);
    EmitValue(Context.Function, Context.IR, Op->PFInput, Context.GuestEntry);
    Context.Function.LocalSet(WasmArithmeticResultLocal);

    // Variable x86 shifts mask by 0x1f, or 0x3f for 64-bit operands. This is
    // deliberately not reduced modulo i8/i16 width.
    EmitMaskShiftCount(Context.Function, WasmScratchLocal2, Op->Size);

    // Return the old PF input exactly for a zero masked count. For nonzero
    // counts the raw parity value is the Result truncated to the operand width.
    Context.Function.LocalGet(WasmArithmeticResultLocal);
    EmitMaskedLocal(Context.Function, WasmScratchLocal0, Width);
    Context.Function.LocalGet(WasmScratchLocal2);
    Context.Function.I64Eqz();
    Context.Function.Select();
    Context.Function.LocalSet(DestLocal);

    Context.Function.LocalGet(WasmScratchLocal2);
    Context.Function.I32WrapI64();
    Context.Function.If();
  }

  Context.Function.LocalGet(WasmStateParameter);
  EmitShiftFlagsNZ(Context.Function, Width);
  EmitShiftFlagsCarry(Context.Function, Width, Op->Shift, Op->InvertCF, ConstCount);
  Context.Function.I64Or();
  if (Op->Shift == IR::ShiftType::ASR) {
    // Native ASR flag lowering does not write OF.
    Context.Function.LocalGet(WasmStateParameter);
    Require(Context.Function.I64Load32U(NZCVOffset), "Wasm64 could not load packed NZCV for ShiftFlags");
    Context.Function.I64Const(PackedVMask);
    Context.Function.I64And();
    Context.Function.I64Or();
  } else {
    EmitShiftFlagsOverflow(Context.Function, Width);
    Context.Function.I64Or();
  }
  Require(Context.Function.I64Store32(NZCVOffset), "Wasm64 could not store packed NZCV for ShiftFlags");
  if (!ConstCount) {
    Context.Function.End();
  }
}

void EmitRotateFlags(LoweringContext& Context, IR::Ref CodeNode) {
  const auto* Op = Context.IR.GetOp<IR::IROp_RotateFlags>(CodeNode);
  const uint32_t Width = RequireFlagWidth(Op->Size, "RotateFlags");
  const std::optional<uint32_t> ConstCount = TryGetMaskedShiftCount(Context.IR, Op->Shift, Op->Size);
  if (ConstCount && *ConstCount == 0) {
    return;
  }

  // Snapshot both SSA inputs before modifying packed flags.
  EmitValue(Context.Function, Context.IR, Op->Result, Context.GuestEntry);
  Context.Function.LocalSet(WasmScratchLocal0);

  if (!ConstCount) {
    EmitValue(Context.Function, Context.IR, Op->Shift, Context.GuestEntry);
    Context.Function.LocalSet(WasmScratchLocal1);

    // Frontend already masks this value; repeat the x86 mask here to make the
    // lowering's zero-count condition explicit. For i8/i16 it remains 5 bits,
    // so nonzero multiples of the operand width still update CF/OF.
    EmitMaskShiftCount(Context.Function, WasmScratchLocal1, Op->Size);

    Context.Function.LocalGet(WasmScratchLocal1);
    Context.Function.I32WrapI64();
    Context.Function.If();
  }
  Context.Function.LocalGet(WasmStateParameter);
  Context.Function.LocalGet(WasmStateParameter);
  Require(Context.Function.I64Load32U(NZCVOffset), "Wasm64 could not load packed NZCV for RotateFlags");
  Context.Function.I64Const(PackedNZMask);
  Context.Function.I64And();

  // FEX stores carry inverted in NZCV for rotate lowering, matching the
  // frontend's RectifyCarryInvert(true).
  Context.Function.LocalGet(WasmScratchLocal0);
  EmitExtractBitToPackedFlag(Context.Function, Op->Left ? 0 : (Width - 1), PackedCBit, true);
  Context.Function.I64Or();

  // Native chooses these OF values for every nonzero masked count; x86 only
  // defines them when the effective count is one.
  Context.Function.LocalGet(WasmScratchLocal0);
  if (Op->Left) {
    Context.Function.LocalGet(WasmScratchLocal0);
    Context.Function.I64Const(Width - 1);
    Context.Function.I64ShrU();
  } else {
    Context.Function.I64Const(Width - 1);
    Context.Function.I64ShrU();
    Context.Function.LocalGet(WasmScratchLocal0);
    Context.Function.I64Const(Width - 2);
    Context.Function.I64ShrU();
  }
  Context.Function.I64Xor();
  EmitExtractBitToPackedFlag(Context.Function, 0, PackedVBit);
  Context.Function.I64Or();
  Require(Context.Function.I64Store32(NZCVOffset), "Wasm64 could not store packed NZCV for RotateFlags");
  if (!ConstCount) {
    Context.Function.End();
  }
}

} // namespace

void EmitShiftFlags(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_SHIFTFLAGS: EmitVariableShiftFlags(Context, CodeNode, IROp); return;
  case IR::IROps::OP_ROTATEFLAGS: EmitRotateFlags(Context, CodeNode); return;
  default: Require(false, "Wasm64 shift-flag lowering received unsupported IR opcode {}", IR::GetName(IROp->Op)); return;
  }
}

} // namespace FEXCore::CPU::Wasm64
