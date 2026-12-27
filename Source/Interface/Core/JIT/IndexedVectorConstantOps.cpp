// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include "Interface/Core/CPUBackend.h"

#include <algorithm>
#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
void EmitIndexedVectorConstant(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 indexed vector constant received null IR op");
  Require(IROp->Size == IR::OpSize::i64Bit || IROp->Size == IR::OpSize::i128Bit,
          "Wasm64 indexed vector constants support only 64/128-bit results");
  const auto* Op = Context.IR.GetOp<IR::IROp_LoadNamedVectorIndexedConstant>(CodeNode);
  Require(Op != nullptr, "Wasm64 indexed vector constant missing payload");
  const auto Table = FEXCore::CPU::CPUBackend::GetIndexedVectorConstantData(Op->Constant);

  const std::size_t RegisterSizeBytes = static_cast<std::uint8_t>(IROp->Size);
  Require(RegisterSizeBytes == 8 || RegisterSizeBytes == 16,
          "Wasm64 indexed vector constant has an invalid register size");
  Require(Op->Index % RegisterSizeBytes == 0,
          "Wasm64 indexed vector constant offset {} is not aligned to {} bytes", Op->Index, RegisterSizeBytes);
  Require(Op->Index <= Table.size() && RegisterSizeBytes <= Table.size() - Op->Index,
          "Wasm64 indexed vector constant offset {} exceeds table size {}", Op->Index, Table.size());

  std::array<std::uint8_t, 16> Bytes {};
  std::copy_n(Table.data() + Op->Index, RegisterSizeBytes, Bytes.data());
  Context.Function.V128Const(Bytes);

  const IR::PhysicalRegister Destination {CodeNode};
  Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed,
          "Wasm64 indexed vector constant result must be allocated to an FPR");
  Context.Function.LocalSet(LocalForRegister(Destination));
}
} // namespace FEXCore::CPU::Wasm64
