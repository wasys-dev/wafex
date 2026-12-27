// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t VectorBytes = 16;
  constexpr std::array<uint8_t, VectorBytes> Low64Mask {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

  uint32_t VectorDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 allocated VMul result {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 fixed VMul result {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 VMul result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  uint32_t VectorElementBytes(IR::OpSize Size) {
    const uint32_t Bytes = static_cast<uint8_t>(Size);
    Require(Bytes == 1 || Bytes == 2 || Bytes == 4 || Bytes == 8,
            "Wasm64 VMul supports only 8/16/32/64-bit integer lanes (got {} bytes)", Bytes);
    return Bytes;
  }

  void EmitPMulHRSW(LoweringContext& Context, IR::Ref CodeNode, IR::OpSize Size) {
    Require(Size == IR::OpSize::i64Bit || Size == IR::OpSize::i128Bit, "Wasm64 PMULHRSW supports only 64/128-bit vectors");
    const auto* Multiply = Context.IR.GetOp<IR::IROp_WasmVPMulHRSW>(CodeNode);
    auto& Function = Context.Function;
    EmitFPRValue(Function, Context.IR, Multiply->Vector1);
    EmitFPRValue(Function, Context.IR, Multiply->Vector2);
    Function.I16x8Q15MulRSatS();

    // Wasm saturates the sole overflowing pair to 0x7fff. x86 wraps it
    // to 0x8000. The signed max equals INT16_MIN iff both inputs do.
    EmitFPRValue(Function, Context.IR, Multiply->Vector1);
    EmitFPRValue(Function, Context.IR, Multiply->Vector2);
    Function.I16x8MaxS();
    Function.I32Const(-32768);
    Function.I16x8Splat();
    Function.I16x8Eq();
    Function.V128Xor();

    if (Size == IR::OpSize::i64Bit) {
      Function.V128Const(Low64Mask);
      Function.V128And();
    }
    // Keep both source locals intact until the final store, including tied
    // MMX operands and fixed SSE destinations.
    Function.LocalSet(VectorDestinationLocal(CodeNode));
  }
} // namespace

void EmitVectorMultiply(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  if (IROp->Op == IR::IROps::OP_WASMVPMULHRSW) {
    EmitPMulHRSW(Context, CodeNode, IROp->Size);
    return;
  }
  Require(IROp->Size == IR::OpSize::i64Bit || IROp->Size == IR::OpSize::i128Bit,
          "Wasm64 VMul supports only 64/128-bit vectors");
  const uint32_t ElementBytes = VectorElementBytes(IROp->ElementSize);
  const auto* Multiply = Context.IR.GetOp<IR::IROp_VMul>(CodeNode);
  auto& Function = Context.Function;

  switch (ElementBytes) {
  case 1: {
    // WebAssembly SIMD has no i8x16.mul. Build each result lane from the low
    // byte of the unsigned scalar product. The destination is written only
    // after all source lanes have been consumed, so tied/aliased registers are
    // safe.
    Function.V128Const(std::array<uint8_t, VectorBytes> {});
    for (uint8_t Lane = 0; Lane < VectorBytes; ++Lane) {
      EmitVectorValue(Function, Context.IR, Multiply->Vector1, Context.GuestEntry);
      Require(Function.I8x16ExtractLaneU(Lane), "Wasm64 could not extract VMul byte lane {} from Vector1", Lane);
      Function.I64ExtendI32U();

      EmitVectorValue(Function, Context.IR, Multiply->Vector2, Context.GuestEntry);
      Require(Function.I8x16ExtractLaneU(Lane), "Wasm64 could not extract VMul byte lane {} from Vector2", Lane);
      Function.I64ExtendI32U();

      Function.I64Mul();
      Function.I32WrapI64();
      Require(Function.I8x16ReplaceLane(Lane), "Wasm64 could not replace VMul byte lane {}", Lane);
    }
    break;
  }
  case 2:
    EmitVectorValue(Function, Context.IR, Multiply->Vector1, Context.GuestEntry);
    EmitVectorValue(Function, Context.IR, Multiply->Vector2, Context.GuestEntry);
    Function.I16x8Mul();
    break;
  case 4:
    EmitVectorValue(Function, Context.IR, Multiply->Vector1, Context.GuestEntry);
    EmitVectorValue(Function, Context.IR, Multiply->Vector2, Context.GuestEntry);
    Function.I32x4Mul();
    break;
  case 8:
    EmitVectorValue(Function, Context.IR, Multiply->Vector1, Context.GuestEntry);
    EmitVectorValue(Function, Context.IR, Multiply->Vector2, Context.GuestEntry);
    Function.I64x2Mul();
    break;
  default: Require(false, "unreachable VMul lane size {}", ElementBytes); return;
  }

  if (IROp->Size == IR::OpSize::i64Bit) {
    Function.I64Const(0);
    Require(Function.I64x2ReplaceLane(1), "Wasm64 could not zero upper lane for 64-bit VMul");
  }
  Function.LocalSet(VectorDestinationLocal(CodeNode));
}
} // namespace FEXCore::CPU::Wasm64
