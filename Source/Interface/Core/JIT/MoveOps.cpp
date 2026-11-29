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
} // namespace

void LoweringContext::Op_Constant(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
  const auto* Constant = IR.GetOp<IR::IROp_Constant>(CodeNode);
  const uint64_t Normalized = Constant->Constant & LowBitsMask(BitWidth);
  Function.I64Const(std::bit_cast<int64_t>(Normalized));
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
  return;
}

void LoweringContext::Op_EntrypointOffset(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
  const auto* Offset = IR.GetOp<IR::IROp_EntrypointOffset>(CodeNode);
  const uint64_t Normalized = (GuestEntry + static_cast<uint64_t>(Offset->Offset)) & LowBitsMask(BitWidth);
  Function.I64Const(std::bit_cast<int64_t>(Normalized));
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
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
  if (!Store->Value.IsInvalid() && !Store->Value.IsImmediate()) {
    const auto* SrcHeader = IR.GetOp<IR::IROp_Header>(Store->Value);
    if (SrcHeader->Op != IR::IROps::OP_INLINECONSTANT && SrcHeader->Op != IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
      const IR::PhysicalRegister SrcReg(IR.GetNode(Store->Value));
      if (SrcReg.AsRegClass() == IR::RegClass::GPRFixed && LocalForRegister(SrcReg) == DestLocal) {
        return;
      }
    }
  }
  EmitValue(Function, IR, Store->Value, GuestEntry);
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
    if (SrcHeader->Op != IR::IROps::OP_INLINEENTRYPOINTOFFSET && IROp->Size == IR::OpSize::i64Bit) {
      const IR::PhysicalRegister SrcReg(IR.GetNode(Copy->Source));
      if ((SrcReg.AsRegClass() == IR::RegClass::GPR || SrcReg.AsRegClass() == IR::RegClass::GPRFixed) &&
          LocalForRegister(SrcReg) == DestLocal) {
        return;
      }
    }
  }
  EmitValue(Function, IR, Copy->Source, GuestEntry);
  NormalizeIntegerTop(Function, IROp->Size);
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
  // This is a real tied-source move. Reading first keeps the post-RA source
  // valid when the allocated destination aliases it, while retaining the IR's
  // non-SSA poison boundary as an ordinary runtime value copy.
  EmitValue(Context.Function, Context.IR, Handle->Value, Context.GuestEntry);
  Context.Function.LocalSet(LocalForRegister(Destination));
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

  constexpr uint32_t Scratch = WasmScratchLocal0;
  EmitValue(Function, IR, Source, GuestEntry);
  Function.LocalSet(Scratch);

  if (IsBitReverse) {
    EmitSwapStage(Function, Scratch, 0x5555'5555'5555'5555ULL, 1);
    EmitSwapStage(Function, Scratch, 0x3333'3333'3333'3333ULL, 2);
    EmitSwapStage(Function, Scratch, 0x0f0f'0f0f'0f0f'0f0fULL, 4);
    EmitSwapStage(Function, Scratch, 0x00ff'00ff'00ff'00ffULL, 8);
    EmitSwapStage(Function, Scratch, 0x0000'ffff'0000'ffffULL, 16);
    if (IROp->Size == IR::OpSize::i64Bit) {
      EmitSwapStage(Function, Scratch, 0x0000'0000'ffff'ffffULL, 32);
    }
  } else {
    switch (IROp->Size) {
    case IR::OpSize::i16Bit: EmitSwapStage(Function, Scratch, 0x00ff, 8); break;
    case IR::OpSize::i32Bit:
      EmitSwapStage(Function, Scratch, 0x00ff'00ff, 8);
      EmitSwapStage(Function, Scratch, 0x0000'ffff, 16);
      break;
    case IR::OpSize::i64Bit:
      EmitSwapStage(Function, Scratch, 0x00ff'00ff'00ff'00ffULL, 8);
      EmitSwapStage(Function, Scratch, 0x0000'ffff'0000'ffffULL, 16);
      EmitSwapStage(Function, Scratch, 0x0000'0000'ffff'ffffULL, 32);
      break;
    default: Require(false, "Wasm64 Rev supports only 16/32/64-bit values"); break;
    }
  }

  Function.LocalGet(Scratch);
  if (IROp->Size != IR::OpSize::i16Bit) {
    NormalizeIntegerTop(Function, IROp->Size);
  }
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
  return;
}

} // namespace FEXCore::CPU::Wasm64
