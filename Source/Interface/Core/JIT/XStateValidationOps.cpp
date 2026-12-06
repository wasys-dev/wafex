// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <bit>
#include <cstdint>
#include <signal.h>

namespace FEXCore::CPU::Wasm64 {
namespace {
  bool IsGPR(IR::RegClass Class) {
    return Class == IR::RegClass::GPR || Class == IR::RegClass::GPRFixed;
  }

  void ValidateI64GPRValue(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Name) {
    Require(!Value.IsInvalid(), "Wasm64 XRSTOR {} operand is invalid", Name);
    if (Value.IsImmediate()) {
      Require(IsGPR(IR::PhysicalRegister(Value).AsRegClass()), "Wasm64 XRSTOR {} operand is not a GPR", Name);
      return;
    }

    const auto* Header = IR.GetOp<IR::IROp_Header>(Value);
    Require(Header->Size == IR::OpSize::i64Bit, "Wasm64 XRSTOR {} operand must be i64", Name);
    if (Header->Op == IR::IROps::OP_INLINECONSTANT || Header->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
      return;
    }

    Require(IsGPR(IR::PhysicalRegister(IR.GetNode(Value)).AsRegClass()), "Wasm64 XRSTOR {} operand is not a GPR", Name);
  }
} // namespace

void EmitXStateValidation(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header*) {
  const auto* Op = Context.IR.GetOp<IR::IROp_WasmCheckXState>(CodeNode);
  Require(Op != nullptr, "Wasm64 XRSTOR validation missing WasmCheckXState payload");
  Require(Op->EnabledMask == 3 || Op->EnabledMask == 7, "Wasm64 XRSTOR enabled feature mask must be x87/SSE or x87/SSE/AVX");
  ValidateI64GPRValue(Context.IR, Op->HeaderBits, "XSTATE_BV");
  ValidateI64GPRValue(Context.IR, Op->CompBits, "XCOMP_BV");
  ValidateI64GPRValue(Context.IR, Op->ReservedBits, "reserved header");

  auto& Function = Context.Function;

  // Reject XSTATE_BV features outside the guest-supported mask, any compacted
  // format, or any nonzero reserved header word.
  EmitValue(Function, Context.IR, Op->HeaderBits, Context.GuestEntry);
  const uint64_t UnsupportedMask = ~static_cast<uint64_t>(Op->EnabledMask);
  Function.I64Const(std::bit_cast<int64_t>(UnsupportedMask));
  Function.I64And();
  Function.I64Eqz();
  Function.I32Eqz();

  EmitValue(Function, Context.IR, Op->CompBits, Context.GuestEntry);
  Function.I64Eqz();
  Function.I32Eqz();
  Function.I32Or();

  EmitValue(Function, Context.IR, Op->ReservedBits, Context.GuestEntry);
  Function.I64Eqz();
  Function.I32Eqz();
  Function.I32Or();

  Function.If();
  EmitGuestFaultExit(Context,
                     IR::BreakDefinition {
                       .ErrorRegister = 0,
                       .Signal = SIGSEGV,
                       .TrapNumber = FEXCore::X86State::X86_TRAPNO_GP,
                       .si_code = SI_KERNEL,
                     },
                     true);
  Function.End();
}

} // namespace FEXCore::CPU::Wasm64
