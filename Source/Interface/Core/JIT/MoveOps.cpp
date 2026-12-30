// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <bit>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  void EmitSwapStage(CodeEmitter::FunctionEmitter& Function, uint32_t Local, uint64_t LowMask, uint32_t Shift) {
    const uint64_t HighMask = LowMask << Shift;
    Function.LocalGet(Local);
    Function.I64Const(std::bit_cast<int64_t>(LowMask));
    Function.I64And();
    Function.I64Const(Shift);
    Function.I64Shl();
    Function.LocalGet(Local);
    Function.I64Const(std::bit_cast<int64_t>(HighMask));
    Function.I64And();
    Function.I64Const(Shift);
    Function.I64ShrU();
    Function.I64Or();
    Function.LocalSet(Local);
  }

  void EmitSwapStage32(CodeEmitter::FunctionEmitter& Function, uint32_t Local, uint32_t LowMask, uint32_t Shift) {
    const uint32_t HighMask = LowMask << Shift;
    Function.LocalGet(Local);
    Function.I32Const(std::bit_cast<int32_t>(LowMask));
    Function.I32And();
    Function.I32Const(static_cast<int32_t>(Shift));
    Function.I32Shl();
    Function.LocalGet(Local);
    Function.I32Const(std::bit_cast<int32_t>(HighMask));
    Function.I32And();
    Function.I32Const(static_cast<int32_t>(Shift));
    Function.I32ShrU();
    Function.I32Or();
    Function.LocalSet(Local);
  }

  bool IsSameGPRLocal(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint32_t DestLocal) {
    if (Value.IsInvalid()) {
      return false;
    }
    if (!Value.IsImmediate()) {
      const auto* Header = IR.GetOp<IR::IROp_Header>(Value);
      if (Header->Op == IR::IROps::OP_INLINECONSTANT || Header->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
        return false;
      }
    }
    const IR::PhysicalRegister SrcReg = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
    return (SrcReg.AsRegClass() == IR::RegClass::GPR || SrcReg.AsRegClass() == IR::RegClass::GPRFixed) &&
           LocalForRegister(SrcReg) == DestLocal;
  }
} // namespace

void LoweringContext::Op_Constant(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
  const IR::PhysicalRegister DestReg(CodeNode);
  const auto* Constant = IR.GetOp<IR::IROp_Constant>(CodeNode);
  const uint64_t Normalized = Constant->Constant & LowBitsMask(BitWidth);
  Function.I64Const(std::bit_cast<int64_t>(Normalized));
  Function.LocalSet(LocalForRegister(DestReg));
  return;
}

void LoweringContext::Op_EntrypointOffset(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
  const IR::PhysicalRegister DestReg(CodeNode);
  const auto* Offset = IR.GetOp<IR::IROp_EntrypointOffset>(CodeNode);
  const uint64_t Normalized = (GuestEntry + static_cast<uint64_t>(Offset->Offset)) & LowBitsMask(BitWidth);
  Function.I64Const(std::bit_cast<int64_t>(Normalized));
  Function.LocalSet(LocalForRegister(DestReg));
  return;
}

void LoweringContext::Op_LoadRegister(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Load = IR.GetOp<IR::IROp_LoadRegister>(CodeNode);
  Require(Load->Class == IR::RegClass::GPR && Load->Reg < GuestGPRCount, "Wasm64 only supports loading one of the 16 guest GPRs");
  (void)RequireIntegerBitWidth(IROp->Size);
  const uint32_t SrcLocal = WasmFixedRegisterLocalBase + Load->Reg;
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  if (IROp->Size == IR::OpSize::i64Bit && SrcLocal == DestLocal) {
    return;
  }
  Function.LocalGet(SrcLocal);
  NormalizeIntegerTop(Function, IROp->Size);
  Function.LocalSet(DestLocal);
  return;
}

