// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Helpers/SSEFMA.h"
#include "Interface/Core/JIT/IRCompiler.h"
#include "Tools/WasmIRProbe/SoftFloatQuery.h"

#include <CodeEmitter/Wasm/Emitter.h>

#include <array>
#include <bit>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <optional>

namespace FEXCore::CPU::Wasm64::Probe {
struct SSEFMAProbeImports {
  std::array<std::optional<uint32_t>, 2> Bits;
  std::array<std::optional<uint32_t>, 2> Flags;
};

inline bool NeedsSSEFMAImports(const FEXCore::IR::IRListView& IR, FEXCore::IR::OpSize ElementSize) {
  for (auto [Block, Header] : IR.GetBlocks()) {
    (void)Header;
    for (auto [Node, Op] : IR.GetCode(Block)) {
      (void)Node;
      if (Op->ElementSize != ElementSize) continue;
      switch (Op->Op) {
      case FEXCore::IR::IROps::OP_VFMLA:
      case FEXCore::IR::IROps::OP_VFMLS:
      case FEXCore::IR::IROps::OP_VFNMLA:
      case FEXCore::IR::IROps::OP_VFNMLS:
      case FEXCore::IR::IROps::OP_VFMLASCALARINSERT:
      case FEXCore::IR::IROps::OP_VFMLSSCALARINSERT:
      case FEXCore::IR::IROps::OP_VFNMLASCALARINSERT:
      case FEXCore::IR::IROps::OP_VFNMLSSCALARINSERT: return true;
      default: break;
      }
    }
  }
  return false;
}

inline int RunSSEFMAQuery(int argc, char** argv) {
  uint64_t Width {}, Operation {}, MXCSR {}, Left {}, Right {}, Addend {};
  if (argc != 8 || !Detail::ParseUnsigned(argv[2], Width) || (Width != 32 && Width != 64) ||
      !Detail::ParseUnsigned(argv[3], Operation) || Operation > static_cast<uint32_t>(WasmSSEFMAOperation::NegatedMultiplySubtract) ||
      !Detail::ParseUnsigned(argv[4], MXCSR) || MXCSR > 0xffff || !Detail::ParseUnsigned(argv[5], Left) ||
      !Detail::ParseUnsigned(argv[6], Right) || !Detail::ParseUnsigned(argv[7], Addend)) {
    std::fprintf(stderr, "SSE FMA query requires width, operation, MXCSR and three operand bit patterns\n");
    return 2;
  }

  FEXCore::Core::InternalThreadState Thread {};
  FEXCore::Core::CpuStateFrame Frame {};
  Frame.Thread = &Thread;
  Frame.State.mxcsr = static_cast<uint32_t>(MXCSR);
  const WasmSSEResult Result = Width == 32 ? WafexSSEFMA32(&Frame, static_cast<uint32_t>(Operation), Left, Right, Addend)
                                           : WafexSSEFMA64(&Frame, static_cast<uint32_t>(Operation), Left, Right, Addend);
  const auto Words = std::bit_cast<std::array<uint64_t, 2>>(Result);
  std::printf("{\"result\":\"0x%016" PRIx64 "\",\"flags\":%" PRIu64 ",\"mxcsr\":%u}\n", Words[0], Words[1],
              Frame.State.mxcsr);
  return 0;
}

inline std::optional<SSEFMAProbeImports> ImportSSEFMAProbeScalars(CodeEmitter::ModuleBuilder& Builder, bool NeedsF32, bool NeedsF64) {
  using CodeEmitter::ValType;

  SSEFMAProbeImports Imports {};
  const std::array<bool, 2> Needed {NeedsF32, NeedsF64};
  if (!NeedsF32 && !NeedsF64) {
    return Imports;
  }
  if (Builder.NumFunctions() != Builder.FunctionImportCount()) {
    std::fprintf(stderr, "SSE FMA scalar imports must be registered before Wasm adapters\n");
    return std::nullopt;
  }

  const uint32_t Type = Builder.GetOrAddType({{ValType::I64, ValType::I32, ValType::I64, ValType::I64, ValType::I64}, {ValType::I64}});
  const char* Names[2][2] {
    {"WafexSSEFMA32Bits", "WafexSSEFMA32Flags"},
    {"WafexSSEFMA64Bits", "WafexSSEFMA64Flags"},
  };
  for (size_t Index = 0; Index < Needed.size(); ++Index) {
    if (!Needed[Index]) {
      continue;
    }
    Imports.Bits[Index] = Builder.TryImportFunction("env", Names[Index][0], Type);
    Imports.Flags[Index] = Builder.TryImportFunction("env", Names[Index][1], Type);
    if (!Imports.Bits[Index] || !Imports.Flags[Index]) {
      std::fprintf(stderr, "failed to import scalar SSE FMA bit/flag helpers for %u-bit lanes\n", Index == 0 ? 32 : 64);
      return std::nullopt;
    }
  }
  return Imports;
}

inline bool DefineSSEFMAProbeAdapters(CodeEmitter::ModuleBuilder& Builder, const SSEFMAProbeImports& ScalarImports,
                                      FEXCore::CPU::WasmSystemImports& SystemImports) {
  using CodeEmitter::FunctionEmitter;
  using CodeEmitter::ValType;

  for (size_t Index = 0; Index < ScalarImports.Bits.size(); ++Index) {
    if (!ScalarImports.Bits[Index] && !ScalarImports.Flags[Index]) {
      continue;
    }
    if (!ScalarImports.Bits[Index] || !ScalarImports.Flags[Index]) {
      std::fprintf(stderr, "SSE FMA scalar import pair is incomplete for %u-bit lanes\n", Index == 0 ? 32 : 64);
      return false;
    }

    const uint32_t Type = Builder.GetOrAddType({{ValType::I64, ValType::I32, ValType::I64, ValType::I64, ValType::I64}, {ValType::V128}});
    const uint32_t Adapter = Builder.AddFunction(Type);
    FunctionEmitter Function {{ValType::I64, ValType::I32, ValType::I64, ValType::I64, ValType::I64}};
    Function.V128Const(std::array<uint8_t, 16> {});
    const std::array<uint32_t, 2> Helpers {*ScalarImports.Bits[Index], *ScalarImports.Flags[Index]};
    for (uint8_t Lane = 0; Lane < Helpers.size(); ++Lane) {
      for (uint32_t Parameter = 0; Parameter < 5; ++Parameter) {
        Function.LocalGet(Parameter);
      }
      Function.Call(Helpers[Lane]);
      if (!Function.I64x2ReplaceLane(Lane)) {
        std::fprintf(stderr, "failed to emit SSE FMA result/status lane %u\n", Lane);
        return false;
      }
    }
    Function.Return();
    if (!Builder.SetCodeBody(Adapter, Function.Finish())) {
      std::fprintf(stderr, "failed to install SSE FMA v128 adapter for %u-bit lanes\n", Index == 0 ? 32 : 64);
      return false;
    }

    if (Index == 0) {
      SystemImports.SSEFMA32 = Adapter;
    } else {
      SystemImports.SSEFMA64 = Adapter;
    }
  }
  return true;
}
} // namespace FEXCore::CPU::Wasm64::Probe
