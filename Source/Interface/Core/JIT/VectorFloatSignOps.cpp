// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t VectorBytes = 16;
  using VectorMask = std::array<uint8_t, VectorBytes>;

  enum class FloatSignOperation {
    Absolute,
    Negate,
  };

  uint32_t VectorWidthBytes(IR::OpSize Size, const char* Operation) {
    switch (Size) {
    case IR::OpSize::i64Bit: return 8;
    case IR::OpSize::i128Bit: return 16;
    default: Require(false, "Wasm64 {} supports only 64/128-bit vectors", Operation); return 0;
    }
  }

  uint32_t FloatElementBytes(IR::OpSize ElementSize, const char* Operation) {
    const uint32_t Bytes = static_cast<uint8_t>(ElementSize);
    Require(Bytes == sizeof(float) || Bytes == sizeof(double), "Wasm64 {} supports only 32/64-bit float elements (got {} bytes)",
            Operation, Bytes);
    return Bytes;
  }

  void ValidateVectorSource(LoweringContext& Context, IR::OrderedNodeWrapper Value, uint32_t ConsumerBytes, const char* Operation) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector SSA operand", Operation);
    if (Value.IsImmediate()) {
      return;
    }

    const auto SourceSize = Context.IR.GetOp<IR::IROp_Header>(Value)->Size;
    Require(SourceSize == IR::OpSize::i64Bit || SourceSize == IR::OpSize::i128Bit,
            "Wasm64 {} supports 64/128-bit vector sources (got {})", Operation, static_cast<uint8_t>(SourceSize));
    const uint32_t SourceBytes = SourceSize == IR::OpSize::i64Bit ? 8 : 16;
    Require(SourceBytes >= ConsumerBytes, "Wasm64 {} vector source is narrower than its {}-byte consumer", Operation, ConsumerBytes);
  }

  void EmitVectorOperand(LoweringContext& Context, IR::OrderedNodeWrapper Value, uint32_t ConsumerBytes, const char* Operation) {
    ValidateVectorSource(Context, Value, ConsumerBytes, Operation);
    EmitFPRValue(Context.Function, Context.IR, Value);
    if (ConsumerBytes == 8) {
      // FPR locals hold v128 values; a 64-bit operation consumes only the low
      // qword and must define the upper qword of its result as zero.
      constexpr VectorMask Low64Mask {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
      Context.Function.V128Const(Low64Mask);
      Context.Function.V128And();
    }
  }

  VectorMask MakeSignMask(uint32_t VectorWidth, uint32_t ElementBytes) {
    VectorMask Mask {};
    for (uint32_t Lane = 0; Lane < VectorWidth; Lane += ElementBytes) {
      Mask[Lane + ElementBytes - 1] = 0x80;
    }
    return Mask;
  }

  VectorMask MakeMagnitudeMask(uint32_t VectorWidth, uint32_t ElementBytes) {
    VectorMask Mask {};
    for (uint32_t Byte = 0; Byte < VectorWidth; ++Byte) {
      Mask[Byte] = 0xff;
    }
    for (uint32_t Lane = 0; Lane < VectorWidth; Lane += ElementBytes) {
      Mask[Lane + ElementBytes - 1] &= 0x7f;
    }
    return Mask;
  }

  uint32_t VectorFloatSignDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(!Destination.IsInvalid(), "Wasm64 vector float sign has an invalid destination register");
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed,
            "Wasm64 vector float sign result must use an allocated or fixed FPR local");
    return LocalForRegister(Destination);
  }

  template<typename OpType>
  void EmitVectorFloatUnary(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, FloatSignOperation Operation,
                            const char* Name) {
    const uint32_t VectorWidth = VectorWidthBytes(IROp->Size, Name);
    const uint32_t ElementBytes = FloatElementBytes(IROp->ElementSize, Name);
    Require(VectorWidth % ElementBytes == 0, "Wasm64 {} element width does not divide the vector width", Name);

    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    const auto SignMask = MakeSignMask(VectorWidth, ElementBytes);
    EmitVectorOperand(Context, Op->Vector, VectorWidth, Name);
    Context.Function.V128Const(SignMask);
    if (Operation == FloatSignOperation::Absolute) {
      Context.Function.V128Not();
      Context.Function.V128And();
    } else {
      Context.Function.V128Xor();
    }

    // All source bits are on the operand stack before the destination is
    // written, so post-RA source/destination aliases are safe.
    Context.Function.LocalSet(VectorFloatSignDestinationLocal(CodeNode));
  }

  void EmitVectorFloatCopySign(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    constexpr const char* Operation = "VFCopySign";
    const uint32_t VectorWidth = VectorWidthBytes(IROp->Size, Operation);
    const uint32_t ElementBytes = FloatElementBytes(IROp->ElementSize, Operation);
    Require(VectorWidth % ElementBytes == 0, "Wasm64 {} element width does not divide the vector width", Operation);

    const auto* Op = Context.IR.GetOp<IR::IROp_VFCopySign>(CodeNode);
    const auto MagnitudeMask = MakeMagnitudeMask(VectorWidth, ElementBytes);
    const auto SignMask = MakeSignMask(VectorWidth, ElementBytes);

    // Preserve magnitude payload bits and take only each sign bit from the
    // second operand. Both inputs are consumed before storing the result.
    EmitVectorOperand(Context, Op->Vector1, VectorWidth, Operation);
    Context.Function.V128Const(MagnitudeMask);
    Context.Function.V128And();
    EmitVectorOperand(Context, Op->Vector2, VectorWidth, Operation);
    Context.Function.V128Const(SignMask);
    Context.Function.V128And();
    Context.Function.V128Or();
    Context.Function.LocalSet(VectorFloatSignDestinationLocal(CodeNode));
  }
} // namespace

void EmitVectorFloatSign(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VFABS: EmitVectorFloatUnary<IR::IROp_VFAbs>(Context, CodeNode, IROp, FloatSignOperation::Absolute, "VFAbs"); return;
  case IR::IROps::OP_VFNEG: EmitVectorFloatUnary<IR::IROp_VFNeg>(Context, CodeNode, IROp, FloatSignOperation::Negate, "VFNeg"); return;
  case IR::IROps::OP_VFCOPYSIGN: EmitVectorFloatCopySign(Context, CodeNode, IROp); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
