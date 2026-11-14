// SPDX-License-Identifier: MIT
#include "SSEExceptionOps.h"

#include "IRCompiler.h"

#include <cstddef>
#include <cstdint>
#include <signal.h>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
  constexpr uint32_t WasmFPControlOffset = offsetof(FEXCore::Core::CpuStateFrame, WasmFPControl);
  constexpr int32_t X86SIMDExceptionTrap = 19;

  void EmitUnmaskedBits(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load MXCSR exception masks");
    Function.I64Const(7);
    Function.I64ShrU();
    Function.I64Const(-1);
    Function.I64Xor();
    Function.I64Const(63);
    Function.I64And();
  }

  void EmitPendingExceptionCode(LoweringContext& Context, uint64_t StatusBits, uint8_t ExceptionCode, bool InvalidateExecutionFPControl) {
    auto& Function = Context.Function;
    EmitUnmaskedBits(Function);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load pending MXCSR status");
    Function.I64And();
    Function.I64Const(static_cast<int64_t>(StatusBits));
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.If();
    if (InvalidateExecutionFPControl) {
      // A #XM can leave the block before a matching PopRoundingMode executes.
      // Force the resumed guest to initialize private RC/DAZ state from its
      // restored MXCSR, which a signal handler may have changed.
      Function.LocalGet(WasmStateParameter);
      Function.I64Const(0);
      Require(Function.I64Store32(WasmFPControlOffset, 2), "Wasm64 could not invalidate private FP control on #XM");
    }
    EmitGuestFaultExit(Context,
                       IR::BreakDefinition {
                         .ErrorRegister = 0,
                         .Signal = SIGFPE,
                         .TrapNumber = X86SIMDExceptionTrap,
                         .si_code = ExceptionCode,
                       },
                       true);
    Function.End();
  }

  void EmitSSEException(LoweringContext& Context, uint32_t ExceptionFlagsLocal, bool InvalidateExecutionFPControl) {
    auto& Function = Context.Function;
    // Only a new unmasked exception triggers #XM. Once triggered, Linux
    // derives si_code from the complete pending status, including old bits.
    Function.LocalGet(ExceptionFlagsLocal);
    EmitUnmaskedBits(Function);
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.If();
    EmitPendingExceptionCode(Context, 1, FPE_FLTINV, InvalidateExecutionFPControl);
    EmitPendingExceptionCode(Context, 4, FPE_FLTDIV, InvalidateExecutionFPControl);
    EmitPendingExceptionCode(Context, 8, FPE_FLTOVF, InvalidateExecutionFPControl);
    EmitPendingExceptionCode(Context, (1U << 1) | (1U << 4), FPE_FLTUND, InvalidateExecutionFPControl);
    EmitPendingExceptionCode(Context, 32, FPE_FLTRES, InvalidateExecutionFPControl);
    Function.End();
  }
} // namespace

void EmitSSEConversionExceptionIf(LoweringContext& Context, uint32_t ExceptionFlagsLocal) {
  EmitSSEException(Context, ExceptionFlagsLocal, true);
}

void EmitSSEConversionStatusAndExceptionIf(LoweringContext& Context, uint32_t ExceptionFlagsLocal) {
  auto& Function = Context.Function;
  // Operand exceptions can coexist across packed lanes. An unmasked IE or DE
  // stops conversion-result exceptions, while retaining both operand flags.
  // Result-exception priority is resolved per lane before these flags merge.
  constexpr uint32_t OperandFlags = (1U << 0) | (1U << 1);
  Function.LocalGet(ExceptionFlagsLocal);
  EmitUnmaskedBits(Function);
  Function.I64And();
  Function.I64Const(OperandFlags);
  Function.I64And();
  Function.I64Eqz();
  Function.I32Eqz();
  Function.If();
  Function.LocalGet(ExceptionFlagsLocal);
  Function.I64Const(OperandFlags);
  Function.I64And();
  Function.LocalSet(ExceptionFlagsLocal);
  Function.End();

  Function.LocalGet(WasmStateParameter);
  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not load conversion MXCSR status");
  Function.LocalGet(ExceptionFlagsLocal);
  Function.I64Or();
  Require(Function.I64Store32(MXCSROffset, 2), "Wasm64 could not store conversion MXCSR status");
  EmitSSEException(Context, ExceptionFlagsLocal, true);
}

void EmitSSEArithmeticExceptionIf(LoweringContext& Context, uint32_t ExceptionFlagsLocal) {
  EmitSSEException(Context, ExceptionFlagsLocal, false);
}
} // namespace FEXCore::CPU::Wasm64
