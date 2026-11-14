// SPDX-License-Identifier: MIT

#include "IRCompiler.h"
#include "IntegerFloatConversion.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
void EmitScalarIntegerToFloat(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Op == IR::IROps::OP_FLOAT_FROMGPR_S, "Wasm64 scalar integer-to-float lowering received non-Float_FromGPR_S opcode {}",
          IR::GetName(IROp->Op));
  Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 scalar integer-to-float currently supports only f64 destinations");

  const auto* Op = Context.IR.GetOp<IR::IROp_Float_FromGPR_S>(CodeNode);
  Require(Op->SrcElementSize == IR::OpSize::i32Bit || Op->SrcElementSize == IR::OpSize::i64Bit, "Wasm64 scalar integer-to-float supports "
                                                                                                "only signed i32/i64 sources");

  const IR::PhysicalRegister Destination {CodeNode};
  Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 scalar "
                                                                                                               "integer-to-float result "
                                                                                                               "must use an allocated or "
                                                                                                               "fixed FPR local");
  const uint32_t DestinationLocal = LocalForRegister(Destination);
  auto& Function = Context.Function;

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
  if (Op->SrcElementSize == IR::OpSize::i32Bit) {
    Function.I32WrapI64();
    Function.I64ExtendI32S();
  }
  Function.LocalSet(WasmScratchLocal0);

  // Float_FromGPR_S in this x87 reduced-precision path updates the FPR only.
  // Do not set SSE/MXCSR sticky flags for an x87 conversion.
  EmitSignedI64ToF64Bits(Function, WasmScratchLocal0, WasmScratchLocal1, WasmArithmeticResultLocal, false);

  // IR specifies a scalar FPR with all upper bits zero. Publish only after the
  // source has been captured and conversion has completed, preserving aliases.
  Function.V128Const(std::array<uint8_t, 16> {});
  Function.LocalGet(WasmArithmeticResultLocal);
  Require(Function.I64x2ReplaceLane(0), "Wasm64 could not encode scalar i64-to-f64 lane-zero insertion");
  Function.LocalSet(DestinationLocal);
}
} // namespace FEXCore::CPU::Wasm64
