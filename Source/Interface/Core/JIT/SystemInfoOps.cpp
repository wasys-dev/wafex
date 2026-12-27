// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t GPROutputLocal(const IR::IRListView& IR, IR::OrderedNodeWrapper Output, const char* RegisterName) {
    Require(!Output.IsInvalid(), "Wasm64 system-info output {} is invalid", RegisterName);
    const IR::PhysicalRegister Register = Output.IsImmediate() ? IR::PhysicalRegister(Output) : IR::PhysicalRegister(IR.GetNode(Output));
    Require(Register.AsRegClass() == IR::RegClass::GPR || Register.AsRegClass() == IR::RegClass::GPRFixed,
            "Wasm64 system-info output {} must be allocated to a GPR", RegisterName);
    return LocalForRegister(Register);
  }

  uint32_t GPRNodeOutputLocal(IR::Ref Output, const char* RegisterName) {
    const IR::PhysicalRegister Register {Output};
    Require(Register.AsRegClass() == IR::RegClass::GPR || Register.AsRegClass() == IR::RegClass::GPRFixed,
            "Wasm64 system-info output {} must be allocated to a GPR", RegisterName);
    return LocalForRegister(Register);
  }

  void EmitU32Argument(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint64_t GuestEntry) {
    EmitValue(Function, IR, Value, GuestEntry);
    Function.I64Const(0xffff'ffff);
    Function.I64And();
  }

  void RequireSystemImport(const WasmSystemImports* SystemImports, const char* Name) {
    Require(SystemImports != nullptr, "Wasm64 {} lowering has no system imports", Name);
  }
} // namespace

void LoweringContext::Op_SystemInfo(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 system-info lowering received null IR op");
  switch (IROp->Op) {
  case IR::IROps::OP_CPUID: {
    RequireSystemImport(SystemImports, "CPUID");
    Require(SystemImports->CPUID.has_value(), "Wasm64 CPUID lowering has no CPUID import");
    const auto* CPUID = IR.GetOp<IR::IROp_CPUID>(CodeNode);
    Require(CPUID != nullptr, "Wasm64 CPUID lowering missing CPUID payload");

    if (PendingCarryInvert) {
      Function.LocalGet(WasmNZCVLocal);
      Function.I32Const(1 << 29);
      Function.I32Xor();
      Function.LocalSet(WasmNZCVLocal);
      PendingCarryInvert = false;
    }
    EmitChargeCurrentBlockBudget(*this);
    if (HasLocalBudget) {
      EmitFlushLocalBudget(Function);
    }
    EmitMaterializeGuestRegisters(Function, UsedRegisters);
    EmitPublishGuestRIP(Function);
    EmitBeginForeignCall(Function);
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RAX])),
            "Wasm64 could not load EAX for CPUID");
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RCX])),
            "Wasm64 could not load ECX for CPUID");
    CallImport(*SystemImports->CPUID);
    Function.LocalSet(WasmSystemVectorLocal);
    EmitFinishPureForeignCall(Function);

    constexpr uint32_t RegIndices[4] {
      FEXCore::X86State::REG_RAX,
      FEXCore::X86State::REG_RBX,
      FEXCore::X86State::REG_RCX,
      FEXCore::X86State::REG_RDX,
    };
    for (uint8_t Lane = 0; Lane < 4; ++Lane) {
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmSystemVectorLocal);
      Require(Function.I32x4ExtractLane(Lane), "Wasm64 could not extract CPUID result lane {}", Lane);
      Function.I64ExtendI32U();
      Require(Function.I64Store(offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]) + RegIndices[Lane] * sizeof(uint64_t)),
              "Wasm64 could not store CPUID result lane {}", Lane);
    }
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load(offsetof(FEXCore::Core::CpuStateFrame, State.rip)), "Wasm64 could not load RIP for CPUID");
    Function.I64Const(static_cast<int64_t>(CPUID->InstSize));
    Function.I64Add();
    Require(Function.I64Store(offsetof(FEXCore::Core::CpuStateFrame, State.rip)), "Wasm64 could not advance RIP after CPUID");
    Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
    Function.Return();
    SawTerminator = true;
    return;
  }
  case IR::IROps::OP_XGETBV: {
    RequireSystemImport(SystemImports, "XGetBV");
    Require(SystemImports->XGetBV.has_value(), "Wasm64 XGetBV lowering has no XGetBV import");
    const auto* XGetBV = IR.GetOp<IR::IROp_XGetBV>(CodeNode);
    Require(XGetBV != nullptr, "Wasm64 XGetBV lowering missing XGetBV payload");

    if (PendingCarryInvert) {
      Function.LocalGet(WasmNZCVLocal);
      Function.I32Const(1 << 29);
      Function.I32Xor();
      Function.LocalSet(WasmNZCVLocal);
      PendingCarryInvert = false;
    }
    if (HasLocalBudget) {
      EmitFlushLocalBudget(Function);
    }
    EmitMaterializeGuestRegisters(Function, UsedRegisters);
    EmitPublishGuestRIP(Function);
    EmitBeginForeignCall(Function);
    Function.LocalGet(WasmStateParameter);
    EmitU32Argument(Function, IR, XGetBV->Function, GuestEntry);
    CallImport(*SystemImports->XGetBV);
    Function.LocalSet(WasmArithmeticResultLocal);
    EmitFinishPureForeignCall(Function);

    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I32WrapI64();
    Function.I64ExtendI32U();
    Function.LocalSet(GPROutputLocal(IR, XGetBV->OutEAX, "EAX"));

    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Const(32);
    Function.I64ShrU();
    Function.I32WrapI64();
    Function.I64ExtendI32U();
    Function.LocalSet(GPROutputLocal(IR, XGetBV->OutEDX, "EDX"));
    return;
  }
  case IR::IROps::OP_CYCLECOUNTER: {
    RequireSystemImport(SystemImports, "cycle counter");
    Require(SystemImports->CycleCounter.has_value(), "Wasm64 cycle-counter lowering has no cycle-counter import");
    Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 cycle-counter IR result must be i64");
    const auto* CycleCounter = IR.GetOp<IR::IROp_CycleCounter>(CodeNode);
    Require(CycleCounter != nullptr, "Wasm64 cycle-counter lowering missing CycleCounter payload");

    if (PendingCarryInvert) {
      Function.LocalGet(WasmNZCVLocal);
      Function.I32Const(1 << 29);
      Function.I32Xor();
      Function.LocalSet(WasmNZCVLocal);
      PendingCarryInvert = false;
    }
    if (HasLocalBudget) {
      EmitFlushLocalBudget(Function);
    }
    EmitMaterializeGuestRegisters(Function, UsedRegisters);
    EmitPublishGuestRIP(Function);
    if (CycleCounter->SelfSynchronizingLoads) {
      // Shared-memory atomics are sequentially consistent, which is stronger
      // than the requested completion of earlier guest loads.
      Function.AtomicFence();
    }
    EmitBeginForeignCall(Function);
    Function.LocalGet(WasmStateParameter);
    CallImport(*SystemImports->CycleCounter);
    Function.LocalSet(WasmArithmeticResultLocal);
    EmitFinishPureForeignCall(Function);

    Function.LocalGet(WasmArithmeticResultLocal);
    Function.LocalSet(GPRNodeOutputLocal(CodeNode, "cycle counter"));
    return;
  }
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
