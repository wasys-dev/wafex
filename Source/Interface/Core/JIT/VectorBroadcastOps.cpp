// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>
#include <optional>

namespace FEXCore::CPU::Wasm64 {
namespace {
std::optional<std::uint32_t> VectorDestinationLocal(IR::Ref CodeNode) {
  const IR::PhysicalRegister Destination {CodeNode};
  if (Destination.IsInvalid()) {
    Require(CodeNode->GetUses() == 0, "Wasm64 memory broadcast has an unallocated result with {} live uses", CodeNode->GetUses());
    return std::nullopt;
  }
  if (Destination.AsRegClass() == IR::RegClass::FPR) {
    Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 memory broadcast result FPR {} is out of range", Destination.Reg);
  } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
    Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 memory broadcast fixed FPR {} is out of range", Destination.Reg);
  } else {
    Require(false, "Wasm64 memory broadcast result must use an allocated or fixed FPR local");
  }
  return LocalForRegister(Destination);
}

void RequireGPRAddress(const IR::IRListView& IR, IR::OrderedNodeWrapper Address) {
  Require(!Address.IsInvalid(), "Wasm64 VBroadcastFromMem received an invalid memory address");

  bool IsInlineAddress = false;
  if (!Address.IsImmediate()) {
    const auto* Header = IR.GetOp<IR::IROp_Header>(Address);
    Require(Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit,
            "Wasm64 VBroadcastFromMem address must be an i32 or i64 GPR");
    IsInlineAddress = Header->Op == IR::IROps::OP_INLINECONSTANT ||
      Header->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET;
  }

  if (!IsInlineAddress) {
    const IR::PhysicalRegister Register = Address.IsImmediate() ? IR::PhysicalRegister(Address) : IR::PhysicalRegister(IR.GetNode(Address));
    Require(Register.AsRegClass() == IR::RegClass::GPR || Register.AsRegClass() == IR::RegClass::GPRFixed,
            "Wasm64 VBroadcastFromMem address must use a GPR local");
  }
}

void EmitScalarBroadcast(LoweringContext& Context, IR::OpSize ElementSize, uint32_t RegisterWidth) {
  auto& Function = Context.Function;
  // Z2-w310: Direct flat-memory v128.load{32,64}_splat / load64_zero lowering
  // (AlignLog2=0 for unaligned x86-64 guest addresses; skips scalar load + wrap + splat).
  if (Context.SystemImports != nullptr && Context.SystemImports->DirectFlatGuestMemory) {
    if (ElementSize == IR::OpSize::i32Bit) {
      Require(Function.V128Load32Splat(0, 0), "Wasm64 flat vector load32_splat");
      return;
    }
    if (ElementSize == IR::OpSize::i64Bit) {
      if (RegisterWidth == 64) {
        Require(Function.V128Load64Zero(0, 0), "Wasm64 flat vector load64_zero");
      } else {
        Require(Function.V128Load64Splat(0, 0), "Wasm64 flat vector load64_splat");
      }
      return;
    }
  }
  EmitGuestMemoryLoad(Context, ElementSize);
  switch (ElementSize) {
  case IR::OpSize::i8Bit:
    Function.I32WrapI64();
    Function.I8x16Splat();
    return;
  case IR::OpSize::i16Bit:
    Function.I32WrapI64();
    Function.I16x8Splat();
    return;
  case IR::OpSize::i32Bit:
    Function.I32WrapI64();
    Function.I32x4Splat();
    return;
  case IR::OpSize::i64Bit:
    Function.I64x2Splat();
    return;
  default:
    Require(false, "Wasm64 VBroadcastFromMem has unsupported element size {}", static_cast<std::uint8_t>(ElementSize));
    return;
  }
}

struct BroadcastOperands {
  IR::OpSize RegisterSize;
  IR::OpSize ElementSize;
  IR::OrderedNodeWrapper Address;
};

BroadcastOperands GetOperands(const IR::IRListView& IR, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VBROADCASTFROMMEM: {
    const auto* Op = IR.GetOp<IR::IROp_VBroadcastFromMem>(CodeNode);
    return {IROp->Size, IROp->ElementSize, Op->Address};
  }
  case IR::IROps::OP_WASMVBROADCASTFROMMEM: {
    const auto* Op = IR.GetOp<IR::IROp_WasmVBroadcastFromMem>(CodeNode);
    return {IROp->Size, IROp->ElementSize, Op->Address};
  }
  default:
    Require(false, "Wasm64 vector-broadcast lowering received unexpected op {}", IR::GetName(IROp->Op));
    return BroadcastOperands {IROp->Size, IROp->ElementSize, IR::OrderedNodeWrapper {}};
  }
}
} // namespace

