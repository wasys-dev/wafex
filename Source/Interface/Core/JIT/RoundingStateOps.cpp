// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "ExecutionFPControl.h"

#include <cstddef>
#include <cstdint>
#include <signal.h>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t FPControlOffset = offsetof(FEXCore::Core::CpuStateFrame, WasmFPControl);
  constexpr uint32_t X86RoundingControlMask = 3;

  bool IsGPR(IR::RegClass Class) {
    return Class == IR::RegClass::GPR || Class == IR::RegClass::GPRFixed;
  }

  void ValidateGPRValue(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Name) {
    Require(!Value.IsInvalid(), "Wasm64 {} rounding-state operand is invalid", Name);
    if (Value.IsImmediate()) {
      Require(IsGPR(IR::PhysicalRegister(Value).AsRegClass()), "Wasm64 {} rounding-state operand is not a GPR", Name);
      return;
    }

    const auto* Header = IR.GetOp<IR::IROp_Header>(Value);
    Require(Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit,
            "Wasm64 {} rounding-state operand must be i32/i64 (got {})", Name, static_cast<uint8_t>(Header->Size));
    if (Header->Op == IR::IROps::OP_INLINECONSTANT || Header->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
      return;
    }

    Require(IsGPR(IR::PhysicalRegister(IR.GetNode(Value)).AsRegClass()), "Wasm64 {} rounding-state operand is not a GPR", Name);
  }

  uint32_t GetRoundingModeDestination(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(!Destination.IsInvalid(), "Wasm64 GetRoundingMode has an invalid destination register");
    Require(IsGPR(Destination.AsRegClass()), "Wasm64 GetRoundingMode result must use a GPR local");
    return LocalForRegister(Destination);
  }

  uint32_t GetPushRoundingModeDestination(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(!Destination.IsInvalid(), "Wasm64 PushRoundingMode has an invalid destination register");
    Require(IsGPR(Destination.AsRegClass()), "Wasm64 PushRoundingMode result must use a GPR local");
    return LocalForRegister(Destination);
  }

  void ValidateI64GPRValue(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Name) {
    ValidateGPRValue(IR, Value, Name);
    if (!Value.IsImmediate()) {
      const auto* Header = IR.GetOp<IR::IROp_Header>(Value);
      Require(Header->Size == IR::OpSize::i64Bit, "Wasm64 {} token must be i64", Name);
    }
  }

  void EmitGetRoundingMode(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    Require(IROp->Size == IR::OpSize::i32Bit, "Wasm64 GetRoundingMode result must be i32");
    EmitGetExecutionFPControl(Context.Function);
    Context.Function.I64Const(FPControlRoundingMask);
    Context.Function.I64And();
    Context.Function.LocalSet(GetRoundingModeDestination(CodeNode));
  }

  void EmitSetRoundingMode(LoweringContext& Context, IR::Ref CodeNode) {
    const auto* Op = Context.IR.GetOp<IR::IROp_SetRoundingMode>(CodeNode);
    ValidateGPRValue(Context.IR, Op->RoundMode, "round mode");
    ValidateGPRValue(Context.IR, Op->MXCSR, "MXCSR");

    // Save both SSA operands before updating the frame. This remains correct
    // when either input is an architectural fixed-register local.
    EmitValue(Context.Function, Context.IR, Op->RoundMode, Context.GuestEntry);
    Context.Function.LocalSet(WasmScratchLocal0);
    EmitValue(Context.Function, Context.IR, Op->MXCSR, Context.GuestEntry);
    Context.Function.LocalSet(WasmScratchLocal1);

    EmitGetExecutionFPControl(Context.Function);
    Context.Function.LocalSet(WasmScratchLocal2);

    // RoundMode updates only the private execution control's low three bits.
    Context.Function.LocalGet(WasmScratchLocal2);
    Context.Function.I64Const(static_cast<int64_t>(~FPControlRoundingMask));
    Context.Function.I64And();
    Context.Function.LocalGet(WasmScratchLocal0);
    Context.Function.I64Const(FPControlRoundingMask);
    Context.Function.I64And();
    Context.Function.I64Or();
    Context.Function.LocalSet(WasmScratchLocal2);

    if (Op->SetDAZ) {
      Context.Function.LocalGet(WasmScratchLocal2);
      Context.Function.I64Const(static_cast<int64_t>(~FPControlDAZ));
      Context.Function.I64And();
      Context.Function.LocalGet(WasmScratchLocal1);
      Context.Function.I64Const(3);
      Context.Function.I64ShrU();
      Context.Function.I64Const(FPControlDAZ);
      Context.Function.I64And();
      Context.Function.I64Or();
      Context.Function.LocalSet(WasmScratchLocal2);
    }

    Context.Function.LocalGet(WasmScratchLocal2);
    Context.Function.I64Const(FPControlValid);
    Context.Function.I64Or();
    Context.Function.LocalSet(WasmScratchLocal2);

    Context.Function.LocalGet(WasmStateParameter);
    Context.Function.LocalGet(WasmScratchLocal2);
    Require(Context.Function.I64Store32(FPControlOffset), "Wasm64 could not update private execution FP control");
  }

  void EmitPushRoundingMode(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    const auto* Op = Context.IR.GetOp<IR::IROp_PushRoundingMode>(CodeNode);
    Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 PushRoundingMode result must be i64");
    Require(Op->RoundMode <= 3, "Wasm64 PushRoundingMode received invalid x86 rounding mode {}", Op->RoundMode);

    // This immediate is the x86 RC selector: nearest, down, up, or truncate.
    // Save the complete private execution word (including validity and DAZ),
    // rather than the architecturally unrelated AArch64 FPCR encoding.
    EmitGetExecutionFPControl(Context.Function);
    Context.Function.LocalSet(WasmScratchLocal2);
    Context.Function.LocalGet(WasmScratchLocal2);
    const uint32_t DestinationLocal = GetPushRoundingModeDestination(CodeNode);
    Context.Function.LocalSet(DestinationLocal);

    Context.Function.LocalGet(WasmScratchLocal2);
    Context.Function.I64Const(static_cast<int64_t>(~X86RoundingControlMask));
    Context.Function.I64And();
    Context.Function.I64Const(Op->RoundMode & X86RoundingControlMask);
    Context.Function.I64Or();
    Context.Function.I64Const(FPControlValid);
    Context.Function.I64Or();
    Context.Function.LocalSet(WasmScratchLocal2);

    Context.Function.LocalGet(WasmStateParameter);
    Context.Function.LocalGet(WasmScratchLocal2);
    Require(Context.Function.I64Store32(FPControlOffset), "Wasm64 could not push private execution FP control");
  }

  void EmitPopRoundingMode(LoweringContext& Context, IR::Ref CodeNode) {
    const auto* Op = Context.IR.GetOp<IR::IROp_PopRoundingMode>(CodeNode);
    ValidateI64GPRValue(Context.IR, Op->FPCR, "PopRoundingMode control");

    // Push returns the full zero-extended WasmFPControl word. Restore it
    // exactly; MXCSR's sticky flags/masks and x87 FCW are separate guest state.
    EmitValue(Context.Function, Context.IR, Op->FPCR, Context.GuestEntry);
    Context.Function.LocalSet(WasmScratchLocal0);
    Context.Function.LocalGet(WasmScratchLocal0);
    Context.Function.I64Const(UINT64_C(0xffffffff));
    Context.Function.I64And();
    Context.Function.LocalSet(WasmScratchLocal2);

    Context.Function.LocalGet(WasmStateParameter);
    Context.Function.LocalGet(WasmScratchLocal2);
    Require(Context.Function.I64Store32(FPControlOffset), "Wasm64 could not pop private execution FP control");
  }

  void EmitCheckMXCSR(LoweringContext& Context, IR::Ref CodeNode) {
    const auto* Op = Context.IR.GetOp<IR::IROp_WasmCheckMXCSR>(CodeNode);
    ValidateGPRValue(Context.IR, Op->Value, "MXCSR input");
    if (!Op->Value.IsImmediate()) {
      const auto* Header = Context.IR.GetOp<IR::IROp_Header>(Op->Value);
      Require(Header->Size == IR::OpSize::i32Bit, "WasmCheckMXCSR input must be the 32-bit LDMXCSR operand");
    }

    auto& Function = Context.Function;
    EmitValue(Function, Context.IR, Op->Value, Context.GuestEntry);
    Function.I64Const(0xFFFF0000);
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
} // namespace

void EmitRoundingState(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_GETROUNDINGMODE: EmitGetRoundingMode(Context, CodeNode, IROp); return;
  case IR::IROps::OP_SETROUNDINGMODE: EmitSetRoundingMode(Context, CodeNode); return;
  case IR::IROps::OP_PUSHROUNDINGMODE: EmitPushRoundingMode(Context, CodeNode, IROp); return;
  case IR::IROps::OP_POPROUNDINGMODE: EmitPopRoundingMode(Context, CodeNode); return;
  case IR::IROps::OP_WASMCHECKMXCSR: EmitCheckMXCSR(Context, CodeNode); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
