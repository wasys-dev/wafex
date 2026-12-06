// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> ZeroVector {};

  uint32_t VectorFromGPRDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 VLoadTwoGPRs "
                                                                                                                 "result must use an "
                                                                                                                 "allocated or fixed FPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

} // namespace

void EmitVectorFromGPR(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 VLoadTwoGPRs received null IR op");
  Require(IROp->Size == IR::OpSize::i128Bit && IROp->ElementSize == IR::OpSize::i64Bit, "Wasm64 VLoadTwoGPRs requires a 128-bit result "
                                                                                        "made from two 64-bit GPRs");

  const auto* Op = Context.IR.GetOp<IR::IROp_VLoadTwoGPRs>(CodeNode);
  Require(Op != nullptr, "Wasm64 VLoadTwoGPRs missing payload");
  auto& Function = Context.Function;

  // Keep both inputs local/stack values until both lanes have been assembled;
  // the post-RA destination is only written after both source GPRs are read.
  Function.V128Const(ZeroVector);
  EmitValue(Function, Context.IR, Op->Lower, Context.GuestEntry);
  Require(Function.I64x2ReplaceLane(0), "Wasm64 VLoadTwoGPRs could not insert its lower GPR lane");
  EmitValue(Function, Context.IR, Op->Upper, Context.GuestEntry);
  Require(Function.I64x2ReplaceLane(1), "Wasm64 VLoadTwoGPRs could not insert its upper GPR lane");
  Function.LocalSet(VectorFromGPRDestinationLocal(CodeNode));
}
} // namespace FEXCore::CPU::Wasm64
