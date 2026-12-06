// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t GetSpillLocal(const SpillLocalMap* SpillLocals, uint32_t Slot, IR::RegClass Class) {
    Require(SpillLocals != nullptr, "Wasm64 spill operation has no spill-local map");
    const auto It = SpillLocals->find(SpillLocalKey(Slot, Class));
    Require(It != SpillLocals->end(), "Wasm64 spill slot {} for class {} was not registered", Slot, static_cast<uint32_t>(Class));
    return It->second;
  }

  void NormalizeSpillGPR(CodeEmitter::FunctionEmitter& Function, IR::OpSize Size) {
    switch (Size) {
    case IR::OpSize::i8Bit:
      Function.I64Const(0xff);
      Function.I64And();
      return;
    case IR::OpSize::i16Bit:
      Function.I64Const(0xffff);
      Function.I64And();
      return;
    case IR::OpSize::i32Bit: NormalizeIntegerTop(Function, Size); return;
    case IR::OpSize::i64Bit: return;
    default: Require(false, "Wasm64 GPR spills support only i8/i16/i32/i64 values");
    }
  }

  uint32_t SpillDestinationLocal(IR::Ref CodeNode, IR::RegClass Class) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (Class == IR::RegClass::GPR) {
      Require(Destination.AsRegClass() == IR::RegClass::GPR || Destination.AsRegClass() == IR::RegClass::GPRFixed, "Wasm64 GPR fill "
                                                                                                                   "destination is not a "
                                                                                                                   "GPR local");
    } else if (Class == IR::RegClass::FPR) {
      Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 FPR fill "
                                                                                                                   "destination is not an "
                                                                                                                   "FPR local");
    } else {
      Require(false, "Wasm64 spill class {} is unsupported", static_cast<uint32_t>(Class));
    }
    return LocalForRegister(Destination);
  }
} // namespace

void LoweringContext::Op_Spill(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 spill lowering received null IR op");
  uint32_t Slot;
  IR::RegClass Class;
  IR::OrderedNodeWrapper Value;
  const bool IsSpill = IROp->Op == IR::IROps::OP_SPILLREGISTER;
  if (IsSpill) {
    const auto* Spill = IR.GetOp<IR::IROp_SpillRegister>(CodeNode);
    Require(Spill != nullptr, "Wasm64 spill lowering missing SpillRegister payload");
    Require(!Spill->Value.IsInvalid(), "Wasm64 spill lowering received invalid value operand");
    Slot = Spill->Slot;
    Class = Spill->Class;
    Value = Spill->Value;
  } else if (IROp->Op == IR::IROps::OP_FILLREGISTER) {
    const auto* Fill = IR.GetOp<IR::IROp_FillRegister>(CodeNode);
    Require(Fill != nullptr, "Wasm64 spill lowering missing FillRegister payload");
    Slot = Fill->Slot;
    Class = Fill->Class;
  } else {
    EmitUnsupported(IROp);
    return;
  }

  Require(Class == IR::RegClass::GPR || Class == IR::RegClass::FPR, "Wasm64 spill operation only supports GPR and FPR classes, got {}",
          static_cast<uint32_t>(Class));
  const uint32_t Local = GetSpillLocal(SpillLocals, Slot, Class);
  if (Class == IR::RegClass::GPR) {
    (void)ScalarSize(IROp->Size);
    if (IsSpill) {
      EmitValue(Function, IR, Value, GuestEntry);
      NormalizeSpillGPR(Function, IROp->Size);
      Function.LocalSet(Local);
    } else {
      Function.LocalGet(Local);
      NormalizeSpillGPR(Function, IROp->Size);
      Function.LocalSet(SpillDestinationLocal(CodeNode, Class));
    }
    return;
  }

  Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 FPR spills support only 128-bit values");
  if (IsSpill) {
    EmitVectorValue(Function, IR, Value, GuestEntry);
    Function.LocalSet(Local);
  } else {
    Function.LocalGet(Local);
    Function.LocalSet(SpillDestinationLocal(CodeNode, Class));
  }
  return;
}
} // namespace FEXCore::CPU::Wasm64
