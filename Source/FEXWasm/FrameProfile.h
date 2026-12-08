// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <time.h>

namespace FEXCore::CPU {

struct WasmThreadFrameProfile {
  uint64_t WindowStartNs {};
  uint64_t JitNs {};
  uint64_t ThunkNs {};
  uint64_t CompileNs {};
  uint64_t PollNs {};
  uint64_t SysFutexNs {};
  uint64_t SysIpcNs {};
  uint64_t SysGuiNs {};
  uint64_t SysOtherNs {};
  uint64_t DispIters {};
  uint64_t ThunkCount {};
  uint64_t CompileCount {};
  uint64_t TailSlowCount {};
  uint64_t MemSlowLoadCount {};
  uint64_t MemSlowStoreCount {};
  uint64_t SysFutexCount {};
  uint64_t SysIpcCount {};
  uint64_t SysGuiCount {};
  uint64_t SysOtherCount {};
  uint64_t FaultCount {};
  uint32_t ReportsEmitted {};
};

inline bool FEXWasmFrameProfileEnabled() noexcept {
  static const bool Enabled = []() noexcept {
    const char* Val = std::getenv("FEX_FRAME_PROFILE");
    return Val != nullptr && Val[0] != '\0' && std::strcmp(Val, "0") != 0 &&
           std::strcmp(Val, "false") != 0 && std::strcmp(Val, "FALSE") != 0;
  }();
  return Enabled;
}

inline WasmThreadFrameProfile& FEXWasmGetThreadFrameProfile() noexcept {
  static thread_local WasmThreadFrameProfile Profile {};
  return Profile;
}

inline uint64_t FEXWasmMonotonicNs() noexcept {
  struct timespec TS {};
  clock_gettime(CLOCK_MONOTONIC, &TS);
  return static_cast<uint64_t>(TS.tv_sec) * 1'000'000'000ULL + static_cast<uint64_t>(TS.tv_nsec);
}

} // namespace FEXCore::CPU
