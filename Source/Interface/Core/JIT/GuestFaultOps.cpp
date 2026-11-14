// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <bit>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {

void EmitGuestFaultExit(LoweringContext& Context, IR::BreakDefinition Fault, bool SetInstructionRIP) {
  auto& Function = Context.Function;
  EmitMaterializeGuestRegisters(Function);

  const bool IsInstructionFetchFault =
    Fault.TrapNumber == FEXCore::X86State::X86_TRAPNO_PF && (Fault.ErrorRegister & FEXCore::X86State::X86_PF_INSTR) != 0;
  if (SetInstructionRIP || IsInstructionFetchFault) {
    EmitPublishGuestRIP(Function);
  }
  if (IsInstructionFetchFault) {
    // NoExec's instruction address is the faulting RIP, but a fetch can fail
    // after reading bytes from that instruction. Preserve the first unreadable
    // byte as CR2/si_addr when the decoder recorded one.
    Function.LocalGet(WasmStateParameter);
    if (Fault.HasFaultAddress) {
      Function.I64Const(std::bit_cast<int64_t>(Fault.FaultAddress));
    } else {
      Function.LocalGet(WasmActiveGuestRIPLocal);
    }
    Require(Function.I64Store(offsetof(FEXCore::Core::CpuStateFrame, WasmMemoryFaultAddress), 3), "Wasm64 could not record the "
                                                                                                  "instruction-fetch page-fault address");
  }

  // SynchronousFaultData is an eight-byte little-endian ABI record. Pack all
  // fields explicitly so the two trailing padding bytes are always zero.
  const uint64_t FaultRecord = uint64_t {1} | (uint64_t {Fault.Signal} << 8) | (uint64_t {Fault.TrapNumber} << 16) |
                               (uint64_t {Fault.si_code} << 24) | (uint64_t {Fault.ErrorRegister} << 32);
  Function.LocalGet(WasmStateParameter);
  Function.I64Const(std::bit_cast<int64_t>(FaultRecord));
  Require(Function.I64Store(offsetof(FEXCore::Core::CpuStateFrame, SynchronousFaultData), 3), "Wasm64 could not store synchronous guest "
                                                                                              "fault metadata");

  Function.I64Const(static_cast<int64_t>(WasmExitReason::GuestFault));
  Function.Return();
}

} // namespace FEXCore::CPU::Wasm64