void EmitVectorBroadcast(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const BroadcastOperands Op = GetOperands(Context.IR, CodeNode, IROp);
  RequireGPRAddress(Context.IR, Op.Address);
  const uint32_t RegisterWidth = IR::OpSizeAsBits(Op.RegisterSize);
  Require(RegisterWidth == 64 || RegisterWidth == 128 || RegisterWidth == 256,
          "Wasm64 VBroadcastFromMem supports only 64-bit, 128-bit, or 256-bit results");
  const uint32_t ElementWidth = IR::OpSizeAsBits(Op.ElementSize);
  Require(ElementWidth == 8 || ElementWidth == 16 || ElementWidth == 32 || ElementWidth == 64 || ElementWidth == 128,
          "Wasm64 VBroadcastFromMem has unsupported {}-bit elements", ElementWidth);
  Require(ElementWidth <= RegisterWidth,
          "Wasm64 VBroadcastFromMem element width {} exceeds the {}-bit result", ElementWidth, RegisterWidth);

  const auto DestinationLocal = VectorDestinationLocal(CodeNode);
  const IR::PhysicalRegister Destination {CodeNode};
  if (DestinationLocal && RegisterWidth == 256) {
    Require(Destination.AsRegClass() == IR::RegClass::FPR,
            "Wasm64 i256 VBroadcastFromMem requires an allocated FPR pair");
  }

  EmitValue(Context.Function, Context.IR, Op.Address, Context.GuestEntry);
  if (!DestinationLocal) {
    if (Op.ElementSize == IR::OpSize::i128Bit) {
      Require(RegisterWidth >= 128, "Wasm64 i128 VBroadcastFromMem requires at least a 128-bit result");
      EmitGuestMemoryVectorLoad(Context, IR::OpSize::i128Bit);
    } else {
      EmitGuestMemoryLoad(Context, Op.ElementSize);
    }
    Context.Function.Drop();
    return;
  }

  if (Op.ElementSize == IR::OpSize::i128Bit) {
    Require(RegisterWidth >= 128, "Wasm64 i128 VBroadcastFromMem requires at least a 128-bit result");
    EmitGuestMemoryVectorLoad(Context, IR::OpSize::i128Bit);
  } else {
    EmitScalarBroadcast(Context, Op.ElementSize, RegisterWidth);
    const bool DirectZeroedI64 =
      Context.SystemImports != nullptr && Context.SystemImports->DirectFlatGuestMemory &&
      Op.ElementSize == IR::OpSize::i64Bit;
    if (RegisterWidth == 64 && !DirectZeroedI64) {
      Context.Function.I64Const(0);
      Require(Context.Function.I64x2ReplaceLane(1), "Wasm64 could not clear the upper half of a 64-bit broadcast result");
    }
  }

  Context.Function.LocalSet(*DestinationLocal);
  if (RegisterWidth == 256) {
    // One scalar or 128-bit load produces one v128 value. Duplicate that
    // completed value only after the guest read has passed its fault check.
    Context.Function.LocalGet(*DestinationLocal);
    Context.Function.LocalSet(HighLocalForRegister(Destination));
  }
}
} // namespace FEXCore::CPU::Wasm64
