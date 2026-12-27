// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include "FloatReciprocal.h"

#include <array>
#include <bit>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint64_t F32SignMask = 0x80000000;
  constexpr uint64_t F32ExponentMask = 0x7f800000;
  constexpr uint64_t F32FractionMask = 0x007fffff;
  constexpr uint64_t F32MagnitudeMask = 0x7fffffff;
  constexpr uint64_t F32QuietNaNBit = 0x00400000;
  constexpr uint64_t F32Infinity = 0x7f800000;
  constexpr uint64_t F32IndefiniteNaN = 0xffc00000;

  void EmitExponentIsAllOnes(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(F32ExponentMask);
    Function.I64And();
    Function.I64Const(F32ExponentMask);
    Function.I64Eq();
  }

  void EmitFractionIsNonZero(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(F32FractionMask);
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
  }

  void EmitSignIsNegative(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(F32SignMask);
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
  }

  void EmitSubnormalInputCondition(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(F32ExponentMask);
    Function.I64And();
    Function.I64Eqz();
    EmitFractionIsNonZero(Function);
    Function.I32And();
  }

  void EmitNaNCondition(CodeEmitter::FunctionEmitter& Function) {
    EmitExponentIsAllOnes(Function);
    EmitFractionIsNonZero(Function);
    Function.I32And();
  }

  void EmitInfinityCondition(CodeEmitter::FunctionEmitter& Function) {
    EmitExponentIsAllOnes(Function);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(F32FractionMask);
    Function.I64And();
    Function.I64Eqz();
    Function.I32And();
  }

  void EmitZeroCondition(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(F32MagnitudeMask);
    Function.I64And();
    Function.I64Eqz();
  }

  void EmitStoreQuietNaN(CodeEmitter::FunctionEmitter& Function) {
    // Preserve sign/payload where possible, while quieting signaling NaNs.
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(F32QuietNaNBit);
    Function.I64Or();
    Function.LocalSet(WasmScratchLocal1);
  }

  void EmitStoreSignedZero(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(F32SignMask);
    Function.I64And();
    Function.LocalSet(WasmScratchLocal1);
  }

  void EmitStoreSignedInfinity(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(F32SignMask);
    Function.I64And();
    Function.I64Const(F32Infinity);
    Function.I64Or();
    Function.LocalSet(WasmScratchLocal1);
  }

  void EmitStoreIndefiniteNaN(CodeEmitter::FunctionEmitter& Function) {
    Function.I64Const(F32IndefiniteNaN);
    Function.LocalSet(WasmScratchLocal1);
  }

  void EmitFiniteReciprocal(CodeEmitter::FunctionEmitter& Function, bool ReciprocalSquareRoot) {
    // Wasm's correctly rounded f32 operations comfortably satisfy both the
    // SSE approximation bound and the tighter 3DNow! precision contract.
    Function.I32Const(std::bit_cast<int32_t>(uint32_t {0x3f800000}));
    Function.F32ReinterpretI32();
    Function.LocalGet(WasmScratchLocal1);
    Function.I32WrapI64();
    Function.F32ReinterpretI32();
    if (ReciprocalSquareRoot) {
      Function.F32Sqrt();
    }
    Function.F32Div();
    Function.I32ReinterpretF32();
    Function.I64ExtendI32U();
    Function.LocalSet(WasmScratchLocal1);
  }

  void EmitFlushSubnormalResult(CodeEmitter::FunctionEmitter& Function) {
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(F32ExponentMask);
    Function.I64And();
    Function.I64Eqz();
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(F32FractionMask);
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();
    Function.If();
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(F32SignMask);
    Function.I64And();
    Function.LocalSet(WasmScratchLocal1);
    Function.End();
  }

  bool IsDeadVectorFloatReciprocalResult(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  uint32_t VectorFloatReciprocalDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(!Destination.IsInvalid(), "Wasm64 vector reciprocal has an invalid destination register");
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 vector reciprocal FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 vector reciprocal fixed FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 vector reciprocal result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  uint32_t ValidateAndGetVectorWidth(LoweringContext& Context, IR::OrderedNodeWrapper Value, IR::OpSize Width,
                                     const char* Operation) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid FPR operand", Operation);
    const uint32_t RequiredBytes = static_cast<uint8_t>(Width);
    if (!Value.IsImmediate()) {
      const auto SourceSize = Context.IR.GetOp<IR::IROp_Header>(Value)->Size;
      Require(SourceSize == IR::OpSize::i32Bit || SourceSize == IR::OpSize::i64Bit || SourceSize == IR::OpSize::i128Bit,
              "Wasm64 {} source must be i32/i64/i128 (got {} bits)", Operation, static_cast<uint8_t>(SourceSize) * 8);
      Require(static_cast<uint8_t>(SourceSize) >= RequiredBytes,
              "Wasm64 {} source is narrower than its {}-byte result", Operation, RequiredBytes);
    }
    return RequiredBytes;
  }

  template<typename OpType>
  void EmitVectorFloatReciprocal(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, bool ReciprocalSquareRoot,
                                 bool IsSSEApproximation, const char* Operation) {
    Require(IROp->ElementSize == IR::OpSize::i32Bit, "Wasm64 {} supports only f32 lanes", Operation);

    if (IsSSEApproximation) {
      Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 128-bit vectors", Operation);
    } else {
      Require(IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit,
              "Wasm64 {} supports only 32/64-bit 3DNow! values", Operation);
    }

    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    ValidateAndGetVectorWidth(Context, Op->Vector, IROp->Size, Operation);
    if (IsDeadVectorFloatReciprocalResult(CodeNode, Operation)) {
      return;
    }

    const uint32_t ResultBytes = static_cast<uint8_t>(IROp->Size);
    const uint32_t LaneCount = IsSSEApproximation ? 4 : ResultBytes / sizeof(uint32_t);
    const uint32_t DestinationLocal = VectorFloatReciprocalDestinationLocal(CodeNode);
    auto& Function = Context.Function;

    if (IsSSEApproximation && Context.SystemImports != nullptr && Context.SystemImports->NativeFloatMath) {
      constexpr std::array<uint8_t, 16> F32x4OneVector {
        0x00, 0x00, 0x80, 0x3f, 0x00, 0x00, 0x80, 0x3f,
        0x00, 0x00, 0x80, 0x3f, 0x00, 0x00, 0x80, 0x3f,
      };
      Function.V128Const(F32x4OneVector);
      EmitFPRValue(Function, Context.IR, Op->Vector);
      if (ReciprocalSquareRoot) {
        Function.F32x4Sqrt();
      }
      Function.F32x4Div();
      Function.LocalSet(DestinationLocal);
      return;
    }

    // Build the result directly on the Wasm operand stack from a zero vector
    // so source/destination aliasing is safe and unused upper lanes are zero.
    if (Context.FastMem != nullptr) {
      const uint32_t Mode = (ReciprocalSquareRoot ? 1u : 0u) | (IsSSEApproximation ? 2u : 0u) | (LaneCount << 2);
      EmitFPRValue(Function, Context.IR, Op->Vector);
      Function.I32Const(static_cast<int32_t>(Mode));
      Context.FastMem->EmitCall(Function, WasmFastMemKind::VectorRecipF32, 0u);
      Function.LocalSet(DestinationLocal);
      return;
    }
    Function.V128Const(std::array<uint8_t, 16> {});
    for (uint32_t Lane = 0; Lane < LaneCount; ++Lane) {
      EmitFPRValue(Function, Context.IR, Op->Vector);
      Require(Function.I32x4ExtractLane(Lane), "Wasm64 {} could not extract f32 lane {}", Operation, Lane);
      Function.I64ExtendI32U();
      Function.LocalSet(WasmScratchLocal0);

      EmitF32ReciprocalLane(Function, WasmScratchLocal0, ReciprocalSquareRoot, IsSSEApproximation);
      Require(Function.I32x4ReplaceLane(Lane), "Wasm64 {} could not replace f32 lane {}", Operation, Lane);
    }
    Function.LocalSet(DestinationLocal);
  }
} // namespace

