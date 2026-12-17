// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Helpers/SSEFloat.h"
#include "Tools/WasmIRProbe/SoftFloatQuery.h"

namespace FEXCore::CPU::Wasm64::Probe {
struct SSEFloatProbeImports {
  std::array<std::optional<uint32_t>, 2> Low;
  std::array<std::optional<uint32_t>, 2> High;
};

inline int RunSSEFloatQuery(int argc, char** argv) {
  uint64_t Width {}, Operation {}, MXCSR {}, Left {}, Right {};
  if (argc != 7 || !Detail::ParseUnsigned(argv[2], Width) || (Width != 32 && Width != 64) ||
      !Detail::ParseUnsigned(argv[3], Operation) || Operation > static_cast<uint32_t>(WasmSSEOperation::SquareRoot) ||
      !Detail::ParseUnsigned(argv[4], MXCSR) || MXCSR > 0xffff ||
      !Detail::ParseUnsigned(argv[5], Left) || !Detail::ParseUnsigned(argv[6], Right)) {
    std::fprintf(stderr, "SSE query requires width, operation, MXCSR and two operand bit patterns\n");
    return 2;
  }
  FEXCore::Core::InternalThreadState Thread {};
  FEXCore::Core::CpuStateFrame Frame {};
  Frame.Thread = &Thread;
  Frame.State.mxcsr = static_cast<uint32_t>(MXCSR);
  const WasmSSEResult Result = Width == 32 ? WafexSSEFloat32(&Frame, Operation, Left, Right)
                                         : WafexSSEFloat64(&Frame, Operation, Left, Right);
  const auto Words = std::bit_cast<std::array<uint64_t, 2>>(Result);
  std::printf("{\"result\":\"0x%016" PRIx64 "\",\"flags\":%" PRIu64 ",\"mxcsr\":%u}\n",
              Words[0], Words[1], Frame.State.mxcsr);
  return 0;
}

inline std::optional<SSEFloatProbeImports> ImportSSEFloatScalars(CodeEmitter::ModuleBuilder& Builder, bool Float32, bool Float64) {
  using CodeEmitter::ValType;
  SSEFloatProbeImports Imports;
  const uint32_t Type = Builder.GetOrAddType({{ValType::I64, ValType::I32, ValType::I64, ValType::I64}, {ValType::I64}});
  const std::array<bool, 2> Needed {Float32, Float64};
  const char* Names[2][2] {{"WafexSSEFloat32Low", "WafexSSEFloat32High"},
                          {"WafexSSEFloat64Low", "WafexSSEFloat64High"}};
  for (size_t Index = 0; Index < Needed.size(); ++Index) {
    if (!Needed[Index]) continue;
    Imports.Low[Index] = Builder.TryImportFunction("env", Names[Index][0], Type);
    Imports.High[Index] = Builder.TryImportFunction("env", Names[Index][1], Type);
    if (!Imports.Low[Index] || !Imports.High[Index]) return {};
  }
  return Imports;
}

inline bool DefineSSEFloatAdapters(CodeEmitter::ModuleBuilder& Builder, const SSEFloatProbeImports& Scalar,
                                    WasmSystemImports& Imports) {
  using CodeEmitter::ValType;
  for (size_t Index = 0; Index < Scalar.Low.size(); ++Index) {
    if (!Scalar.Low[Index]) continue;
    if (!Scalar.High[Index]) return false;
    const uint32_t Type = Builder.GetOrAddType({{ValType::I64, ValType::I32, ValType::I64, ValType::I64}, {ValType::V128}});
    const uint32_t Adapter = Builder.AddFunction(Type);
    CodeEmitter::FunctionEmitter Function {{ValType::I64, ValType::I32, ValType::I64, ValType::I64}};
    Function.V128Const(std::array<uint8_t, 16> {});
    const std::array<uint32_t, 2> Helpers {*Scalar.Low[Index], *Scalar.High[Index]};
    for (uint8_t Lane = 0; Lane < Helpers.size(); ++Lane) {
      for (uint32_t Parameter = 0; Parameter < 4; ++Parameter) Function.LocalGet(Parameter);
      Function.Call(Helpers[Lane]);
      if (!Function.I64x2ReplaceLane(Lane)) return false;
    }
    Function.Return();
    if (!Builder.SetCodeBody(Adapter, Function.Finish())) return false;
    if (Index == 0) Imports.SSEFloat32 = Adapter;
    else Imports.SSEFloat64 = Adapter;
  }
  return true;
}
}
