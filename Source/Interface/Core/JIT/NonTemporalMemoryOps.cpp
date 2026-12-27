// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>
#include <signal.h>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t NonTemporalDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed,
            "Wasm64 WasmVLoadNonTemporal result must use an FPR local");
    return LocalForRegister(Destination);
  }

  void RequireNonTemporalAddress(const IR::IRListView& IR, IR::OrderedNodeWrapper Address) {
    Require(!Address.IsInvalid(), "Wasm64 WasmVLoadNonTemporal received an invalid memory address");

    bool IsInlineAddress = false;
    if (!Address.IsImmediate()) {
      const auto* Header = IR.GetOp<IR::IROp_Header>(Address);
      Require(Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit,
              "Wasm64 WasmVLoadNonTemporal address must be an i32 or i64 GPR");
      IsInlineAddress = Header->Op == IR::IROps::OP_INLINECONSTANT || Header->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET;
    }

    if (!IsInlineAddress) {
      const IR::PhysicalRegister Register = Address.IsImmediate() ? IR::PhysicalRegister(Address) : IR::PhysicalRegister(IR.GetNode(Address));
      Require(Register.AsRegClass() == IR::RegClass::GPR || Register.AsRegClass() == IR::RegClass::GPRFixed,
              "Wasm64 WasmVLoadNonTemporal address must use a GPR local");
    }
  }
} // namespace

void EmitWasmVLoadNonTemporal(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 WasmVLoadNonTemporal received null IR op");
  const auto* Op = Context.IR.GetOp<IR::IROp_WasmVLoadNonTemporal>(CodeNode);
  Require(Op != nullptr, "Wasm64 WasmVLoadNonTemporal missing payload");
  Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 WasmVLoadNonTemporal supports only 128-bit results");
  RequireNonTemporalAddress(Context.IR, Op->Addr);
  Require(Op->RequiredAlignment == 16 || Op->RequiredAlignment == 32,
          "Wasm64 WasmVLoadNonTemporal has unsupported alignment {}", Op->RequiredAlignment);

  // MOVNTDQA checks the complete instruction's effective address alignment.
  // AVX2's 256-bit form is represented by two 128-bit loads: the first
  // requests 32-byte alignment and the second requests its natural 16 bytes.
  const IR::BreakDefinition FaultDef {
    .ErrorRegister = 0,
    .Signal = SIGSEGV,
    .TrapNumber = FEXCore::X86State::X86_TRAPNO_GP,
    .si_code = SI_KERNEL,
  };

  if (!Op->Addr.IsImmediate() && Context.IR.GetOp<IR::IROp_Header>(Op->Addr)->Op == IR::IROps::OP_INLINECONSTANT) {
    const uint64_t EffectiveAddr = Context.IR.GetOp<IR::IROp_InlineConstant>(Op->Addr)->Constant + static_cast<uint64_t>(Op->Offset);
    if ((EffectiveAddr & (Op->RequiredAlignment - 1)) != 0) {
#if defined(WAFEX_SNAPSHOT_COMPILER)
      if (Context.EmitColdEdgeFlagReplay) {
        Context.EmitColdEdgeFlagReplay();
      }
#endif
      EmitGuestFaultExit(Context, FaultDef, true);
      return;
    }
    Context.Function.I64Const(static_cast<int64_t>(EffectiveAddr));
  } else {
    EmitValue(Context.Function, Context.IR, Op->Addr, Context.GuestEntry);
    if (Op->Offset != 0) {
      Context.Function.I64Const(static_cast<int64_t>(Op->Offset));
      Context.Function.I64Add();
    }
    Context.Function.LocalTee(WasmScratchLocal0);
    Context.Function.I32WrapI64();
    Context.Function.I32Const(static_cast<int32_t>(Op->RequiredAlignment - 1));
    Context.Function.I32And();
    Context.Function.If();
#if defined(WAFEX_SNAPSHOT_COMPILER)
    if (Context.EmitColdEdgeFlagReplay) {
      Context.EmitColdEdgeFlagReplay();
    }
#endif
    EmitGuestFaultExit(Context, FaultDef, true);
    Context.Function.End();

    Context.Function.LocalGet(WasmScratchLocal0);
  }

  EmitGuestMemoryVectorLoad(Context, IR::OpSize::i128Bit);
  Context.Function.LocalSet(NonTemporalDestinationLocal(CodeNode));
}

} // namespace FEXCore::CPU::Wasm64
