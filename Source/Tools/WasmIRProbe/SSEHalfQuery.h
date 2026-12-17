// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Helpers/SSEHalf.h"
#include "Interface/Core/JIT/IRCompiler.h"
#include "Tools/WasmIRProbe/SoftFloatQuery.h"

#include <array>
#include <bit>
#include <cinttypes>
#include <cstdio>
#include <optional>

namespace FEXCore::CPU::Wasm64::Probe {
struct SSEHalfProbeImports {
  std::optional<uint32_t> Bits;
  std::optional<uint32_t> Flags;
};

inline bool NeedsSSEHalfImports(const IR::IRListView& IR) {
  const auto IsHalfSingle = [](IR::OpSize Destination, IR::OpSize Source) {
    return (Destination == IR::OpSize::i16Bit && Source == IR::OpSize::i32Bit) ||
           (Destination == IR::OpSize::i32Bit && Source == IR::OpSize::i16Bit);
  };
  for (auto [Block, Header] : IR.GetBlocks()) {
    (void)Header;
    for (auto [Node, Op] : IR.GetCode(Block)) {
      switch (Op->Op) {
      case IR::IROps::OP_WASMFTOHALF: return true;
      case IR::IROps::OP_VFCVTL2:
        if (Op->ElementSize == IR::OpSize::i32Bit) return true;
        break;
      case IR::IROps::OP_VECTOR_FTOF:
        if (IsHalfSingle(Op->ElementSize, IR.GetOp<IR::IROp_Vector_FToF>(Node)->SrcElementSize)) return true;
        break;
      case IR::IROps::OP_VFTOFSCALARINSERT:
        if (IsHalfSingle(Op->ElementSize, IR.GetOp<IR::IROp_VFToFScalarInsert>(Node)->SrcElementSize)) return true;
        break;
      case IR::IROps::OP_FLOAT_FTOF: {
        const auto* Scalar = IR.GetOp<IR::IROp_Float_FToF>(Node);
        if (Scalar->SSEInstruction && IsHalfSingle(Op->Size, Scalar->SrcElementSize)) return true;
        break;
      }
      default: break;
      }
    }
  }
  return false;
}

inline int RunSSEHalfQuery(int argc, char** argv) {
  uint64_t Direction {}, Rounding {}, MXCSR {}, Input {};
  if (argc != 6 || !Detail::ParseUnsigned(argv[2], Direction) ||
      Direction > static_cast<uint32_t>(WasmSSEHalfDirection::F32ToF16) ||
      !Detail::ParseUnsigned(argv[3], Rounding) || Rounding > 3 ||
      !Detail::ParseUnsigned(argv[4], MXCSR) || MXCSR > 0xffff || !Detail::ParseUnsigned(argv[5], Input)) {
    std::fprintf(stderr, "SSE half query requires direction, rounding mode, MXCSR and operand bits\n");
    return 2;
  }
  Core::InternalThreadState Thread {};
  Core::CpuStateFrame Frame {};
  Frame.Thread = &Thread;
  Frame.State.mxcsr = static_cast<uint32_t>(MXCSR);
  const auto Words = std::bit_cast<std::array<uint64_t, 2>>(
    WafexSSEHalfConvert(&Frame, static_cast<uint32_t>(Direction), static_cast<uint32_t>(Rounding), Input));
  std::printf("{\"result\":\"0x%016" PRIx64 "\",\"flags\":%" PRIu64 ",\"mxcsr\":%u}\n", Words[0], Words[1], Frame.State.mxcsr);
  return 0;
}

inline std::optional<SSEHalfProbeImports> ImportSSEHalfScalars(CodeEmitter::ModuleBuilder& Builder, bool Needed) {
  using CodeEmitter::ValType;
  SSEHalfProbeImports Imports;
  if (!Needed) return Imports;

  const uint32_t Type = Builder.GetOrAddType({{ValType::I64, ValType::I32, ValType::I32, ValType::I64}, {ValType::I64}});
  Imports.Bits = Builder.TryImportFunction("env", "WafexSSEHalfConvertBits", Type);
  Imports.Flags = Builder.TryImportFunction("env", "WafexSSEHalfConvertFlags", Type);
  if (!Imports.Bits || !Imports.Flags) return {};
  return Imports;
}

inline bool DefineSSEHalfAdapter(CodeEmitter::ModuleBuilder& Builder, const SSEHalfProbeImports& Scalars, WasmSystemImports& Imports) {
  using CodeEmitter::ValType;
  if (!Scalars.Bits && !Scalars.Flags) return true;
  if (!Scalars.Bits || !Scalars.Flags) return false;

  // Node cannot return v128 across its host boundary. Pair the native result
  // and exception flags inside Wasm before calling the production lowering.
  const uint32_t Type = Builder.GetOrAddType({{ValType::I64, ValType::I32, ValType::I32, ValType::I64}, {ValType::V128}});
  const uint32_t Adapter = Builder.AddFunction(Type);
  CodeEmitter::FunctionEmitter Function {{ValType::I64, ValType::I32, ValType::I32, ValType::I64}};
  Function.V128Const(std::array<uint8_t, 16> {});
  const std::array<uint32_t, 2> Helpers {*Scalars.Bits, *Scalars.Flags};
  for (uint8_t Lane = 0; Lane < Helpers.size(); ++Lane) {
    for (uint32_t Parameter = 0; Parameter < 4; ++Parameter) Function.LocalGet(Parameter);
    Function.Call(Helpers[Lane]);
    if (!Function.I64x2ReplaceLane(Lane)) return false;
  }
  Function.Return();
  if (!Builder.SetCodeBody(Adapter, Function.Finish())) return false;
  Imports.SSEHalfConvert = Adapter;
  return true;
}
} // namespace FEXCore::CPU::Wasm64::Probe
