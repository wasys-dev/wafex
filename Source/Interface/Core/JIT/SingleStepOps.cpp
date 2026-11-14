// SPDX-License-Identifier: MIT
#include "SingleStepOps.h"

#include "IRCompiler.h"

#include <cstddef>
#include <cstdint>
#include <signal.h>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t TrapFlagOffset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_TF_RAW_LOC]);
}

void EmitSingleStepEntryCheck(LoweringContext& Context) {
  auto& Function = Context.Function;

  // FEX stores x86 TF in a packed byte. Bit 0 is architectural TF and bit 1
  // records whether the one-instruction inhibition has expired. Test the
  // whole byte: bit 1 alone means the preceding instruction cleared TF but
  // still owes its single-step exception.
  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load8U(TrapFlagOffset), "Wasm64 could not load the packed TF state");
  Function.LocalSet(WasmScratchLocal0);

  Function.LocalGet(WasmScratchLocal0);
  Function.I64Eqz();
  Function.If();
  // TF is clear and no delayed exception is pending.
  Function.Else();
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(2);
  Function.I64And();
  Function.I64Eqz();
  Function.If();
  // The current guest instruction is inhibited from raising #DB (for
  // example, after POP SS or immediately after TF is enabled). Re-arm TF for
  // the following instruction and let this one execute.
  Function.LocalGet(WasmStateParameter);
  Function.I64Const(0b11);
  Require(Function.I64Store8(TrapFlagOffset), "Wasm64 could not re-arm the packed TF state");
  Function.Else();
  // The previous guest instruction completed and its trace trap belongs at
  // this entrypoint RIP. Clear the pending bit before delivering the fault so
  // a resumed signal frame cannot report the same #DB again.
  Function.LocalGet(WasmStateParameter);
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(~int64_t {2});
  Function.I64And();
  Require(Function.I64Store8(TrapFlagOffset), "Wasm64 could not clear the pending TF state");
  EmitGuestFaultExit(Context,
                     IR::BreakDefinition {
                       .ErrorRegister = 0,
                       .Signal = SIGTRAP,
                       .TrapNumber = FEXCore::X86State::X86_TRAPNO_DB,
                       .si_code = TRAP_TRACE,
                     },
                     true);
  Function.End();
  Function.End();
}

} // namespace FEXCore::CPU::Wasm64
