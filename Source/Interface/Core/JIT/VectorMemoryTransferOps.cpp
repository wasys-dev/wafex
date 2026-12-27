// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>
#include <signal.h>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t VectorDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 vector "
                                                                                                                 "memory-transfer result "
                                                                                                                 "must use an FPR local");
    return LocalForRegister(Destination);
  }

  void RequireGPRAddress(const IR::IRListView& IR, IR::OrderedNodeWrapper Address, const char* Operation) {
    Require(!Address.IsInvalid(), "Wasm64 {} received an invalid memory address", Operation);

    bool IsInlineAddress = false;
    if (!Address.IsImmediate()) {
      const auto* Header = IR.GetOp<IR::IROp_Header>(Address);
      Require(Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit, "Wasm64 {} address must be an i32 or i64 GPR", Operation);
      IsInlineAddress = Header->Op == IR::IROps::OP_INLINECONSTANT || Header->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET;
    }

    if (!IsInlineAddress) {
      const IR::PhysicalRegister Register = Address.IsImmediate() ? IR::PhysicalRegister(Address) : IR::PhysicalRegister(IR.GetNode(Address));
      Require(Register.AsRegClass() == IR::RegClass::GPR || Register.AsRegClass() == IR::RegClass::GPRFixed,
              "Wasm64 {} address must use a GPR local", Operation);
    }
  }

} // namespace

void EmitVectorMemoryTransfer(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 vector memory-transfer received null IR op");
  switch (IROp->Op) {
  case IR::IROps::OP_VLOADNONTEMPORAL: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VLoadNonTemporal>(CodeNode);
    Require(Op != nullptr, "Wasm64 VLoadNonTemporal missing payload");
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 VLoadNonTemporal currently supports only 128-bit vectors");
    RequireGPRAddress(Context.IR, Op->Addr, "VLoadNonTemporal");

    // MOVNTDQA requires its effective address to be 16-byte aligned. Check
    // the runtime address before reading memory or changing the result local;
    // an unaligned address raises #GP(0), reported as SIGSEGV/SI_KERNEL.
    EmitValue(Context.Function, Context.IR, Op->Addr, Context.GuestEntry);
    if (Op->Offset != 0) {
      Context.Function.I64Const(static_cast<int64_t>(Op->Offset));
      Context.Function.I64Add();
    }
    Context.Function.LocalTee(WasmScratchLocal0);
    Context.Function.I32WrapI64();
    Context.Function.I32Const(15);
    Context.Function.I32And();
    Context.Function.If();
#if defined(WAFEX_SNAPSHOT_COMPILER)
    if (Context.EmitColdEdgeFlagReplay) {
      Context.EmitColdEdgeFlagReplay();
    }
#endif
    EmitGuestFaultExit(Context,
                       IR::BreakDefinition {
                         .ErrorRegister = 0,
                         .Signal = SIGSEGV,
                         .TrapNumber = FEXCore::X86State::X86_TRAPNO_GP,
                         .si_code = SI_KERNEL,
                       },
                       true);
    Context.Function.End();

    // Non-temporal is otherwise only a hint here, so the aligned case uses
    // one ordinary 16-byte guest load.
    Context.Function.LocalGet(WasmScratchLocal0);
    EmitGuestMemoryVectorLoad(Context, IROp->Size);
    Context.Function.LocalSet(VectorDestinationLocal(CodeNode));
    return;
  }
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