void EmitF32ReciprocalLane(CodeEmitter::FunctionEmitter& Function, uint32_t InputBitsLocal, bool ReciprocalSquareRoot,
                           bool FlushSubnormalInputAndOutput) {
  Require(InputBitsLocal != WasmScratchLocal1, "Wasm64 reciprocal helper input cannot use its scratch local");

  // Keep a zero-extended copy of the original input in the documented helper
  // scratch. The caller's source local remains unchanged for alias-safe use.
  Function.LocalGet(InputBitsLocal);
  Function.I64Const(0xffffffff);
  Function.I64And();
  Function.LocalSet(WasmScratchLocal1);

  if (FlushSubnormalInputAndOutput) {
    EmitSubnormalInputCondition(Function);
    Function.If();
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(F32SignMask);
    Function.I64And();
    Function.LocalSet(WasmScratchLocal1);
    Function.End();
  }

  // Handle NaNs explicitly so arithmetic does not canonicalize the payload.
  EmitNaNCondition(Function);
  Function.If();
  EmitStoreQuietNaN(Function);
  Function.Else();
  EmitInfinityCondition(Function);
  Function.If();
  if (ReciprocalSquareRoot) {
    EmitSignIsNegative(Function);
    Function.If();
    EmitStoreIndefiniteNaN(Function);
    Function.Else();
    EmitStoreSignedZero(Function);
    Function.End();
  } else {
    EmitStoreSignedZero(Function);
  }
  Function.Else();
  EmitZeroCondition(Function);
  Function.If();
  EmitStoreSignedInfinity(Function);
  Function.Else();
  if (ReciprocalSquareRoot) {
    EmitSignIsNegative(Function);
    Function.If();
    EmitStoreIndefiniteNaN(Function);
    Function.Else();
    EmitFiniteReciprocal(Function, true);
    Function.End();
  } else {
    EmitFiniteReciprocal(Function, false);
  }
  Function.End();
  Function.End();
  Function.End();

  if (FlushSubnormalInputAndOutput) {
    EmitFlushSubnormalResult(Function);
  }

  Function.LocalGet(WasmScratchLocal1);
  Function.I32WrapI64();
}

