// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/GuestArch.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace Wafex::GuestIR {

struct IRPassTelemetry {
  uint32_t PreBlockCount {0};
  uint32_t PostBlockCount {0};
  uint32_t PreSubNZCVCount {0};
  uint32_t PostSubNZCVCount {0};
  uint32_t PreAddWithFlagsCount {0};
  uint32_t PostAddWithFlagsCount {0};
  uint32_t PreNZCVSelectCount {0};
  uint32_t PostNZCVSelectCount {0};
  uint32_t PreLoadContextCount {0};
  uint32_t PostLoadContextCount {0};
  uint32_t PreTotalOps {0};
  uint32_t PostTotalOps {0};
  bool PostRA {false};
};

struct GuestIRCompileResult {
  bool Success {false};
  std::string Error;
  FEXCore::GuestArch Arch {FEXCore::GuestArch::Unknown};
  uint64_t EntryPC {0};
  uint32_t DecodedInstructions {0};
  std::vector<uint8_t> WasmModuleBytes;
  IRPassTelemetry Telemetry {};
};

// Unified Guest -> FEXCore::IR -> PassManager (ConfigureWasmPasses + RA) -> CompileWasm64IR compiler.
class GuestIRCompiler {
public:
  GuestIRCompiler();
  ~GuestIRCompiler();

  GuestIRCompiler(const GuestIRCompiler&) = delete;
  GuestIRCompiler& operator=(const GuestIRCompiler&) = delete;

  GuestIRCompileResult CompileRegion(
      FEXCore::GuestArch Arch,
      const uint8_t* Code,
      size_t CodeSize,
      uint64_t BasePC,
      uint64_t EntryPC,
      uint32_t MaxInstructions = 256,
      bool IsThumb = false,
      uint64_t MemoryPages = 4,
      bool EnableTailChaining = false);

private:
  struct Impl;
  std::unique_ptr<Impl> Impl_;
};

} // namespace Wafex::GuestIR