void LoweringContext::Op_StoreRegister(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Store = IR.GetOp<IR::IROp_StoreRegister>(CodeNode);
  const IR::PhysicalRegister Destination = IR::PhysicalRegister(CodeNode);
  Require(Destination.AsRegClass() == IR::RegClass::GPRFixed && Destination.Reg < GuestGPRCount, "Wasm64 only supports storing one of the "
                                                                                                 "16 guest GPRs");
  Require(IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit, "Wasm64 only supports 32/64-bit guest GPR register stores");
  const uint32_t DestLocal = WasmFixedRegisterLocalBase + Destination.Reg;
  // H2-w362: Elide redundant i32.wrap_i64 + i64.extend_i32_u when source is
  // already proven zero-extended to 32 bits in the current basic block.
  const bool ZExt32Elide = (IROp->Size == IR::OpSize::i32Bit && IsKnownZeroExt32Wrapper(Store->Value));
  if ((IROp->Size == IR::OpSize::i64Bit || ZExt32Elide) && IsSameGPRLocal(IR, Store->Value, DestLocal)) {
    return;
  }
  if (CurrentStoreValueDeadAfterOp && !Store->Value.IsInvalid()) {
    bool IsInline = false;
    if (!Store->Value.IsImmediate()) {
      const auto* VH = IR.GetOp<IR::IROp_Header>(Store->Value);
      IsInline = VH->Op == IR::IROps::OP_INLINECONSTANT || VH->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET;
    }
    if (!IsInline) {
      const IR::PhysicalRegister SrcReg =
        Store->Value.IsImmediate() ? IR::PhysicalRegister(Store->Value) : IR::PhysicalRegister(IR.GetNode(Store->Value));
      if (SrcReg.AsRegClass() == IR::RegClass::GPR) {
        const uint32_t SrcLocal = LocalForRegister(SrcReg);
        if ((IROp->Size == IR::OpSize::i64Bit || ZExt32Elide) && Function.TryRetargetLastLocalSet(SrcLocal, DestLocal)) {
          return;
        }
        if (IROp->Size == IR::OpSize::i32Bit) {
          Function.SetConsumeDeadLocal(SrcLocal);
        }
      }
    }
  }
  EmitValue(Function, IR, Store->Value, GuestEntry);
  Function.ClearConsumeDeadLocal();
  if (!ZExt32Elide) {
    NormalizeIntegerTop(Function, IROp->Size);
  }
  Function.LocalSet(DestLocal);
  return;
}

void LoweringContext::Op_Copy(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
  const auto* Copy = IR.GetOp<IR::IROp_Copy>(CodeNode);
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  if (!Copy->Source.IsInvalid() && !Copy->Source.IsImmediate()) {
    const auto* SrcHeader = IR.GetOp<IR::IROp_Header>(Copy->Source);
    if (SrcHeader->Op == IR::IROps::OP_INLINECONSTANT) {
      const uint64_t Normalized = IR.GetOp<IR::IROp_InlineConstant>(Copy->Source)->Constant & LowBitsMask(BitWidth);
      Function.I64Const(std::bit_cast<int64_t>(Normalized));
      Function.LocalSet(DestLocal);
      return;
    }
    if (SrcHeader->Op == IR::IROps::OP_CONSTANT) {
      const uint64_t Normalized = IR.GetOp<IR::IROp_Constant>(Copy->Source)->Constant & LowBitsMask(BitWidth);
      Function.I64Const(std::bit_cast<int64_t>(Normalized));
      Function.LocalSet(DestLocal);
      return;
    }
    if (SrcHeader->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
      const uint64_t Normalized =
        (GuestEntry + static_cast<uint64_t>(IR.GetOp<IR::IROp_InlineEntrypointOffset>(Copy->Source)->Offset)) & LowBitsMask(BitWidth);
      Function.I64Const(std::bit_cast<int64_t>(Normalized));
      Function.LocalSet(DestLocal);
      return;
    }
  }
  const bool ZExt32Elide = (IROp->Size == IR::OpSize::i32Bit && IsKnownZeroExt32Wrapper(Copy->Source));
  if ((IROp->Size == IR::OpSize::i64Bit || ZExt32Elide) && IsSameGPRLocal(IR, Copy->Source, DestLocal)) {
    return;
  }
  EmitValue(Function, IR, Copy->Source, GuestEntry);
  if (!ZExt32Elide) {
    NormalizeIntegerTop(Function, IROp->Size);
  }
  Function.LocalSet(DestLocal);
  return;
}

void EmitRMWHandle(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  constexpr const char* Operation = "RMWHandle";
  Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 {} requires an i64 result", Operation);

  const IR::PhysicalRegister Destination {CodeNode};
  if (Destination.AsRegClass() == IR::RegClass::GPR) {
    Require(Destination.Reg < WasmGPRLocalCount, "Wasm64 {} result GPR {} is out of range", Operation, Destination.Reg);
  } else if (Destination.AsRegClass() == IR::RegClass::GPRFixed) {
    Require(Destination.Reg < Wasm64FixedGPRCount, "Wasm64 {} fixed result GPR {} is out of range", Operation, Destination.Reg);
  } else {
    Require(false, "Wasm64 {} result must use an allocated or fixed GPR local", Operation);
  }

  const auto* Handle = Context.IR.GetOp<IR::IROp_RMWHandle>(CodeNode);
  const uint32_t DestLocal = LocalForRegister(Destination);
  if (IsSameGPRLocal(Context.IR, Handle->Value, DestLocal)) {
    return;
  }
  // This is a real tied-source move. Reading first keeps the post-RA source
  // valid when the allocated destination aliases it, while retaining the IR's
  // non-SSA poison boundary as an ordinary runtime value copy.
  EmitValue(Context.Function, Context.IR, Handle->Value, Context.GuestEntry);
  Context.Function.LocalSet(DestLocal);
}

