// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>
#include <signal.h>

namespace FEXCore::CPU::Wasm64 {

void EmitWasmAlignmentCheck(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header*) {
  const auto* Op = Context.IR.GetOp<IR::IROp_WasmCheckAlignment>(CodeNode);
  Require(Op->Alignment != 0 && (Op->Alignment & (Op->Alignment - 1)) == 0,
          "WasmCheckAlignment requires a nonzero power-of-two alignment");

  auto& Function = Context.Function;
  EmitValue(Function, Context.IR, Op->Addr, Context.GuestEntry);
  Function.I64Const(static_cast<int64_t>(Op->Alignment - 1));
  Function.I64And();
  Function.I64Eqz();
  Function.I32Eqz();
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
