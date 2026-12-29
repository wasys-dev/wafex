// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>
#include <limits>

namespace FEXCore::CPU::Wasm64 {
namespace {
  enum class SaturatingKind {
    AddUnsigned,
    SubUnsigned,
    AddSigned,
    SubSigned,
  };

  void EmitZeroVector(CodeEmitter::FunctionEmitter& Function) {
    Function.I64Const(0);
    Function.I64x2Splat();
  }

  void EmitClearUpper64(CodeEmitter::FunctionEmitter& Function, const char* Operation) {
    Function.I64Const(0);
    Require(Function.I64x2ReplaceLane(1), "Wasm64 {} could not clear the upper 64 bits", Operation);
  }

  void RequireSupportedVectorWidth(IR::OpSize Size, const char* Operation) {
    Require(Size == IR::OpSize::i64Bit || Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 64/128-bit vectors", Operation);
  }

  void EmitSaturatingOperand(LoweringContext& Context, IR::OrderedNodeWrapper Value, IR::OpSize ConsumerSize, const char* Operation) {
    if (ConsumerSize == IR::OpSize::i128Bit) {
      EmitVectorValue(Context.Function, Context.IR, Value, Context.GuestEntry);
      return;
    }

    Require(ConsumerSize == IR::OpSize::i64Bit, "Wasm64 {} has unsupported consumer size", Operation);
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector SSA operand", Operation);
    if (!Value.IsImmediate()) {
      const auto SourceSize = Context.IR.GetOp<IR::IROp_Header>(Value)->Size;
      Require(SourceSize == IR::OpSize::i64Bit || SourceSize == IR::OpSize::i128Bit,
              "Wasm64 {} 64-bit vector source must be 64/128 bits (got {})", Operation, static_cast<uint8_t>(SourceSize));
    }

    // All saturating ops here are lane-wise, so upper 64 bits of an MMX input
    // cannot affect low 64-bit lanes; ClearSaturatingUpper64 clears output once.
    EmitFPRValue(Context.Function, Context.IR, Value);
  }

  void ClearSaturatingUpper64(CodeEmitter::FunctionEmitter& Function, IR::OpSize Size) {
    if (Size == IR::OpSize::i64Bit) {
      EmitClearUpper64(Function, "ClearSaturatingUpper64");
    }
  }

  uint32_t VectorDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 vector saturating "
                                                                                                                 "result must use an "
                                                                                                                 "allocated or fixed FPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

  void EmitSaturatingInstruction(CodeEmitter::FunctionEmitter& Function, uint32_t ElementBytes, SaturatingKind Kind, const char* Operation) {
    switch (ElementBytes) {
    case 1:
      switch (Kind) {
      case SaturatingKind::AddUnsigned: Function.I8x16AddSatU(); return;
      case SaturatingKind::SubUnsigned: Function.I8x16SubSatU(); return;
      case SaturatingKind::AddSigned: Function.I8x16AddSatS(); return;
      case SaturatingKind::SubSigned: Function.I8x16SubSatS(); return;
      }
      break;
    case 2:
      switch (Kind) {
      case SaturatingKind::AddUnsigned: Function.I16x8AddSatU(); return;
      case SaturatingKind::SubUnsigned: Function.I16x8SubSatU(); return;
      case SaturatingKind::AddSigned: Function.I16x8AddSatS(); return;
      case SaturatingKind::SubSigned: Function.I16x8SubSatS(); return;
      }
      break;
    }

    Require(false, "Wasm64 {} supports only 8-bit and 16-bit lanes (got {} bytes)", Operation, ElementBytes);
  }

  void EmitSaturatingDwordSourceLane(LoweringContext& Context, IR::OrderedNodeWrapper Value, IR::OpSize Size, uint8_t Lane, bool Signed,
                                     const char* Operation) {
    EmitSaturatingOperand(Context, Value, Size, Operation);
    Require(Context.Function.I32x4ExtractLane(Lane), "Wasm64 {} could not extract 32-bit lane {}", Operation, Lane);
    if (Signed) {
      Context.Function.I64ExtendI32S();
    } else {
      Context.Function.I64ExtendI32U();
    }
  }

  void EmitSaturatingDwordLane(LoweringContext& Context, IR::OrderedNodeWrapper Vector1, IR::OrderedNodeWrapper Vector2, IR::OpSize Size,
                               uint8_t Lane, SaturatingKind Kind, const char* Operation) {
    auto& Function = Context.Function;
    const bool Signed = Kind == SaturatingKind::AddSigned || Kind == SaturatingKind::SubSigned;

    EmitSaturatingDwordSourceLane(Context, Vector1, Size, Lane, Signed, Operation);
    Function.LocalSet(WasmScratchLocal0);
    EmitSaturatingDwordSourceLane(Context, Vector2, Size, Lane, Signed, Operation);
    Function.LocalSet(WasmScratchLocal1);

    switch (Kind) {
    case SaturatingKind::AddSigned:
    case SaturatingKind::SubSigned:
      Function.LocalGet(WasmScratchLocal0);
      Function.LocalGet(WasmScratchLocal1);
      if (Kind == SaturatingKind::AddSigned) {
        Function.I64Add();
      } else {
        Function.I64Sub();
      }
      Function.LocalSet(WasmScratchLocal0);

      // The exact intermediate is within signed i64. Clamp below INT32_MIN,
      // then above INT32_MAX, without relying on overflowing i32 arithmetic.
      Function.I64Const(std::numeric_limits<int32_t>::min());
      Function.LocalGet(WasmScratchLocal0);
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(std::numeric_limits<int32_t>::min());
      Function.I64LtS();
      Function.Select();
      Function.LocalSet(WasmScratchLocal1);

      Function.I64Const(std::numeric_limits<int32_t>::max());
      Function.LocalGet(WasmScratchLocal1);
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Const(std::numeric_limits<int32_t>::max());
      Function.I64GtS();
      Function.Select();
      break;
    case SaturatingKind::AddUnsigned:
      Function.LocalGet(WasmScratchLocal0);
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Add();
      Function.LocalSet(WasmScratchLocal0);

      Function.I64Const(std::numeric_limits<uint32_t>::max());
      Function.LocalGet(WasmScratchLocal0);
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(std::numeric_limits<uint32_t>::max());
      Function.I64GtU();
      Function.Select();
      break;
    case SaturatingKind::SubUnsigned:
      Function.I64Const(0);
      Function.LocalGet(WasmScratchLocal0);
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Sub();
      Function.LocalGet(WasmScratchLocal0);
      Function.LocalGet(WasmScratchLocal1);
      Function.I64LtU();
      Function.Select();
      break;
    }

    Function.I32WrapI64();
    Require(Function.I32x4ReplaceLane(Lane), "Wasm64 {} could not replace 32-bit lane {}", Operation, Lane);
  }

  void EmitSaturatingDwordVector128(LoweringContext& Context, IR::OrderedNodeWrapper Vector1, IR::OrderedNodeWrapper Vector2,
                                    SaturatingKind Kind, const char* Operation) {
    auto& Function = Context.Function;
    const bool Add = Kind == SaturatingKind::AddSigned || Kind == SaturatingKind::AddUnsigned;
    auto A = [&] { EmitSaturatingOperand(Context, Vector1, IR::OpSize::i128Bit, Operation); };
    auto B = [&] { EmitSaturatingOperand(Context, Vector2, IR::OpSize::i128Bit, Operation); };
    auto Result = [&] {
      A();
      B();
      if (Add) {
        Function.I32x4Add();
      } else {
        Function.I32x4Sub();
      }
    };

    if (Kind == SaturatingKind::AddUnsigned) {
      Result();
      A();
      Result();
      Function.I32x4GtU(); // Carry if a > sum.
      Function.V128Or();
    } else if (Kind == SaturatingKind::SubUnsigned) {
      Result();
      B();
      A();
      Function.I32x4GtU(); // Clear any lane where b > a.
      Function.V128Not();
      Function.V128And();
    } else {
      // The saturation endpoint is INT_MAX for positive a, INT_MIN otherwise.
      A();
      Function.I32Const(31);
      Function.I32x4ShrS();
      Function.I32Const(0x7fffffff);
      Function.I32x4Splat();
      Function.V128Xor();
      Result();
      // Overflow requires a sign change from a to the result and either
      // equal operand signs for addition or opposite signs for subtraction.
      A();
      B();
      Function.V128Xor();
      if (Add) Function.V128Not();
      A();
      Result();
      Function.V128Xor();
      Function.V128And();
      Function.I32Const(31);
      Function.I32x4ShrS();
      Function.V128Bitselect();
    }
  }

  void EmitSaturatingDwordVector(LoweringContext& Context, const IR::IROp_Header* IROp, IR::OrderedNodeWrapper Vector1,
                                 IR::OrderedNodeWrapper Vector2, SaturatingKind Kind, const char* Operation) {
    const uint32_t LaneCount = IR::OpSizeAsBits(IROp->Size) / 32;

    // Zero all lanes first. For a 64-bit MMX result the upper qword therefore
    // remains zero, while all source lanes are consumed before the final write.
    EmitZeroVector(Context.Function);
    for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
      EmitSaturatingDwordLane(Context, Vector1, Vector2, IROp->Size, Lane, Kind, Operation);
    }
  }

