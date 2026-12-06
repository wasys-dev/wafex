// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t RandomOutputLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Register {CodeNode};
    Require(Register.AsRegClass() == IR::RegClass::GPR || Register.AsRegClass() == IR::RegClass::GPRFixed, "Wasm64 RDRAND output must be "
                                                                                                           "allocated to a GPR");
    return LocalForRegister(Register);
  }

} // namespace

void EmitRandom(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 random lowering received null IR op");
  Require(IROp->Op == IR::IROps::OP_RDRAND, "Wasm64 random lowering received non-RDRAND opcode {}", IR::GetName(IROp->Op));
  Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 RDRAND result must be i64");
  Require(Context.SystemImports != nullptr, "Wasm64 RDRAND lowering has no system imports");
  Require(Context.SystemImports->Random.has_value(), "Wasm64 RDRAND lowering has no random import");
  const auto* RDRAND = Context.IR.GetOp<IR::IROp_RDRAND>(CodeNode);
  Require(RDRAND != nullptr, "Wasm64 RDRAND lowering missing RDRAND payload");

  // The host call may clobber anything not materialized in CpuStateFrame.
  EmitMaterializeGuestRegisters(Context.Function, Context.UsedRegisters);
  EmitPublishGuestRIP(Context.Function);
  EmitBeginForeignCall(Context.Function);
  Context.Function.LocalGet(WasmStateParameter);
  Context.Function.I64Const(RDRAND->GetReseeded ? 1 : 0);
  Context.CallImport(*Context.SystemImports->Random);
  Context.Function.LocalSet(WasmSystemVectorLocal);
  EmitFinishPureForeignCall(Context.Function);

  Context.Function.LocalGet(WasmSystemVectorLocal);
  Require(Context.Function.I64x2ExtractLane(0), "Wasm64 could not extract RDRAND result lane");
  Context.Function.LocalSet(RandomOutputLocal(CodeNode));

  // RDRAND sets only the Z bit in packed NZCV. The x86 dispatcher consumes
  // that bit to derive CF, then handles PF/AF separately.
  constexpr uint32_t NZCVOffset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_NZCV_LOC]);
  Context.Function.LocalGet(WasmStateParameter);
  Context.Function.LocalGet(WasmSystemVectorLocal);
  Require(Context.Function.I64x2ExtractLane(1), "Wasm64 could not extract RDRAND validity lane");
  Context.Function.I64Eqz();
  Context.Function.I64ExtendI32U();
  Context.Function.I64Const(30);
  Context.Function.I64Shl();
  Require(Context.Function.I64Store32(NZCVOffset), "Wasm64 could not store RDRAND validity in packed NZCV");
}
} // namespace FEXCore::CPU::Wasm64
