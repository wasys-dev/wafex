// SPDX-License-Identifier: MIT

#include "IRCompiler.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
uint32_t ContextPairElementBytes(IR::RegClass Class, IR::OpSize Size) {
  if (Class == IR::RegClass::GPR) {
    switch (Size) {
    case IR::OpSize::i8Bit: return 1;
    case IR::OpSize::i16Bit: return 2;
    case IR::OpSize::i32Bit: return 4;
    case IR::OpSize::i64Bit: return 8;
    default: Require(false, "Wasm64 GPR context pair does not support size {}", static_cast<uint8_t>(Size)); return 0;
    }
  }

  Require(Class == IR::RegClass::FPR, "Wasm64 context pair does not support register class {}", static_cast<uint32_t>(Class));
  switch (Size) {
  case IR::OpSize::i8Bit: return 1;
  case IR::OpSize::i16Bit: return 2;
  case IR::OpSize::i32Bit: return 4;
  case IR::OpSize::i64Bit: return 8;
  case IR::OpSize::i128Bit: return 16;
  case IR::OpSize::i256Bit: return 32;
  default: Require(false, "Wasm64 FPR context pair does not support size {}", static_cast<uint8_t>(Size)); return 0;
  }
}

void ValidateContextPairAccess(uint32_t Offset, uint32_t ElementBytes) {
  const uint64_t PairBytes = static_cast<uint64_t>(ElementBytes) * 2;
  constexpr uint64_t CPUStateBytes = sizeof(FEXCore::Core::CPUState);
  Require(Offset <= CPUStateBytes && PairBytes <= CPUStateBytes - Offset,
          "Wasm64 context pair is outside CPUState (offset={}, element size={})", Offset, ElementBytes);

  const uint64_t AccessBegin = Offset;
  const uint64_t AccessEnd = AccessBegin + PairBytes;
  constexpr uint64_t GPRBegin = offsetof(FEXCore::Core::CPUState, gregs[0]);
  constexpr uint64_t GPREnd = offsetof(FEXCore::Core::CPUState, gregs[16]);
  constexpr uint64_t XMMBegin = offsetof(FEXCore::Core::CPUState, xmm.avx.data[0]);
  constexpr uint64_t XMMEnd = offsetof(FEXCore::Core::CPUState, xmm.avx.data[16]);
  const auto IsDisjoint = [AccessBegin, AccessEnd](uint64_t Begin, uint64_t End) {
    return AccessEnd <= Begin || AccessBegin >= End;
  };
  Require(IsDisjoint(GPRBegin, GPREnd), "Wasm64 context pair overlaps guest GPRs (offset={}, element size={})", Offset, ElementBytes);
  Require(IsDisjoint(XMMBegin, XMMEnd), "Wasm64 context pair overlaps fixed XMM state (offset={}, element size={})", Offset,
          ElementBytes);
}

bool IsContextPairRegisterClass(IR::RegClass RegisterClass, IR::RegClass PairClass) {
  if (RegisterClass == PairClass) {
    return true;
  }
  return (PairClass == IR::RegClass::GPR && RegisterClass == IR::RegClass::GPRFixed) ||
         (PairClass == IR::RegClass::FPR && RegisterClass == IR::RegClass::FPRFixed);
}

uint32_t ContextPairOutputLocal(IR::OrderedNodeWrapper Output, IR::RegClass PairClass, const char* OutputName) {
  Require(Output.IsImmediate(), "Wasm64 context pair {} output is not a physical register", OutputName);
  const IR::PhysicalRegister Register(Output);
  Require(IsContextPairRegisterClass(Register.AsRegClass(), PairClass), "Wasm64 context pair {} output class does not match",
          OutputName);
  return LocalForRegister(Register);
}