  void EmitSaturatingQwordLane(LoweringContext& Context, IR::OrderedNodeWrapper Vector1, IR::OrderedNodeWrapper Vector2, IR::OpSize Size,
                               uint8_t Lane, SaturatingKind Kind, const char* Operation) {
    auto& Function = Context.Function;

    EmitSaturatingOperand(Context, Vector1, Size, Operation);
    Require(Function.I64x2ExtractLane(Lane), "Wasm64 {} could not extract 64-bit lane {}", Operation, Lane);
    Function.LocalSet(WasmScratchLocal0);
    EmitSaturatingOperand(Context, Vector2, Size, Operation);
    Require(Function.I64x2ExtractLane(Lane), "Wasm64 {} could not extract 64-bit lane {}", Operation, Lane);
    Function.LocalSet(WasmScratchLocal1);

    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal1);
    if (Kind == SaturatingKind::AddUnsigned || Kind == SaturatingKind::AddSigned) {
      Function.I64Add();
    } else {
      Function.I64Sub();
    }
    Function.LocalSet(WasmScratchLocal2);

    switch (Kind) {
    case SaturatingKind::AddSigned:
    case SaturatingKind::SubSigned:
      // Select the signed endpoint from the minuend/addend sign, then use the
      // two's-complement overflow predicate to choose that endpoint or result.
      Function.I64Const(std::numeric_limits<int64_t>::min());
      Function.I64Const(std::numeric_limits<int64_t>::max());
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(0);
      Function.I64LtS();
      Function.Select();

      Function.LocalGet(WasmScratchLocal2);
      if (Kind == SaturatingKind::AddSigned) {
        Function.LocalGet(WasmScratchLocal0);
        Function.LocalGet(WasmScratchLocal2);
        Function.I64Xor(); // a ^ result
        Function.LocalGet(WasmScratchLocal1);
        Function.LocalGet(WasmScratchLocal2);
        Function.I64Xor(); // b ^ result
      } else {
        Function.LocalGet(WasmScratchLocal0);
        Function.LocalGet(WasmScratchLocal1);
        Function.I64Xor(); // a ^ b
        Function.LocalGet(WasmScratchLocal0);
        Function.LocalGet(WasmScratchLocal2);
        Function.I64Xor(); // a ^ result
      }
      Function.I64And();
      Function.I64Const(std::numeric_limits<int64_t>::min());
      Function.I64And();
      Function.I64Eqz();
      Function.I32Eqz(); // The expression's sign bit is the overflow predicate.
      Function.Select();
      break;
    case SaturatingKind::AddUnsigned:
      Function.I64Const(-1);
      Function.LocalGet(WasmScratchLocal2);
      Function.LocalGet(WasmScratchLocal2);
      Function.LocalGet(WasmScratchLocal0);
      Function.I64LtU();
      Function.Select();
      break;
    case SaturatingKind::SubUnsigned:
      Function.I64Const(0);
      Function.LocalGet(WasmScratchLocal2);
      Function.LocalGet(WasmScratchLocal0);
      Function.LocalGet(WasmScratchLocal1);
      Function.I64LtU();
      Function.Select();
      break;
    }

