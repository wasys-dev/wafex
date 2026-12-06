// SPDX-License-Identifier: MIT

#include "IRCompiler.h"

namespace FEXCore::CPU::Wasm64 {

void LoweringContext::Op_Fence(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  (void)IROp;
  const auto* Fence = IR.GetOp<IR::IROp_Fence>(CodeNode);
  switch (Fence->Fence) {
  case IR::FenceType::Load:
  case IR::FenceType::Store:
  case IR::FenceType::LoadStore:
    // Wasm's shared-memory atomic fence is sequentially consistent, which
    // safely covers every guest data-memory fence supported by this backend.
    Function.AtomicFence();
    return;
  case IR::FenceType::Inst:
    Require(false, "Wasm64 does not support instruction-fetch fence type {}", static_cast<uint8_t>(Fence->Fence));
    return;
  default: Require(false, "Wasm64 does not support fence type {}", static_cast<uint8_t>(Fence->Fence)); return;
  }
}

void LoweringContext::Op_Atomic(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  WasmGuestAtomicOperation Operation;
  IR::OrderedNodeWrapper Addr {};
  IR::OrderedNodeWrapper Value {};
  IR::OrderedNodeWrapper Expected {};
  IR::OrderedNodeWrapper Desired {};
  switch (IROp->Op) {
  case IR::IROps::OP_CAS: {
    const auto* CAS = IR.GetOp<IR::IROp_CAS>(CodeNode);
    Operation = WasmGuestAtomicOperation::CompareExchange;
    Addr = CAS->Addr;
    Expected = CAS->Expected;
    Desired = CAS->Desired;
    break;
  }
  case IR::IROps::OP_ATOMICSWAP: {
    const auto* Swap = IR.GetOp<IR::IROp_AtomicSwap>(CodeNode);
    Operation = WasmGuestAtomicOperation::Swap;
    Addr = Swap->Addr;
    Value = Swap->Value;
    break;
  }
  case IR::IROps::OP_ATOMICFETCHADD: {
    const auto* Fetch = IR.GetOp<IR::IROp_AtomicFetchAdd>(CodeNode);
    Operation = WasmGuestAtomicOperation::Add;
    Addr = Fetch->Addr;
    Value = Fetch->Value;
    break;
  }
  case IR::IROps::OP_ATOMICFETCHSUB: {
    const auto* Fetch = IR.GetOp<IR::IROp_AtomicFetchSub>(CodeNode);
    Operation = WasmGuestAtomicOperation::Subtract;
    Addr = Fetch->Addr;
    Value = Fetch->Value;
    break;
  }
  case IR::IROps::OP_ATOMICFETCHAND: {
    const auto* Fetch = IR.GetOp<IR::IROp_AtomicFetchAnd>(CodeNode);
    Operation = WasmGuestAtomicOperation::And;
    Addr = Fetch->Addr;
    Value = Fetch->Value;
    break;
  }
  case IR::IROps::OP_ATOMICFETCHCLR: {
    const auto* Fetch = IR.GetOp<IR::IROp_AtomicFetchCLR>(CodeNode);
    Operation = WasmGuestAtomicOperation::Clear;
    Addr = Fetch->Addr;
    Value = Fetch->Value;
    break;
  }
  case IR::IROps::OP_ATOMICFETCHOR: {
    const auto* Fetch = IR.GetOp<IR::IROp_AtomicFetchOr>(CodeNode);
    Operation = WasmGuestAtomicOperation::Or;
    Addr = Fetch->Addr;
    Value = Fetch->Value;
    break;
  }
  case IR::IROps::OP_ATOMICFETCHXOR: {
    const auto* Fetch = IR.GetOp<IR::IROp_AtomicFetchXor>(CodeNode);
    Operation = WasmGuestAtomicOperation::Xor;
    Addr = Fetch->Addr;
    Value = Fetch->Value;
    break;
  }
  case IR::IROps::OP_ATOMICFETCHNEG: {
    const auto* Fetch = IR.GetOp<IR::IROp_AtomicFetchNeg>(CodeNode);
    Operation = WasmGuestAtomicOperation::Negate;
    Addr = Fetch->Addr;
    break;
  }
  default: Require(false, "Wasm64 does not lower atomic IR opcode {}", IR::GetName(IROp->Op)); return;
  }

  const uint32_t Width = RequireIntegerBitWidth(IROp->Size);
  const uint64_t Mask = LowBitsMask(Width);
  const auto EmitOperand = [&](IR::OrderedNodeWrapper Operand) {
    EmitValue(Function, IR, Operand, GuestEntry);
    if (Width < 64) {
      Function.I64Const(static_cast<int64_t>(Mask));
      Function.I64And();
    }
  };

  // Stack ABI before the common helper: [address, value, expected]. The
  // helper appends Frame, width, and operation, then returns the old value.
  EmitMemoryAddress(Function, IR, Addr, IR::OrderedNodeWrapper {}, IR::MemOffsetType::SXTX, 1, GuestEntry);
  if (Operation == WasmGuestAtomicOperation::CompareExchange) {
    EmitOperand(Desired);
    EmitOperand(Expected);
  } else {
    if (Operation == WasmGuestAtomicOperation::Negate) {
      Function.I64Const(0);
    } else {
      EmitOperand(Value);
    }
    Function.I64Const(0);
  }

  EmitGuestMemoryAtomic(*this, IROp->Size, Operation);
  Function.LocalSet(WasmMemoryResultLocal);
  Function.LocalGet(WasmMemoryResultLocal);
  if (Width < 64) {
    Function.I64Const(static_cast<int64_t>(Mask));
    Function.I64And();
  }
  if (IROp->Size == IR::OpSize::i32Bit) {
    NormalizeIntegerTop(Function, IROp->Size);
  }
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
}

} // namespace FEXCore::CPU::Wasm64
