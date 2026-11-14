// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/JIT/IRCompiler.h"

#include <CodeEmitter/Wasm/Emitter.h>

#include <cstdio>
#include <optional>

namespace FEXCore::CPU::Wasm64::Probe {
struct SoftFloatIntegerProbeImports {
  bool ToInteger {};
  std::optional<uint32_t> ToIntegerScalar;
};

inline std::optional<SoftFloatIntegerProbeImports> ImportSoftFloatIntegerProbeScalars(CodeEmitter::ModuleBuilder& Builder, bool ToInteger) {
  using CodeEmitter::FunctionType;
  using CodeEmitter::ValType;

  SoftFloatIntegerProbeImports Imports {.ToInteger = ToInteger};
  if (!ToInteger) {
    return Imports;
  }
  if (Builder.NumFunctions() != Builder.FunctionImportCount()) {
    std::fprintf(stderr, "soft-float integer imports must be added before Wasm adapters\n");
    return std::nullopt;
  }

  const FunctionType ScalarToIntegerType {
    {ValType::I64, ValType::I32, ValType::I32, ValType::I64, ValType::I64},
    {ValType::I64},
  };
  const uint32_t TypeIndex = Builder.GetOrAddType(ScalarToIntegerType);
  Imports.ToIntegerScalar = Builder.TryImportFunction("env", "FEXWasmSoftFloatToIntegerScalar", TypeIndex);
  if (!Imports.ToIntegerScalar) {
    std::fprintf(stderr, "failed to import scalar FEXWasmSoftFloatToIntegerScalar\n");
    return std::nullopt;
  }
  return Imports;
}

inline bool DefineSoftFloatIntegerProbeAdapters(CodeEmitter::ModuleBuilder& Builder, const SoftFloatIntegerProbeImports& ScalarImports,
                                                FEXCore::CPU::WasmSystemImports& Imports) {
  using CodeEmitter::FunctionEmitter;
  using CodeEmitter::FunctionType;
  using CodeEmitter::ValType;

  if (!ScalarImports.ToInteger) {
    return true;
  }
  if (!ScalarImports.ToIntegerScalar) {
    std::fprintf(stderr, "soft-float integer scalar import set is incomplete\n");
    return false;
  }

  const FunctionType AdapterType {
    {ValType::I64, ValType::I32, ValType::I32, ValType::V128},
    {ValType::I64},
  };
  const uint32_t AdapterTypeIndex = Builder.GetOrAddType(AdapterType);
  const uint32_t Adapter = Builder.AddFunction(AdapterTypeIndex);
  FunctionEmitter Emitter {{ValType::I64, ValType::I32, ValType::I32, ValType::V128}};

  Emitter.LocalGet(0);
  Emitter.LocalGet(1);
  Emitter.LocalGet(2);
  Emitter.LocalGet(3);
  if (!Emitter.I64x2ExtractLane(0)) {
    std::fprintf(stderr, "failed to emit soft-float integer low input lane extract\n");
    return false;
  }
  Emitter.LocalGet(3);
  if (!Emitter.I64x2ExtractLane(1)) {
    std::fprintf(stderr, "failed to emit soft-float integer high input lane extract\n");
    return false;
  }
  Emitter.Call(*ScalarImports.ToIntegerScalar);
  Emitter.Return();
  if (!Builder.SetCodeBody(Adapter, Emitter.Finish())) {
    std::fprintf(stderr, "failed to install soft-float integer adapter body\n");
    return false;
  }
  Imports.SoftFloatToInteger = Adapter;
  return true;
}
} // namespace FEXCore::CPU::Wasm64::Probe