    Require(Function.I64x2ReplaceLane(Lane), "Wasm64 {} could not replace 64-bit lane {}", Operation, Lane);
  }

  void EmitSaturatingQwordVector(LoweringContext& Context, const IR::IROp_Header* IROp, IR::OrderedNodeWrapper Vector1,
                                 IR::OrderedNodeWrapper Vector2, SaturatingKind Kind, const char* Operation) {
    const uint32_t LaneCount = IR::OpSizeAsBits(IROp->Size) / 64;

    // Seed unused result bits with zero. The inputs remain untouched until all
    // lanes have been consumed, so destination/source aliases are safe.
    EmitZeroVector(Context.Function);
    for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
      EmitSaturatingQwordLane(Context, Vector1, Vector2, IROp->Size, Lane, Kind, Operation);
    }
  }

  template<typename OpType>
  void EmitVectorSaturating(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, SaturatingKind Kind, const char* Operation) {
    RequireSupportedVectorWidth(IROp->Size, Operation);
    const uint32_t ElementBytes = static_cast<uint8_t>(IROp->ElementSize);
    Require(ElementBytes == 1 || ElementBytes == 2 || ElementBytes == 4 || ElementBytes == 8,
            "Wasm64 {} supports only 8-bit, 16-bit, 32-bit and 64-bit lanes (got {} bytes)", Operation, ElementBytes);

    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);

    // Read both operands before writing the destination, since post-RA FPRs may alias either source.
    if (ElementBytes == 4) {
      if (IROp->Size == IR::OpSize::i128Bit) {
        EmitSaturatingDwordVector128(Context, Op->Vector1, Op->Vector2, Kind, Operation);
      } else {
        // Preserve the MMX upper-qword-zeroing behavior of the original path.
        EmitSaturatingDwordVector(Context, IROp, Op->Vector1, Op->Vector2, Kind, Operation);
      }
    } else if (ElementBytes == 8) {
      EmitSaturatingQwordVector(Context, IROp, Op->Vector1, Op->Vector2, Kind, Operation);
    } else {
      EmitSaturatingOperand(Context, Op->Vector1, IROp->Size, Operation);
      EmitSaturatingOperand(Context, Op->Vector2, IROp->Size, Operation);
      EmitSaturatingInstruction(Context.Function, ElementBytes, Kind, Operation);
      ClearSaturatingUpper64(Context.Function, IROp->Size);
    }
    Context.Function.LocalSet(VectorDestinationLocal(CodeNode));
  }

  void EmitHorizontalSatWord(LoweringContext& Context, IR::Ref CodeNode, IR::OpSize Size) {
    RequireSupportedVectorWidth(Size, "PHADDSW/PHSUBSW");
    const auto* Op = Context.IR.GetOp<IR::IROp_WasmVHorizontalSatWord>(CodeNode);
    constexpr std::array<uint8_t, 16> XmmEven {0, 1, 4, 5, 8, 9, 12, 13, 16, 17, 20, 21, 24, 25, 28, 29};
    constexpr std::array<uint8_t, 16> XmmOdd {2, 3, 6, 7, 10, 11, 14, 15, 18, 19, 22, 23, 26, 27, 30, 31};
    // MMX uses two pairs per operand. Bytes above the low qword are
    // discarded after the arithmetic, so those shuffle indices may be zero.
    constexpr std::array<uint8_t, 16> MmxEven {0, 1, 4, 5, 16, 17, 20, 21};
    constexpr std::array<uint8_t, 16> MmxOdd {2, 3, 6, 7, 18, 19, 22, 23};
    auto& Function = Context.Function;
    const bool IsMMX = Size == IR::OpSize::i64Bit;
    const auto Shuffle = [&](const std::array<uint8_t, 16>& Indices) {
      EmitFPRValue(Function, Context.IR, Op->Vector1);
      EmitFPRValue(Function, Context.IR, Op->Vector2);
      Require(Function.I8x16Shuffle(Indices), "Wasm64 could not encode horizontal signed-word shuffle");
    };
    Shuffle(IsMMX ? MmxEven : XmmEven);
    Shuffle(IsMMX ? MmxOdd : XmmOdd);
    if (Op->Subtract) {
      Function.I16x8SubSatS();
    } else {
      Function.I16x8AddSatS();
    }
    ClearSaturatingUpper64(Function, Size);
    // Both shuffles have consumed the sources before storing an aliased result.
    Function.LocalSet(VectorDestinationLocal(CodeNode));
  }
} // namespace

void EmitVectorSaturating(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VUQADD: EmitVectorSaturating<IR::IROp_VUQAdd>(Context, CodeNode, IROp, SaturatingKind::AddUnsigned, "VUQAdd"); return;
  case IR::IROps::OP_VUQSUB: EmitVectorSaturating<IR::IROp_VUQSub>(Context, CodeNode, IROp, SaturatingKind::SubUnsigned, "VUQSub"); return;
  case IR::IROps::OP_VSQADD: EmitVectorSaturating<IR::IROp_VSQAdd>(Context, CodeNode, IROp, SaturatingKind::AddSigned, "VSQAdd"); return;
  case IR::IROps::OP_VSQSUB: EmitVectorSaturating<IR::IROp_VSQSub>(Context, CodeNode, IROp, SaturatingKind::SubSigned, "VSQSub"); return;
  case IR::IROps::OP_WASMVHORIZONTALSATWORD: EmitHorizontalSatWord(Context, CodeNode, IROp->Size); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