uint32_t ContextPairFPRLocal(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint32_t StoreBytes, const char* ValueName,
                             uint32_t& SourceBytes, uint32_t& SourceHighLocal) {
  Require(!Value.IsInvalid(), "Wasm64 context pair received an invalid FPR {}", ValueName);
  const IR::PhysicalRegister Register = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
  Require(Register.AsRegClass() == IR::RegClass::FPR || Register.AsRegClass() == IR::RegClass::FPRFixed,
          "Wasm64 context pair FPR {} is not assigned to an FPR local", ValueName);

  if (Register.AsRegClass() == IR::RegClass::FPR) {
    Require(Register.Reg < WasmFPRLocalCount, "Wasm64 context pair allocated FPR {} is out of range", Register.Reg);
  } else {
    Require(Register.Reg < Wasm64FixedFPRCount, "Wasm64 context pair fixed FPR {} is out of range", Register.Reg);
  }

  SourceBytes = StoreBytes;
  if (!Value.IsImmediate()) {
    const IR::OpSize SourceSize = IR.GetOp<IR::IROp_Header>(Value)->Size;
    switch (SourceSize) {
    case IR::OpSize::i8Bit: SourceBytes = 1; break;
    case IR::OpSize::i16Bit: SourceBytes = 2; break;
    case IR::OpSize::i32Bit: SourceBytes = 4; break;
    case IR::OpSize::i64Bit: SourceBytes = 8; break;
    case IR::OpSize::i128Bit: SourceBytes = 16; break;
    case IR::OpSize::i256Bit: SourceBytes = 32; break;
    default: Require(false, "Wasm64 context pair FPR {} has unsupported source size {}", ValueName, static_cast<uint8_t>(SourceSize));
    }
  }
  SourceHighLocal = HighLocalForRegister(Register);
  return LocalForRegister(Register);
}

void EmitFPRContextLoad256(CodeEmitter::FunctionEmitter& Function, uint32_t Offset, uint32_t DestinationLowLocal,
                           uint32_t DestinationHighLocal) {
  Function.LocalGet(WasmStateParameter);
  Require(Function.V128Load(Offset, 4), "Wasm64 could not encode an FPR i256 context pair low load");
  Function.LocalSet(DestinationLowLocal);
  Function.LocalGet(WasmStateParameter);
  Require(Function.V128Load(Offset + 16, 4), "Wasm64 could not encode an FPR i256 context pair high load");
  Function.LocalSet(DestinationHighLocal);
}

void EmitFPRContextLoad(CodeEmitter::FunctionEmitter& Function, uint32_t Offset, IR::OpSize Size, uint32_t DestinationLocal) {
  if (Size == IR::OpSize::i128Bit) {
    Function.LocalGet(WasmStateParameter);
    Require(Function.V128Load(Offset, 4), "Wasm64 could not encode an FPR i128 context pair load");
    Function.LocalSet(DestinationLocal);
    return;
  }

  Function.V128Const(std::array<uint8_t, 16> {});
  Function.LocalGet(WasmStateParameter);
  switch (Size) {
  case IR::OpSize::i8Bit:
    Require(Function.I64Load8U(Offset), "Wasm64 could not encode an FPR i8 context pair load");
    Function.I32WrapI64();
    Require(Function.I8x16ReplaceLane(0), "Wasm64 could not insert an FPR i8 context pair low lane");
    break;
  case IR::OpSize::i16Bit:
    Require(Function.I64Load16U(Offset), "Wasm64 could not encode an FPR i16 context pair load");
    Function.I32WrapI64();
    Require(Function.I16x8ReplaceLane(0), "Wasm64 could not insert an FPR i16 context pair low lane");
    break;
  case IR::OpSize::i32Bit:
    Require(Function.I64Load32U(Offset), "Wasm64 could not encode an FPR i32 context pair load");
    Function.I32WrapI64();
    Require(Function.I32x4ReplaceLane(0), "Wasm64 could not insert an FPR i32 context pair low lane");
    break;
  case IR::OpSize::i64Bit:
    Require(Function.I64Load(Offset), "Wasm64 could not encode an FPR i64 context pair load");
    Require(Function.I64x2ReplaceLane(0), "Wasm64 could not insert an FPR i64 context pair low lane");
    break;
  default: Require(false, "Wasm64 FPR context pair load has unsupported size {}", static_cast<uint8_t>(Size)); return;
  }
  Function.LocalSet(DestinationLocal);
}

