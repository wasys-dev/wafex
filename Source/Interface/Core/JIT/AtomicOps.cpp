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
  case IR::FenceType::Inst:
    // Wasm's shared-memory atomic fence is sequentially consistent; instruction
    // cache coherence is handled via software MTRACK invalidation on Wasm64.
    Function.AtomicFence();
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

  const uint32_t Width = ScalarSize(IROp->Size) * 8;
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
    // CMPXCHG's destination register is also its accumulator input. The
    // atomic helper can take a guest-fault exit before the old memory value is
    // written back, so publish the full expected accumulator value to that
    // local before the helper. Emit Desired first because it may share the
    // destination local after register allocation. Keep the unmasked expected
    // value for a fault exit, then mask only the helper operand to the CAS
    // width.
    EmitOperand(Desired);
    EmitValue(Function, IR, Expected, GuestEntry);
    Function.LocalTee(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    if (Width < 64) {
      Function.I64Const(static_cast<int64_t>(Mask));
      Function.I64And();
    }
  } else {
    if (Operation == WasmGuestAtomicOperation::Negate) {
      Function.I64Const(0);
    } else {
      // XCHG and XADD return the old memory value in their register operand.
      // On a fault the guest register has not been written, so preserve the
      // evaluated input before entering the helper. Only do this when RA has
      // assigned the result to that same physical register: memory-only RMWs
      // also use this IR family but must leave their source GPR untouched.
      EmitValue(Function, IR, Value, GuestEntry);
      const IR::PhysicalRegister OutputRegister = IR::PhysicalRegister(CodeNode);
      if ((Operation == WasmGuestAtomicOperation::Swap || Operation == WasmGuestAtomicOperation::Add) &&
          !Value.IsImmediate() && IR::PhysicalRegister(IR.GetNode(Value)) == OutputRegister) {
        Function.LocalTee(LocalForRegister(OutputRegister));
      }
      if (Width < 64) {
        Function.I64Const(static_cast<int64_t>(Mask));
        Function.I64And();
      }
    }
    Function.I64Const(0);
  }

  EmitGuestMemoryAtomic(*this, IROp->Size, Operation);
  if (IROp->Size == IR::OpSize::i32Bit) {
    NormalizeIntegerTop(Function, IROp->Size);
  } else if (Width < 32) {
    Function.I64Const(static_cast<int64_t>(Mask));
    Function.I64And();
  }
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
}

} // namespace FEXCore::CPU::Wasm64
