// SPDX-License-Identifier: MIT

#include "IRCompiler.h"

#include <cstddef>

namespace FEXCore::CPU::Wasm64 {
namespace {

  uint32_t StringOutputLocal(const IR::IRListView& IR, IR::OrderedNodeWrapper Output, const char* Description) {
    Require(!Output.IsInvalid(), "Wasm64 string memory has an invalid {} output", Description);
    const IR::PhysicalRegister Register = Output.IsImmediate() ? IR::PhysicalRegister(Output) : IR::PhysicalRegister(IR.GetNode(Output));
    Require(Register.AsRegClass() == IR::RegClass::GPR || Register.AsRegClass() == IR::RegClass::GPRFixed,
            "Wasm64 string memory {} output is not a GPR", Description);
    return LocalForRegister(Register);
  }

  void EmitStringStride(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Direction,
                        uint32_t ElementSize, uint64_t GuestEntry, uint32_t DestinationLocal) {
    Function.I64Const(ElementSize);
    Function.I64Const(-static_cast<int64_t>(ElementSize));
    EmitValue(Function, IR, Direction, GuestEntry);
    Function.I64Const(0);
    Function.I64GtS();
    Function.Select();
    Function.LocalSet(DestinationLocal);
  }

  void EmitLoopBodyStart(CodeEmitter::FunctionEmitter& Function, uint32_t CountLocal) {
    Function.Loop();
    Function.LocalGet(CountLocal);
    Function.I64Eqz();
    Function.I32Eqz();
    Function.If();
  }

  void EmitLoopBodyEnd(CodeEmitter::FunctionEmitter& Function, uint32_t CountLocal) {
    Function.LocalGet(CountLocal);
    Function.I64Const(1);
    Function.I64Sub();
    Function.LocalSet(CountLocal);
    Require(Function.Br(1), "Wasm64 could not encode a string memory loop branch");
    Function.End();
    Function.End();
  }

  template<bool HasPrefix>
  void EmitRepStosFaultState(CodeEmitter::FunctionEmitter& Function) {
    // The loop advances these locals only after a successful store. Keep
    // the faulting element pending when execution resumes at REP STOS.
    constexpr uint32_t CountOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RCX]);
    constexpr uint32_t DestinationOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RDI]);
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal1);
    Require(Function.I64Store(CountOffset), "Wasm64 could not store the remaining REP STOS count");

    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal0);
    if constexpr (HasPrefix) {
      Function.LocalGet(WasmMemoryResultLocal);
      Function.I64Sub();
    }
    Require(Function.I64Store(DestinationOffset), "Wasm64 could not store the faulting REP STOS destination");
  }

} // namespace

void LoweringContext::Op_StringMemory(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_MEMSET: {
    const auto* Set = IR.GetOp<IR::IROp_MemSet>(CodeNode);
    const uint32_t ElementSize = ScalarSize(Set->Size);
    const uint32_t ResultLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));

    // Keep the advancing (possibly prefixed) pointer, remaining element count,
    // fill value and signed stride in the four non-control-flow scratch locals.
    EmitValue(Function, IR, Set->Addr, GuestEntry);
    Function.LocalSet(WasmScratchLocal0);
    const bool HasPrefix = !Set->Prefix.IsInvalid();
    if (HasPrefix) {
      // Scalar stores preserve this temporary, so both exits can recover the
      // original destination offset without consulting the segment again.
      Function.LocalGet(WasmScratchLocal0);
      EmitValue(Function, IR, Set->Prefix, GuestEntry);
      Function.LocalTee(WasmMemoryResultLocal);
      Function.I64Add();
      Function.LocalSet(WasmScratchLocal0);
    }
    EmitValue(Function, IR, Set->Length, GuestEntry);
    Function.LocalSet(WasmScratchLocal1);
    EmitValue(Function, IR, Set->Value, GuestEntry);
    Function.LocalSet(WasmScratchLocal2);
    EmitStringStride(Function, IR, Set->Direction, ElementSize, GuestEntry, WasmArithmeticResultLocal);

    EmitLoopBodyStart(Function, WasmScratchLocal1);
    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal2);
    EmitGuestMemoryStore(*this, Set->Size, HasPrefix ? EmitRepStosFaultState<true> : EmitRepStosFaultState<false>);

    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Add();
    Function.LocalSet(WasmScratchLocal0);
    EmitLoopBodyEnd(Function, WasmScratchLocal1);

    // The IR result excludes Prefix, even though stores use Addr + Prefix.
    Function.LocalGet(WasmScratchLocal0);
    if (HasPrefix) {
      Function.LocalGet(WasmMemoryResultLocal);
      Function.I64Sub();
    }
    Function.LocalSet(ResultLocal);
    return;
  }
  case IR::IROps::OP_MEMCPY: {
    const auto* Copy = IR.GetOp<IR::IROp_MemCpy>(CodeNode);
    (void)ScalarSize(Copy->Size);
    const uint32_t DstOutputLocal = StringOutputLocal(IR, Copy->OutDstAddress, "memcpy destination address");
    const uint32_t SrcOutputLocal = StringOutputLocal(IR, Copy->OutSrcAddress, "memcpy source address");
    Require(DstOutputLocal != SrcOutputLocal, "Wasm64 memcpy destination and source outputs alias");

    EmitValue(Function, IR, Copy->Dest, GuestEntry);
    Function.LocalSet(WasmScratchLocal0);
    EmitValue(Function, IR, Copy->Src, GuestEntry);
    Function.LocalSet(WasmScratchLocal1);
    EmitValue(Function, IR, Copy->Length, GuestEntry);
    Function.LocalSet(WasmScratchLocal2);
    EmitStringStride(Function, IR, Copy->Direction, ScalarSize(Copy->Size), GuestEntry, WasmArithmeticResultLocal);

    EmitLoopBodyStart(Function, WasmScratchLocal2);
    Function.LocalGet(WasmScratchLocal1);
    EmitGuestMemoryLoad(*this, Copy->Size);
    Function.LocalSet(WasmMemoryResultLocal);
    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmMemoryResultLocal);
    EmitGuestMemoryStore(*this, Copy->Size);

    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Add();
    Function.LocalSet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal1);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Add();
    Function.LocalSet(WasmScratchLocal1);
    EmitLoopBodyEnd(Function, WasmScratchLocal2);

    Function.LocalGet(WasmScratchLocal0);
    Function.LocalSet(DstOutputLocal);
    Function.LocalGet(WasmScratchLocal1);
    Function.LocalSet(SrcOutputLocal);
    return;
  }
  default: EmitUnsupported(IROp); return;
  }
}

} // namespace FEXCore::CPU::Wasm64
