// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>
#include <signal.h>

namespace FEXCore::CPU::Wasm64 {

void EmitWasmAlignmentCheck(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header*) {
  const auto* Op = Context.IR.GetOp<IR::IROp_WasmCheckAlignment>(CodeNode);
  Require(Op->Alignment != 0 && (Op->Alignment & (Op->Alignment - 1)) == 0,
          "WasmCheckAlignment requires a nonzero power-of-two alignment");

  if (Op->Alignment == 1) {
    return;
  }

  const uint64_t Mask = static_cast<uint64_t>(Op->Alignment) - 1;
  EmitValue(Context.Function, Context.IR, Op->Addr, Context.GuestEntry);
  Context.Function.I64Const(static_cast<int64_t>(Mask));
  Context.Function.I64And();
  if (Mask <= UINT32_MAX) {
    Context.Function.I32WrapI64();
  } else {
    Context.Function.I64Eqz();
    Context.Function.I32Eqz();
  }
  Context.Function.If();
  EmitGuestFaultExit(Context,
                     IR::BreakDefinition {
                       .ErrorRegister = 0,
                       .Signal = SIGSEGV,
                       .TrapNumber = FEXCore::X86State::X86_TRAPNO_GP,
                       .si_code = SI_KERNEL,
                     },
                     true);
  Context.Function.End();
}

} // namespace FEXCore::CPU::Wasm64
