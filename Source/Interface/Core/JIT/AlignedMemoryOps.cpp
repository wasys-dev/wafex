// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>
#include <signal.h>

namespace FEXCore::CPU::Wasm64 {

void EmitWasmAlignmentCheck(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header*) {
  const auto* Op = Context.IR.GetOp<IR::IROp_WasmCheckAlignment>(CodeNode);
  Require(!Op->Addr.IsInvalid(), "WasmCheckAlignment received an invalid address operand");
  Require(Op->Alignment != 0 && (Op->Alignment & (Op->Alignment - 1)) == 0,
          "WasmCheckAlignment requires a nonzero power-of-two alignment");

  if (Op->Alignment == 1) {
    return;
  }

  const uint64_t Mask = static_cast<uint64_t>(Op->Alignment) - 1;
  const IR::BreakDefinition FaultDef {
    .ErrorRegister = 0,
    .Signal = SIGSEGV,
    .TrapNumber = FEXCore::X86State::X86_TRAPNO_GP,
    .si_code = SI_KERNEL,
  };

  if (!Op->Addr.IsImmediate() && Context.IR.GetOp<IR::IROp_Header>(Op->Addr)->Op == IR::IROps::OP_INLINECONSTANT) {
    const uint64_t Constant = Context.IR.GetOp<IR::IROp_InlineConstant>(Op->Addr)->Constant;
    if ((Constant & Mask) == 0) {
      return;
    }
#if defined(WAFEX_SNAPSHOT_COMPILER)
    if (Context.EmitColdEdgeFlagReplay) {
      Context.EmitColdEdgeFlagReplay();
    }
#endif
    EmitGuestFaultExit(Context, FaultDef, true);
    return;
  }

  EmitValue(Context.Function, Context.IR, Op->Addr, Context.GuestEntry);
  if (Mask <= UINT32_MAX) {
    Context.Function.I32WrapI64();
    Context.Function.I32Const(static_cast<int32_t>(Mask));
    Context.Function.I32And();
  } else {
    Context.Function.I64Const(static_cast<int64_t>(Mask));
    Context.Function.I64And();
    Context.Function.I64Eqz();
    Context.Function.I32Eqz();
  }
  Context.Function.If();
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (Context.EmitColdEdgeFlagReplay) {
    Context.EmitColdEdgeFlagReplay();
  }
#endif
  EmitGuestFaultExit(Context, FaultDef, true);
  Context.Function.End();
}

} // namespace FEXCore::CPU::Wasm64