void EmitFPRContextStore(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value,
                         uint32_t Offset, IR::OpSize StoreSize, uint32_t StoreBytes, const char* ValueName) {
  uint32_t SourceBytes;
  uint32_t SourceHighLocal;
  const uint32_t SourceLocal = ContextPairFPRLocal(IR, Value, StoreBytes, ValueName, SourceBytes, SourceHighLocal);
  Function.LocalGet(WasmStateParameter);

  if (StoreSize == IR::OpSize::i256Bit) {
    if (SourceBytes >= 16) {
      Function.LocalGet(SourceLocal);
    } else {
      Function.V128Const(std::array<uint8_t, 16> {});
      Function.LocalGet(SourceLocal);
      Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract an FPR low lane for i256 zero extension");
      if (SourceBytes < 8) {
        Function.I64Const(static_cast<int64_t>((uint64_t {1} << (SourceBytes * 8)) - 1));
        Function.I64And();
      }
      Require(Function.I64x2ReplaceLane(0), "Wasm64 could not zero extend an FPR low lane to i256");
    }
    Require(Function.V128Store(Offset, 4), "Wasm64 could not encode an FPR i256 context pair low store");

    Function.LocalGet(WasmStateParameter);
    if (SourceBytes == 32) {
      Function.LocalGet(SourceHighLocal);
    } else {
      Function.V128Const(std::array<uint8_t, 16> {});
    }
    Require(Function.V128Store(Offset + 16, 4), "Wasm64 could not encode an FPR i256 context pair high store");
    return;
  }

  if (StoreSize == IR::OpSize::i128Bit) {
    if (SourceBytes >= 16) {
      Function.LocalGet(SourceLocal);
    } else {
      Function.V128Const(std::array<uint8_t, 16> {});
      Function.LocalGet(SourceLocal);
      Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract an FPR low lane for zero extension");
      if (SourceBytes < 8) {
        Function.I64Const(static_cast<int64_t>((uint64_t {1} << (SourceBytes * 8)) - 1));
        Function.I64And();
      }
      Require(Function.I64x2ReplaceLane(0), "Wasm64 could not zero extend an FPR low lane to i128");
    }
    Require(Function.V128Store(Offset, 4), "Wasm64 could not encode an FPR i128 context pair store");
    return;
  }

  Function.LocalGet(SourceLocal);
  Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract an FPR scalar context pair low lane");
  if (SourceBytes < StoreBytes) {
    Function.I64Const(static_cast<int64_t>((uint64_t {1} << (SourceBytes * 8)) - 1));
    Function.I64And();
  }
  EmitContextStore(Function, Offset, StoreSize);
}

void EmitContextPairLoad(LoweringContext& Context, IR::RegClass Class, IR::OpSize Size, uint32_t Offset, uint32_t ElementBytes,
                         uint32_t Output1, uint32_t Output2, uint32_t OutputHigh1, uint32_t OutputHigh2) {
  if (Class == IR::RegClass::GPR) {
    Context.Function.LocalGet(WasmStateParameter);
    EmitContextLoad(Context.Function, Offset, Size);
    Context.Function.LocalSet(Output1);
    Context.Function.LocalGet(WasmStateParameter);
    EmitContextLoad(Context.Function, Offset + ElementBytes, Size);
    Context.Function.LocalSet(Output2);
    return;
  }

  if (Size == IR::OpSize::i256Bit) {
    EmitFPRContextLoad256(Context.Function, Offset, Output1, OutputHigh1);
    EmitFPRContextLoad256(Context.Function, Offset + ElementBytes, Output2, OutputHigh2);
  } else {
    EmitFPRContextLoad(Context.Function, Offset, Size, Output1);
    EmitFPRContextLoad(Context.Function, Offset + ElementBytes, Size, Output2);
  }
}

