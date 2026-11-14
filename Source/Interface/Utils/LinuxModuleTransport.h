// SPDX-License-Identifier: MIT
/*
$info$
tags: backend|wasm64
desc: Linux memfd/dlopen transport for one thread's generated Wasm modules.
$end_info$
*/

#pragma once

#include "Interface/Core/CodeManager.h"

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace FEXCore::CPU {

/**
 * @brief Moves CodeManager generations through the standard Linux loader.
 *
 * Each instance belongs to one guest thread/context. The profile-provided
 * memory ceiling is required because generated modules import the same
 * shared memory64 as their main module.
 */
class LinuxModuleTransport final {
public:
  struct Config {
    uint64_t MaximumMemoryPages = 0;
  };

  explicit LinuxModuleTransport(Config Config_);
  ~LinuxModuleTransport();

  LinuxModuleTransport(LinuxModuleTransport const&) = delete;
  LinuxModuleTransport& operator=(LinuxModuleTransport const&) = delete;
  LinuxModuleTransport(LinuxModuleTransport&&) = delete;
  LinuxModuleTransport& operator=(LinuxModuleTransport&&) = delete;

  /**
   * @brief Adapts this transport to the callback contract used by the code
   * manager. The returned user-data pointer is this transport instance.
   */
  BatchModuleCodeManager::Config MakeCodeManagerConfig(uint32_t BlocksPerGeneration = 128);

private:
  struct ModuleRecord {
    void* Handle = nullptr;
    std::vector<uint64_t> Slots;
    bool CloseSucceeded = false;
  };

  static bool CommitAdapter(void* UserData, uint32_t Generation, uint8_t const* ModuleBytes, size_t Size,
                            uint64_t* TableSlots, size_t FunctionCount);
  static CodeReleaseResult ReleaseAdapter(void* UserData, uint32_t Generation, uint64_t const* TableSlots,
                                          size_t FunctionCount);

  bool Commit(uint32_t Generation, uint8_t const* ModuleBytes, size_t Size, uint64_t* TableSlots,
              size_t FunctionCount);
  CodeReleaseResult Release(uint32_t Generation, uint64_t const* TableSlots, size_t FunctionCount);

  Config Cfg;
  std::unordered_map<uint32_t, ModuleRecord> Modules;
};

} // namespace FEXCore::CPU
