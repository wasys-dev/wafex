// SPDX-License-Identifier: MIT

#include "IRCompiler.h"

#include <bit>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
uint32_t PairElementBytes(IR::RegClass Class, IR::OpSize Size) {
  if (Class == IR::RegClass::GPR) {
    switch (Size) {
    case IR::OpSize::i32Bit: return 4;
    case IR::OpSize::i64Bit: return 8;
    default: Require(false, "Wasm64 GPR pair memory op does not support size {}", static_cast<uint8_t>(Size)); return 0;
    }
  }

  Require(Class == IR::RegClass::FPR, "Wasm64 pair memory op does not support register class {}", static_cast<uint32_t>(Class));
  switch (Size) {
  case IR::OpSize::i32Bit: return 4;
  case IR::OpSize::i64Bit: return 8;
  case IR::OpSize::i128Bit: return 16;
  default: Require(false, "Wasm64 FPR pair memory op does not support size {}", static_cast<uint8_t>(Size)); return 0;
  }
}

int64_t PairOffset(uint32_t Offset) {
  return static_cast<int64_t>(std::bit_cast<int32_t>(Offset));
}

bool IsPairRegisterClass(IR::RegClass RegisterClass, IR::RegClass PairClass) {
  if (RegisterClass == PairClass) {
    return true;
  }
  return (PairClass == IR::RegClass::GPR && RegisterClass == IR::RegClass::GPRFixed) ||
         (PairClass == IR::RegClass::FPR && RegisterClass == IR::RegClass::FPRFixed);
}

uint32_t RequirePairOutputLocal(IR::OrderedNodeWrapper Output, IR::RegClass PairClass, const char* OutputName) {
  Require(Output.IsImmediate(), "Wasm64 pair load {} output is not a physical register", OutputName);
  const IR::PhysicalRegister Register(Output);
  Require(IsPairRegisterClass(Register.AsRegClass(), PairClass), "Wasm64 pair load {} class does not match pair class", OutputName);
  return LocalForRegister(Register);
}

void EmitPairFPRValue(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value) {
  Require(!Value.IsInvalid(), "Wasm64 pair store received an invalid FPR value");
  const IR::PhysicalRegister Register = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
  Require(Register.AsRegClass() == IR::RegClass::FPR || Register.AsRegClass() == IR::RegClass::FPRFixed,
          "Wasm64 pair store vector operand is not assigned to an FPR local");

  if (Register.AsRegClass() == IR::RegClass::FPR) {
    Require(Register.Reg < WasmFPRLocalCount, "Wasm64 allocated pair-store FPR operand {} is out of range", Register.Reg);
  } else {
    Require(Register.Reg < Wasm64FixedFPRCount, "Wasm64 fixed pair-store FPR operand {} is out of range", Register.Reg);
  }

  if (!Value.IsImmediate()) {
    const auto* Header = IR.GetOp<IR::IROp_Header>(Value);
    Require(Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit || Header->Size == IR::OpSize::i128Bit,
            "Wasm64 pair store vector operand has unsupported SSA size {}", static_cast<uint8_t>(Header->Size));
  }

  Function.LocalGet(LocalForRegister(Register));
}

void EmitPairEffectiveAddress(CodeEmitter::FunctionEmitter& Function, int64_t Offset) {
  Function.LocalGet(WasmScratchLocal0);
  if (Offset != 0) {
    Function.I64Const(Offset);
    Function.I64Add();
  }
}

void EmitPairLoad(LoweringContext& Context, IR::RegClass Class, IR::OpSize Size, int64_t ElementOffset) {
  uint32_t FlatDisp = 0;
  if (Context.SystemImports != nullptr && Context.SystemImports->DirectFlatGuestMemory &&
      ElementOffset > 0 && ElementOffset <= 0x7fffffffLL) {
    FlatDisp = static_cast<uint32_t>(ElementOffset);
    Context.Function.LocalGet(WasmScratchLocal0);
  } else {
    EmitPairEffectiveAddress(Context.Function, ElementOffset);
  }
  if (Class == IR::RegClass::GPR) {
    EmitGuestMemoryLoad(Context, Size, nullptr, FlatDisp);
    return;
  }

  EmitGuestMemoryVectorLoad(Context, Size, FlatDisp);
}