void LoweringContext::Op_ByteSwap(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  IR::OrderedNodeWrapper Source;
  const bool IsBitReverse = IROp->Op == IR::IROps::OP_RBIT;
  if (IsBitReverse) {
    Source = IR.GetOp<IR::IROp_Rbit>(CodeNode)->Src;
    Require(IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit, "Wasm64 Rbit supports only 32/64-bit values");
  } else {
    Require(IROp->Op == IR::IROps::OP_REV, "Wasm64 byte/bit reverse received an unexpected IR op");
    Source = IR.GetOp<IR::IROp_Rev>(CodeNode)->Src;
    Require(IROp->Size == IR::OpSize::i16Bit || IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit, "Wasm64 Rev supports "
                                                                                                                      "only 16/32/64-bit "
                                                                                                                      "values");
  }

  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  EmitValue(Function, IR, Source, GuestEntry);
  Function.LocalSet(DestLocal);

  if (IsBitReverse) {
    if (IROp->Size == IR::OpSize::i64Bit) {
      EmitSwapStage(Function, DestLocal, 0x5555'5555'5555'5555ULL, 1);
      EmitSwapStage(Function, DestLocal, 0x3333'3333'3333'3333ULL, 2);
      EmitSwapStage(Function, DestLocal, 0x0f0f'0f0f'0f0f'0f0fULL, 4);
      EmitSwapStage(Function, DestLocal, 0x00ff'00ff'00ff'00ffULL, 8);
      EmitSwapStage(Function, DestLocal, 0x0000'ffff'0000'ffffULL, 16);
      Function.LocalGet(DestLocal);
      Function.I64Const(32);
      Function.I64Rotr();
      Function.LocalSet(DestLocal);
    } else {
      // i32Bit: perform all swap stages in i32 (half-size constants, zero upper-half work).
      uint32_t TempSlot = UINT32_MAX;
      const uint32_t TempI32 = Function.AllocI32Scratch(TempSlot);
      Function.LocalGet(DestLocal);
      Function.I32WrapI64();
      Function.LocalSet(TempI32);
      EmitSwapStage32(Function, TempI32, 0x5555'5555U, 1);
      EmitSwapStage32(Function, TempI32, 0x3333'3333U, 2);
      EmitSwapStage32(Function, TempI32, 0x0f0f'0f0fU, 4);
      EmitSwapStage32(Function, TempI32, 0x00ff'00ffU, 8);
      Function.LocalGet(TempI32);
      Function.I32Const(16);
      Function.I32Rotr();
      Function.I64ExtendI32U();
      Function.LocalSet(DestLocal);
    }
    return;
  }

  switch (IROp->Size) {
  case IR::OpSize::i16Bit: EmitSwapStage(Function, DestLocal, 0x00ff, 8); break;
  case IR::OpSize::i32Bit:
    // Native i32 byte-swap: ((x << 8) & 0xFF00FF00) | ((x >> 8) & 0x00FF00FF) then rotr 16.
    // Replaces two 64-bit swap stages + NormalizeIntegerTop (27 -> 17 ops).
    Function.LocalGet(DestLocal);
    Function.I32WrapI64();
    Function.I32Const(8);
    Function.I32Shl();
    Function.I32Const(static_cast<int32_t>(0xFF00FF00U));
    Function.I32And();
    Function.LocalGet(DestLocal);
    Function.I32WrapI64();
    Function.I32Const(8);
    Function.I32ShrU();
    Function.I32Const(0x00FF00FF);
    Function.I32And();
    Function.I32Or();
    Function.I32Const(16);
    Function.I32Rotr();
    Function.I64ExtendI32U();
    Function.LocalSet(DestLocal);
    break;
  case IR::OpSize::i64Bit:
    EmitSwapStage(Function, DestLocal, 0x00ff'00ff'00ff'00ffULL, 8);
    EmitSwapStage(Function, DestLocal, 0x0000'ffff'0000'ffffULL, 16);
    // Final 32-bit half-swap via native i64.rotr 32 (12 -> 4 ops).
    Function.LocalGet(DestLocal);
    Function.I64Const(32);
    Function.I64Rotr();
    Function.LocalSet(DestLocal);
    break;
  default: Require(false, "Wasm64 Rev supports only 16/32/64-bit values"); break;
  }
  return;
}

} // namespace FEXCore::CPU::Wasm64
