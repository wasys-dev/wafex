// SPDX-License-Identifier: MIT
#include "SSEExceptionOps.h"

#include "IRCompiler.h"
#if defined(WAFEX_SNAPSHOT_COMPILER)
#include "Snapshot.h"
#include "Runtime/SnapshotFrame.h"
#endif

#include <bit>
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
    // H3-w306: Hint fallback #XM trap check as cold.
    Function.IfUnlikely();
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

  void EmitSSEFaultExitTail(LoweringContext& Context, bool InvalidateExecutionFPControl) {
    auto& Function = Context.Function;
    if (InvalidateExecutionFPControl) {
      Function.LocalGet(WasmStateParameter);
      Function.I64Const(0);
      Require(Function.I64Store32(WasmFPControlOffset, 2), "Wasm64 could not invalidate private FP control on #XM");
    }
#if defined(WAFEX_SNAPSHOT_COMPILER)
    if (memory_snapshot() && Context.ExactInsnBudgetMode) {
      Function.LocalGet(WasmStateParameter);
      Function.I32Const(static_cast<int32_t>(Context.CurrentBlockCompletedInsns));
      Require(Function.I32Store(SnapshotCompleted, 2), "Wasm64 could not store #XM SnapshotCompleted");
      if (Context.PendingGuestRIP) {
        Function.I64ConstPcRel(Context.CurrentGuestRIP, Context.GuestEntry);
        Function.LocalSet(WasmActiveGuestRIPLocal);
      }
    }
#endif
    if (Context.PendingCarryInvert) {
      // Normalize lazy CF on EVERY returning #XM exit (snapshot or non-snapshot,
      // ExactInsnBudgetMode or not) without mutating the continuing hot path.
      // SharedColdExit landing pad (IRCompiler.cpp:19769) does not XOR PendingCarryInvert.
      Function.LocalGet(WasmNZCVLocal);
      Function.I32Const(1 << 29);
      Function.I32Xor();
      Function.LocalSet(WasmNZCVLocal);
    }
    if (TryEmitSharedColdExit(Context, WasmExitReason::GuestFault)) {
      return;
    }
    if (Context.HasDeferredSyscallR11) {
      EmitFlushDeferredSyscallR11(Function, Context.FastMem);
    }
    if (Context.HasLocalBudget) {
      EmitFlushLocalBudget(Function);
    }
    EmitMaterializeGuestRegisters(Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Function);
    Function.I64Const(static_cast<int64_t>(WasmExitReason::GuestFault));
    Function.Return();
  }

  void EmitSSEException(LoweringContext& Context, uint32_t ExceptionFlagsLocal, bool InvalidateExecutionFPControl) {
    auto& Function = Context.Function;
    if (Context.FastMem != nullptr) {
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(ExceptionFlagsLocal);
      Context.FastMem->EmitCall(Function, WasmFastMemKind::SSEExceptionCheck, 0u);
      Function.IfUnlikely();
      EmitSSEFaultExitTail(Context, InvalidateExecutionFPControl);
      Function.End();
      return;
    }
    // Only a new unmasked exception triggers #XM. Once triggered, Linux
    // derives si_code from the complete pending status, including old bits.
    Function.LocalGet(ExceptionFlagsLocal);
    EmitUnmaskedBits(Function);
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.IfUnlikely();
    EmitPendingExceptionCode(Context, 1, FPE_FLTINV, InvalidateExecutionFPControl);
    EmitPendingExceptionCode(Context, 4, FPE_FLTDIV, InvalidateExecutionFPControl);
    EmitPendingExceptionCode(Context, 8, FPE_FLTOVF, InvalidateExecutionFPControl);
    EmitPendingExceptionCode(Context, (1U << 1) | (1U << 4), FPE_FLTUND, InvalidateExecutionFPControl);
    EmitPendingExceptionCode(Context, 32, FPE_FLTRES, InvalidateExecutionFPControl);
    Function.End();
  }
} // namespace

