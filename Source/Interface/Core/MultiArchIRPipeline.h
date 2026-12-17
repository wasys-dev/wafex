// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/GuestArch.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace Wafex::MultiArch::IRFrontend {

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

struct MultiArchIRCompileResult {
  bool Success {false};
  std::string Error;
  FEXCore::GuestArch Arch {FEXCore::GuestArch::Unknown};
  uint64_t EntryPC {0};
  uint32_t DecodedInstructions {0};
  std::vector<uint8_t> WasmModuleBytes;
  IRPassTelemetry Telemetry {};
};

// Unified MultiArch -> FEXCore::IR -> PassManager (ConfigureWasmPasses + RA) -> CompileWasm64IR compiler.
class MultiArchIRCompiler {
public:
  MultiArchIRCompiler();
  ~MultiArchIRCompiler();

  MultiArchIRCompiler(const MultiArchIRCompiler&) = delete;
  MultiArchIRCompiler& operator=(const MultiArchIRCompiler&) = delete;

  MultiArchIRCompileResult CompileRegion(
      FEXCore::GuestArch Arch,
      const uint8_t* Code,
      size_t CodeSize,
      uint64_t BasePC,
      uint64_t EntryPC,
      uint32_t MaxInstructions = 256,
      bool IsThumb = false,
      uint64_t MemoryPages = 4);

private:
  struct Impl;
  std::unique_ptr<Impl> Impl_;
};

} // namespace Wafex::MultiArch::IRFrontend
