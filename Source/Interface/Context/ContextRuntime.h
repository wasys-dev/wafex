// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Context/Context.h"

#if defined(ARCHITECTURE_wasm64)
#include "Interface/Core/CodeManager.h"
#include "Interface/Utils/LinuxModuleTransport.h"
#include "FEXWasm/RuntimeImports.h"

namespace FEXCore::Context {
struct ContextImpl::WasmThreadRuntime {
  static CPU::BatchModuleCodeManager::Config MakeConfig(CPU::LinuxModuleTransport& Transport) {
    auto Config = Transport.MakeCodeManagerConfig();
    CPU::AddWasmRuntimeImports(Config);
    return Config;
  }

  CPU::LinuxModuleTransport Transport {{FEX_WASM_MAX_MEMORY_PAGES}};
  CPU::BatchModuleCodeManager Manager {MakeConfig(Transport)};
  // Match both address and handle so invalidation/recompilation cannot make a
  // normal multi-instruction block eligible for a later single-step request.
  fextl::unordered_map<uint64_t, uint64_t> SingleStepBlocks;
};
} // namespace FEXCore::Context
#endif