void EmitPairStore(LoweringContext& Context, IR::RegClass Class, IR::OpSize Size, IR::OrderedNodeWrapper Value, int64_t ElementOffset) {
  auto& Function = Context.Function;
  uint32_t FlatDisp = 0;
  if (Context.SystemImports != nullptr && Context.SystemImports->DirectFlatGuestMemory &&
      ElementOffset > 0 && ElementOffset <= 0x7fffffffLL) {
    FlatDisp = static_cast<uint32_t>(ElementOffset);
    Function.LocalGet(WasmScratchLocal0);
  } else {
    EmitPairEffectiveAddress(Function, ElementOffset);
  }

  if (Class == IR::RegClass::GPR) {
    EmitValue(Function, Context.IR, Value, Context.GuestEntry);
    EmitGuestMemoryStore(Context, Size, nullptr, FlatDisp);
    return;
  }

  EmitPairFPRValue(Function, Context.IR, Value);
  EmitGuestMemoryVectorStore(Context, Size, FlatDisp);
}
} // namespace

void EmitMemoryPair(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 pair memory emitter received null IR op");
  const bool IsLoad = IROp->Op == IR::IROps::OP_LOADMEMPAIR;
  Require(IsLoad || IROp->Op == IR::IROps::OP_STOREMEMPAIR, "Wasm64 pair memory emitter received unsupported IR opcode");

  auto& Function = Context.Function;
  IR::OrderedNodeWrapper Addr {};
  IR::RegClass Class {};
  uint32_t Offset {};
  IR::OrderedNodeWrapper Value1 {};
  IR::OrderedNodeWrapper Value2 {};
  if (IsLoad) {
    const auto* Pair = Context.IR.GetOp<IR::IROp_LoadMemPair>(CodeNode);
    Require(Pair != nullptr, "Wasm64 LoadMemPair missing payload");
    Addr = Pair->Addr;
    Class = Pair->Class;
    Offset = Pair->Offset;
  } else {
    const auto* Pair = Context.IR.GetOp<IR::IROp_StoreMemPair>(CodeNode);
    Require(Pair != nullptr, "Wasm64 StoreMemPair missing payload");
    Addr = Pair->Addr;
    Class = Pair->Class;
    Offset = Pair->Offset;
    Value1 = Pair->Value1;
    Value2 = Pair->Value2;
  }
  Require(!Addr.IsInvalid(), "Wasm64 pair memory emitter received invalid address");

  const uint32_t ElementBytes = PairElementBytes(Class, IROp->Size);
  const int64_t SignedOffset = PairOffset(Offset);

  // Keep the original base alive before writing either output. The IR offset
  // is a signed 32-bit displacement stored in a u32 field by the schema.
  EmitMemoryAddress(Function, Context.IR, Addr, IR::OrderedNodeWrapper {}, IR::MemOffsetType::SXTX, 1, Context.GuestEntry);
  Function.LocalSet(WasmScratchLocal0);

  if (IsLoad) {
    const auto* Pair = Context.IR.GetOp<IR::IROp_LoadMemPair>(CodeNode);
    const uint32_t Out1 = RequirePairOutputLocal(Pair->OutValue1, Class, "first");
    const uint32_t Out2 = RequirePairOutputLocal(Pair->OutValue2, Class, "second");
    const int64_t FirstOffset = SignedOffset;
    const int64_t SecondOffset = SignedOffset + ElementBytes;
    EmitPairLoad(Context, Class, IROp->Size, FirstOffset);
    EmitPairLoad(Context, Class, IROp->Size, SecondOffset);
    Function.LocalSet(Out2);
    Function.LocalSet(Out1);
    return;
  }

  const int64_t FirstOffset = SignedOffset;
  const int64_t SecondOffset = SignedOffset + ElementBytes;
  EmitPairStore(Context, Class, IROp->Size, Value1, FirstOffset);
  EmitPairStore(Context, Class, IROp->Size, Value2, SecondOffset);
}

} // namespace FEXCore::CPU::Wasm64