void EmitVectorFloatReciprocal(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VFRECP:
    EmitVectorFloatReciprocal<IR::IROp_VFRecp>(Context, CodeNode, IROp, false, true, "VFRecp");
    return;
  case IR::IROps::OP_VFRSQRT:
    EmitVectorFloatReciprocal<IR::IROp_VFRSqrt>(Context, CodeNode, IROp, true, true, "VFRSqrt");
    return;
  case IR::IROps::OP_VFRECPPRECISION:
    EmitVectorFloatReciprocal<IR::IROp_VFRecpPrecision>(Context, CodeNode, IROp, false, false, "VFRecpPrecision");
    return;
  case IR::IROps::OP_VFRSQRTPRECISION:
    EmitVectorFloatReciprocal<IR::IROp_VFRSqrtPrecision>(Context, CodeNode, IROp, true, false, "VFRSqrtPrecision");
    return;
  default: EmitUnsupported(IROp); return;
  }
}

__attribute__((minsize)) WasmCompiledInternalHelper BuildVectorRecipF32Helper(bool UseMem32Table32) {
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::V128, CodeEmitter::ValType::I32};
  Type.Results = {CodeEmitter::ValType::V128};
  CodeEmitter::FunctionEmitter Fn(
    Type.Params,
    {CodeEmitter::ValType::I64, CodeEmitter::ValType::V128, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32},
    UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse : CodeEmitter::FunctionEmitter::LocalLayout::Declared);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I32});
  }
  constexpr uint32_t Vec = 0, Mode = 1, Bits = 2, Res = 3, Lane = 4, Lanes = 5, Tmp = 6;
  // Bits = current f32 zero-extended in i64
  auto IsExpOnes = [&]() {
    Fn.LocalGet(Bits); Fn.I64Const(F32ExponentMask); Fn.I64And(); Fn.I64Const(F32ExponentMask); Fn.I64Eq();
  };
  auto IsFracNZ = [&]() {
    Fn.LocalGet(Bits); Fn.I64Const(F32FractionMask); Fn.I64And(); Fn.I64Eqz(); Fn.I32Eqz();
  };
  auto IsNeg = [&]() {
    Fn.LocalGet(Bits); Fn.I64Const(F32SignMask); Fn.I64And(); Fn.I64Eqz(); Fn.I32Eqz();
  };
  auto IsSub = [&]() {
    Fn.LocalGet(Bits); Fn.I64Const(F32ExponentMask); Fn.I64And(); Fn.I64Eqz(); IsFracNZ(); Fn.I32And();
  };
  auto StoreZero = [&]() { Fn.LocalGet(Bits); Fn.I64Const(F32SignMask); Fn.I64And(); Fn.LocalSet(Bits); };

  Fn.V128Const(std::array<uint8_t, 16> {});
  Fn.LocalSet(Res);
  Fn.LocalGet(Mode);
  Fn.I32Const(2);
  Fn.I32ShrU();
  Fn.LocalSet(Lanes);
  Fn.I32Const(0);
  Fn.LocalSet(Lane);

  for (uint8_t I = 0; I < 4; ++I) {
    Fn.I32Const(I);
    Fn.LocalGet(Lanes);
    Fn.I32LtU();
    Fn.If();
    Fn.LocalGet(Vec);
    Require(Fn.I32x4ExtractLane(I), "Wasm64 VRecip helper extract lane");
    Fn.I64ExtendI32U();
    Fn.LocalSet(Bits);

    // Subnormal input flush if Mode & 2
    Fn.LocalGet(Mode);
    Fn.I32Const(2);
    Fn.I32And();
    Fn.If();
    IsSub();
    Fn.If();
    StoreZero();
    Fn.End();
    Fn.End();

    // NaN
    IsExpOnes(); IsFracNZ(); Fn.I32And();
    Fn.If();
    Fn.LocalGet(Bits); Fn.I64Const(F32QuietNaNBit); Fn.I64Or(); Fn.LocalSet(Bits);
    Fn.Else();
    // Inf
    IsExpOnes(); Fn.LocalGet(Bits); Fn.I64Const(F32FractionMask); Fn.I64And(); Fn.I64Eqz(); Fn.I32And();
    Fn.If();
    Fn.LocalGet(Mode); Fn.I32Const(1); Fn.I32And(); IsNeg(); Fn.I32And();
    Fn.If(); Fn.I64Const(F32IndefiniteNaN); Fn.LocalSet(Bits);
    Fn.Else(); StoreZero();
    Fn.End();
    Fn.Else();
    // Zero
    Fn.LocalGet(Bits); Fn.I64Const(F32MagnitudeMask); Fn.I64And(); Fn.I64Eqz();
    Fn.If();
    Fn.LocalGet(Bits); Fn.I64Const(F32SignMask); Fn.I64And(); Fn.I64Const(F32Infinity); Fn.I64Or(); Fn.LocalSet(Bits);
    Fn.Else();
    // Finite
    Fn.LocalGet(Mode); Fn.I32Const(1); Fn.I32And();
    Fn.LocalTee(Tmp);
    IsNeg();
    Fn.I32And();
    Fn.If();
    Fn.I64Const(F32IndefiniteNaN); Fn.LocalSet(Bits);
    Fn.Else();
    Fn.I32Const(std::bit_cast<int32_t>(uint32_t {0x3f800000}));
    Fn.F32ReinterpretI32();
    Fn.LocalGet(Tmp);
    Fn.If();
    Fn.LocalGet(Bits); Fn.I32WrapI64(); Fn.F32ReinterpretI32(); Fn.F32Sqrt();
    Fn.I32ReinterpretF32(); Fn.LocalSet(Tmp);
    Fn.Else();
    Fn.LocalGet(Bits); Fn.I32WrapI64(); Fn.LocalSet(Tmp);
    Fn.End();
    Fn.LocalGet(Tmp); Fn.F32ReinterpretI32();
    Fn.F32Div(); Fn.I32ReinterpretF32(); Fn.I64ExtendI32U(); Fn.LocalSet(Bits);
    Fn.End();
    Fn.End();
    Fn.End();
    Fn.End();

    // Subnormal output flush if Mode & 2
    Fn.LocalGet(Mode); Fn.I32Const(2); Fn.I32And();
    Fn.If(); IsSub(); Fn.If(); StoreZero(); Fn.End(); Fn.End();

    Fn.LocalGet(Res);
    Fn.LocalGet(Bits); Fn.I32WrapI64();
    Require(Fn.I32x4ReplaceLane(I), "Wasm64 VRecip helper replace lane");
    Fn.LocalSet(Res);
    Fn.End();
  }
  Fn.LocalGet(Res);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}
} // namespace FEXCore::CPU::Wasm64
