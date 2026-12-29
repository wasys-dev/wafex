// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#if defined(WAFEX_SNAPSHOT_COMPILER)
#include "Snapshot.h"
#include "Runtime/SnapshotFrame.h"
#endif

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <signal.h>

namespace FEXCore::CPU::Wasm64 {

void EmitGuestFaultExit(LoweringContext& Context, IR::BreakDefinition Fault, bool SetInstructionRIP,
                        IR::OrderedNodeWrapper FaultAddress) {
  auto& Function = Context.Function;

  const bool IsInstructionFetchFault =
    Fault.TrapNumber == FEXCore::X86State::X86_TRAPNO_PF && (Fault.ErrorRegister & FEXCore::X86State::X86_PF_INSTR) != 0;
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

  Function.LocalGet(WasmStateParameter);
  if (!FaultAddress.IsInvalid()) {
    EmitValue(Function, Context.IR, FaultAddress, Context.GuestEntry);
  } else {
    Function.I64Const(0);
  }
  Require(Function.I64Store(offsetof(FEXCore::Core::CpuStateFrame, SynchronousFaultData) +
                              offsetof(FEXCore::Core::CpuStateFrame::SynchronousFaultDataStruct, FaultAddress),
                            3),
          "Wasm64 could not store synchronous guest fault address");

  // Only the fault payload depends on this side exit. The shared epilogue
  // spills dirty registers and publishes the current instruction's RIP.
  // Breaks which preserve a previously selected RIP must stay local.
  const bool PublishRIP = SetInstructionRIP || IsInstructionFetchFault;
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (memory_snapshot() && Context.ExactInsnBudgetMode) {
    // H1-w256: Match EmitSnapshotLocation() in ExactInsnBudgetMode so mid-multiblock
    // GuestFault (e.g. misaligned movaps/movdqa/vmovdqa) reports exact BB-local
    // completed prefix alongside exact prior-BB budget in consumed.
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(Context.CurrentBlockCompletedInsns));
    Require(Function.I32Store(SnapshotCompleted, 2), "Wasm64 could not store GuestFault SnapshotCompleted");
    if (PublishRIP && Context.PendingGuestRIP && !IsInstructionFetchFault) {
      Function.I64ConstPcRel(Context.CurrentGuestRIP, Context.GuestEntry);
      Function.LocalSet(WasmActiveGuestRIPLocal);
    }
  }
#endif
  if (Context.PendingCarryInvert) {
    // Normalize lazy CF on EVERY returning GuestFault edge (snapshot or non-snapshot,
    // ExactInsnBudgetMode or not) without mutating the continuing hot path.
    // SharedColdExit landing pad (IRCompiler.cpp:19769) does not XOR PendingCarryInvert.
    Function.LocalGet(WasmNZCVLocal);
    Function.I32Const(1 << 29);
    Function.I32Xor();
    Function.LocalSet(WasmNZCVLocal);
  }
  if (PublishRIP && TryEmitSharedColdExit(Context, WasmExitReason::GuestFault)) {
    return;
  }
  if (Context.HasDeferredSyscallR11) {
    EmitFlushDeferredSyscallR11(Function, Context.FastMem);
  }
  if (Context.HasLocalBudget) {
    EmitFlushLocalBudget(Function);
  }
  EmitMaterializeGuestRegisters(Function, Context.UsedRegisters);
  if (PublishRIP) {
    EmitPublishGuestRIP(Function);
  }
  Function.I64Const(static_cast<int64_t>(WasmExitReason::GuestFault));
  Function.Return();
}

void EmitX87PendingInvalidCheck(LoweringContext& Context, IR::Ref CodeNode) {
  const auto* Check = Context.IR.GetOp<IR::IROp_WasmCheckX87PendingInvalid>(CodeNode);
  Require(Check != nullptr, "Wasm64 x87 pending-invalid check missing payload");
  auto& Function = Context.Function;

  // Combine IE from the IR operand with DE..PE from CpuStateFrame so FWAIT
  // catches pending exceptions from instructions that do not set ES/B eagerly.
  EmitValue(Function, Context.IR, Check->Invalid, Context.GuestEntry);
  Function.I64Const(1);
  Function.I64And();
  for (unsigned Bit = 1; Bit < 6; ++Bit) {
    Function.LocalGet(WasmStateParameter);
    const auto Offset = offsetof(FEXCore::Core::CpuStateFrame, State.flags) + FEXCore::X86State::X87FLAG_IE_LOC + Bit;
    Require(Function.I64Load8U(Offset), "Wasm64 could not read x87 exception flag");
    Function.I64Const(1);
    Function.I64And();
    Function.I64Const(Bit);
    Function.I64Shl();
    Function.I64Or();
  }

  EmitValue(Function, Context.IR, Check->ControlWord, Context.GuestEntry);
  Function.I64Const(-1);
  Function.I64Xor();
  Function.I64And();
  Function.I64Const(0x3f);
  Function.I64And();
  Function.LocalTee(WasmScratchLocal0);
  Function.I64Const(0);
  Function.I64Ne();
  Function.If();

  // Architectural FSW.ES and FSW.B must be set before materializing the fault frame.
  for (unsigned Flag : {FEXCore::X86State::X87FLAG_ES_LOC, FEXCore::X86State::X87FLAG_B_LOC}) {
    Function.LocalGet(WasmStateParameter);
    Function.I64Const(1);
    Require(Function.I64Store8(offsetof(FEXCore::Core::CpuStateFrame, State.flags) + Flag),
            "Wasm64 could not record x87 exception summary");
  }

  struct PriorityCode {
    uint64_t Mask;
    uint8_t Code;
  };
  constexpr std::array<PriorityCode, 5> Priority {{
    {0x01, FPE_FLTINV},
    {0x04, FPE_FLTDIV},
    {0x08, FPE_FLTOVF},
    {0x12, FPE_FLTUND},
    {0x20, FPE_FLTRES},
  }};
  for (const auto& Entry : Priority) {
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(Entry.Mask);
    Function.I64And();
    Function.I64Const(0);
    Function.I64Ne();
    Function.If();
    EmitGuestFaultExit(Context,
                       IR::BreakDefinition {
                         .ErrorRegister = 0,
                         .Signal = SIGFPE,
                         .TrapNumber = FEXCore::X86State::X86_TRAPNO_MF,
                         .si_code = Entry.Code,
                       },
                       true);
    Function.End();
  }

  Function.End();
}

} // namespace FEXCore::CPU::Wasm64
