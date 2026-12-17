// SPDX-License-Identifier: MIT

#include "IRCompiler.h"
#include "IntegerFloatConversion.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> ZeroVector {};

  bool IsDeadScalarIntegerFloatResult(IR::Ref CodeNode, std::string_view Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }
} // namespace

void EmitScalarIntegerToFloat(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Op == IR::IROps::OP_FLOAT_FROMGPR_S, "Wasm64 scalar integer-to-float lowering received non-Float_FromGPR_S opcode {}",
          IR::GetName(IROp->Op));
  const bool NativeFloat = Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath;
  Require(IROp->Size == IR::OpSize::i64Bit || (NativeFloat && IROp->Size == IR::OpSize::i32Bit),
          "Wasm64 scalar integer-to-float currently supports only f64 destinations (or f32 under NativeFloatMath)");

  const auto* Op = Context.IR.GetOp<IR::IROp_Float_FromGPR_S>(CodeNode);
  Require(Op->SrcElementSize == IR::OpSize::i32Bit || Op->SrcElementSize == IR::OpSize::i64Bit, "Wasm64 scalar integer-to-float supports "
                                                                                                "only signed i32/i64 sources");

  // This x87 reduced-precision path updates only the FPR destination, so a dead
  // result has no observable side effects.
  if (IsDeadScalarIntegerFloatResult(CodeNode, IR::GetName(IROp->Op))) {
    return;
  }

  const IR::PhysicalRegister Destination {CodeNode};
  Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 scalar "
                                                                                                               "integer-to-float result "
                                                                                                               "must use an allocated or "
                                                                                                               "fixed FPR local");
  const uint32_t DestinationLocal = LocalForRegister(Destination);
  auto& Function = Context.Function;

  if (NativeFloat) {
    Function.V128Const(ZeroVector);
    EmitValue(Function, Context.IR, Op->Src, Context.GuestEntry);
    if (Op->SrcElementSize == IR::OpSize::i32Bit) {
      Function.I32WrapI64();
    }
    if (IROp->Size == IR::OpSize::i32Bit) {
      if (Op->SrcElementSize == IR::OpSize::i32Bit) {
        Function.F32ConvertI32S();
      } else {
        Function.F32ConvertI64S();
      }
      Function.I32ReinterpretF32();
      Require(Function.I32x4ReplaceLane(0), "Wasm64 could not encode scalar native i-to-f32 lane-zero insertion");
    } else {
      if (Op->SrcElementSize == IR::OpSize::i32Bit) {
        Function.F64ConvertI32S();
      } else {
        Function.F64ConvertI64S();
      }
      Function.I64ReinterpretF64();
      Require(Function.I64x2ReplaceLane(0), "Wasm64 could not encode scalar native i-to-f64 lane-zero insertion");
    }
    Function.LocalSet(DestinationLocal);
    return;
  }

  // Every signed 32-bit integer is exact in f64 regardless of FCW.RC.
  if (Op->SrcElementSize == IR::OpSize::i32Bit) {
    Function.V128Const(ZeroVector);
    EmitValue(Function, Context.IR, Op->Src, Context.GuestEntry);
    Function.I32WrapI64();
    Function.F64ConvertI32S();
    Function.I64ReinterpretF64();
    Require(Function.I64x2ReplaceLane(0), "Wasm64 could not encode scalar i32-to-f64 lane-zero insertion");
    Function.LocalSet(DestinationLocal);
    return;
  }

  // This is the x87 reduced-precision conversion path, so use architectural
  // FCW.RC rather than the separate SSE execution control.
  constexpr uint32_t FCWOffset = offsetof(FEXCore::Core::CpuStateFrame, State.FCW);
  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load16U(FCWOffset), "Wasm64 could not read x87 FCW for scalar integer-to-float");
  Function.I64Const(10);
  Function.I64ShrU();
  Function.I64Const(3);
  Function.I64And();
  Function.LocalSet(WasmScratchLocal1);

  EmitValue(Function, Context.IR, Op->Src, Context.GuestEntry);
  Function.LocalSet(WasmScratchLocal0);

  // Float_FromGPR_S in this x87 reduced-precision path updates the FPR only.
  // Do not set SSE/MXCSR sticky flags for an x87 conversion.
  EmitSignedI64ToF64Bits(Function, WasmScratchLocal0, WasmScratchLocal1, WasmArithmeticResultLocal, false);

  // IR specifies a scalar FPR with all upper bits zero. Publish only after the
  // source has been captured and conversion has completed, preserving aliases.
  Function.V128Const(ZeroVector);
  Function.LocalGet(WasmArithmeticResultLocal);
  Require(Function.I64x2ReplaceLane(0), "Wasm64 could not encode scalar i64-to-f64 lane-zero insertion");
  Function.LocalSet(DestinationLocal);
}
} // namespace FEXCore::CPU::Wasm64