void EmitContextPairStore(LoweringContext& Context, IR::RegClass Class, IR::OpSize Size, uint32_t Offset, uint32_t ElementBytes,
                          IR::OrderedNodeWrapper Value1, IR::OrderedNodeWrapper Value2) {
  if (Class == IR::RegClass::GPR) {
    Context.Function.LocalGet(WasmStateParameter);
    EmitValue(Context.Function, Context.IR, Value1, Context.GuestEntry);
    if (!Value1.IsImmediate()) {
      const IR::OpSize SourceSize = Context.IR.GetOp<IR::IROp_Header>(Value1)->Size;
      const uint8_t SourceBytes = static_cast<uint8_t>(SourceSize);
      Require(SourceBytes == 1 || SourceBytes == 2 || SourceBytes == 4 || SourceBytes == 8,
              "Wasm64 GPR context pair first source has unsupported size {}", SourceBytes);
      if (SourceBytes < 8) {
        Context.Function.I64Const(static_cast<int64_t>((uint64_t {1} << (SourceBytes * 8)) - 1));
        Context.Function.I64And();
      }
    }
    EmitContextStore(Context.Function, Offset, Size);

    Context.Function.LocalGet(WasmStateParameter);
    EmitValue(Context.Function, Context.IR, Value2, Context.GuestEntry);
    if (!Value2.IsImmediate()) {
      const IR::OpSize SourceSize = Context.IR.GetOp<IR::IROp_Header>(Value2)->Size;
      const uint8_t SourceBytes = static_cast<uint8_t>(SourceSize);
      Require(SourceBytes == 1 || SourceBytes == 2 || SourceBytes == 4 || SourceBytes == 8,
              "Wasm64 GPR context pair second source has unsupported size {}", SourceBytes);
      if (SourceBytes < 8) {
        Context.Function.I64Const(static_cast<int64_t>((uint64_t {1} << (SourceBytes * 8)) - 1));
        Context.Function.I64And();
      }
    }
    EmitContextStore(Context.Function, Offset + ElementBytes, Size);
    return;
  }

  EmitFPRContextStore(Context.Function, Context.IR, Value1, Offset, Size, ElementBytes, "first");
  EmitFPRContextStore(Context.Function, Context.IR, Value2, Offset + ElementBytes, Size, ElementBytes, "second");
}
} // namespace

void EmitContextPair(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const bool IsLoad = IROp->Op == IR::IROps::OP_LOADCONTEXTPAIR;
  Require(IsLoad || IROp->Op == IR::IROps::OP_STORECONTEXTPAIR, "Wasm64 context pair emitter received unsupported IR opcode");

  IR::RegClass Class;
  uint32_t Offset;
  IR::OrderedNodeWrapper Value1 {};
  IR::OrderedNodeWrapper Value2 {};
  if (IsLoad) {
    const auto* Pair = Context.IR.GetOp<IR::IROp_LoadContextPair>(CodeNode);
    Class = Pair->Class;
    Offset = Pair->Offset;
  } else {
    const auto* Pair = Context.IR.GetOp<IR::IROp_StoreContextPair>(CodeNode);
    Class = Pair->Class;
    Offset = Pair->Offset;
    Value1 = Pair->Value1;
    Value2 = Pair->Value2;
  }

  const uint32_t ElementBytes = ContextPairElementBytes(Class, IROp->Size);
  ValidateContextPairAccess(Offset, ElementBytes);
  const bool OverlapsRawFlags = ContextAccessOverlapsRawFlags(Offset, ElementBytes * 2);
  if (OverlapsRawFlags) {
    EmitFlushContextRawFlags(Context.Function);
  }

  if (IsLoad) {
    const auto* Pair = Context.IR.GetOp<IR::IROp_LoadContextPair>(CodeNode);
    const uint32_t Output1 = ContextPairOutputLocal(Pair->OutValue1, Class, "first");
    const uint32_t Output2 = ContextPairOutputLocal(Pair->OutValue2, Class, "second");
    uint32_t OutputHigh1 = 0;
    uint32_t OutputHigh2 = 0;
    if (Class == IR::RegClass::FPR && IROp->Size == IR::OpSize::i256Bit) {
      OutputHigh1 = HighLocalForRegister(IR::PhysicalRegister(Pair->OutValue1));
      OutputHigh2 = HighLocalForRegister(IR::PhysicalRegister(Pair->OutValue2));
    }
    EmitContextPairLoad(Context, Class, IROp->Size, Offset, ElementBytes, Output1, Output2, OutputHigh1, OutputHigh2);
    return;
  }

  EmitContextPairStore(Context, Class, IROp->Size, Offset, ElementBytes, Value1, Value2);
  if (OverlapsRawFlags) {
    EmitReloadContextRawFlags(Context.Function);
  }
}

} // namespace FEXCore::CPU::Wasm64