void EmitSSEStoredFaultExitIf(LoweringContext& Context) {
  auto& Function = Context.Function;
  // H3-w305: Match GuestMemoryOps.cpp:586-590 (read FaultToTopAndGeneratedException
  // byte directly with IfUnlikely cold-path hint instead of i64.load; i64.eqz; i32.eqz).
  // Saves 2 Wasm ops / 2 B at every VectorFloat*Slow call site (39x = -78 B / -78 ops in embree_6d0924).
  constexpr uint32_t FaultFlagOffset = offsetof(FEXCore::Core::CpuStateFrame, SynchronousFaultData) +
                                       offsetof(FEXCore::Core::CpuStateFrame::SynchronousFaultDataStruct, FaultToTopAndGeneratedException);
  Function.LocalGet(WasmStateParameter);
  Require(Function.I32Load8U(FaultFlagOffset), "Wasm64 could not check stored SSE fault flag");
  Function.IfUnlikely();
  EmitSSEFaultExitTail(Context, false);
  Function.End();
}

__attribute__((minsize)) void EmitSSECheckAndStoreFault(CodeEmitter::FunctionEmitter& Fn, uint32_t State, uint32_t FlagsLocal,
                               uint32_t MxcsrTmp, uint32_t UnmaskedTmp, uint32_t PendingTmp,
                               uint32_t FaultRecTmp, bool InvalidateFPControl) {
  constexpr uint32_t FaultOffset = offsetof(FEXCore::Core::CpuStateFrame, SynchronousFaultData);
  constexpr uint32_t FaultAddrOffset = FaultOffset + offsetof(FEXCore::Core::CpuStateFrame::SynchronousFaultDataStruct, FaultAddress);
  auto MakeRec = [](uint8_t SiCode) constexpr noexcept -> uint64_t {
    return uint64_t {1} | (uint64_t {SIGFPE} << 8) | (uint64_t {X86SIMDExceptionTrap} << 16) | (uint64_t {SiCode} << 24);
  };
  Fn.LocalGet(State);
  Require(Fn.I32Load(MXCSROffset, 2), "Wasm64 SSE fault helper could not load MXCSR");
  Fn.LocalTee(MxcsrTmp);
  Fn.I32Const(7);
  Fn.I32ShrU();
  Fn.I32Const(-1);
  Fn.I32Xor();
  Fn.I32Const(63);
  Fn.I32And();
  Fn.LocalTee(UnmaskedTmp);
  Fn.LocalGet(FlagsLocal);
  Fn.I32WrapI64();
  Fn.I32And();
  Fn.If();
  Fn.LocalGet(UnmaskedTmp);
  Fn.LocalGet(MxcsrTmp);
  Fn.I32And();
  Fn.LocalSet(PendingTmp);
  Fn.I64Const(0);
  Fn.LocalSet(FaultRecTmp);
  auto EmitSelect = [&](uint32_t Mask, uint8_t SiCode) {
    Fn.LocalGet(PendingTmp);
    Fn.I32Const(static_cast<int32_t>(Mask));
    Fn.I32And();
    Fn.If();
    Fn.I64Const(std::bit_cast<int64_t>(MakeRec(SiCode)));
    Fn.LocalSet(FaultRecTmp);
    Fn.Else();
  };
  EmitSelect(1U, FPE_FLTINV);
  EmitSelect(4U, FPE_FLTDIV);
  EmitSelect(8U, FPE_FLTOVF);
  EmitSelect((1U << 1) | (1U << 4), FPE_FLTUND);
  Fn.LocalGet(PendingTmp);
  Fn.I32Const(32);
  Fn.I32And();
  Fn.If();
  Fn.I64Const(std::bit_cast<int64_t>(MakeRec(FPE_FLTRES)));
  Fn.LocalSet(FaultRecTmp);
  Fn.End();
  Fn.End();
  Fn.End();
  Fn.End();
  Fn.End();
  Fn.LocalGet(FaultRecTmp);
  Fn.I64Eqz();
  Fn.I32Eqz();
  Fn.If();
  if (InvalidateFPControl) {
    Fn.LocalGet(State);
    Fn.I32Const(0);
    Require(Fn.I32Store(WasmFPControlOffset, 2), "Wasm64 SSE fault helper could not clear WasmFPControl");
  }
  Fn.LocalGet(State);
  Fn.LocalGet(FaultRecTmp);
  Require(Fn.I64Store(FaultOffset, 3), "Wasm64 SSE fault helper could not store SynchronousFaultData");
  Fn.LocalGet(State);
  Fn.I64Const(0);
  Require(Fn.I64Store(FaultAddrOffset, 3), "Wasm64 SSE fault helper could not store FaultAddress");
  Fn.End();
  Fn.End();
}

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
