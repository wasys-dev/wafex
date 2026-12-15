// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <time.h>

namespace FEXCore::CPU {

enum class WasmMemoryHelperKind : uint8_t {
  ScalarLoad,
  VectorLoad,
  ScalarStore,
  VectorStore,
  Count,
};

struct WasmMemoryHelperProfile {
  uint64_t SampleSequence {};
  uint64_t EntryCount {};
  uint64_t FastReturnCount {};
  uint64_t SlowPathCount {};
  uint64_t FastPathElapsedNs {};
  uint64_t FastPathSampleCount {};
  uint64_t SlowPathElapsedNs {};
  uint64_t SlowPathSampleCount {};
};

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
  std::array<WasmMemoryHelperProfile, static_cast<std::size_t>(WasmMemoryHelperKind::Count)> MemoryHelpers {};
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

inline constexpr uint64_t FEXWasmMemoryHelperSampleEvery = 1024;

struct WasmMemoryHelperSample {
  WasmThreadFrameProfile* Profile {};
  WasmMemoryHelperKind Kind {};
  uint64_t StartNs {};
  bool Sampled {};
};

inline WasmMemoryHelperSample FEXWasmBeginMemoryHelperProfile(WasmThreadFrameProfile& Profile,
                                                              WasmMemoryHelperKind Kind) noexcept {
  auto& Helper = Profile.MemoryHelpers[static_cast<std::size_t>(Kind)];
  ++Helper.EntryCount;
  const bool Sampled = (++Helper.SampleSequence % FEXWasmMemoryHelperSampleEvery) == 0;
  return {&Profile, Kind, Sampled ? FEXWasmMonotonicNs() : 0, Sampled};
}

inline void FEXWasmRecordMemoryHelperFastReturn(const WasmMemoryHelperSample& Sample) noexcept {
  auto& Helper = Sample.Profile->MemoryHelpers[static_cast<std::size_t>(Sample.Kind)];
  ++Helper.FastReturnCount;
  if (Sample.Sampled) {
    Helper.FastPathElapsedNs += FEXWasmMonotonicNs() - Sample.StartNs;
    ++Helper.FastPathSampleCount;
  }
}

inline void FEXWasmBeginMemoryHelperSlowPath(const WasmMemoryHelperSample& Sample) noexcept {
  ++Sample.Profile->MemoryHelpers[static_cast<std::size_t>(Sample.Kind)].SlowPathCount;
}

inline void FEXWasmFinishMemoryHelperSlowPath(const WasmMemoryHelperSample& Sample) noexcept {
  if (Sample.Sampled) {
    auto& Helper = Sample.Profile->MemoryHelpers[static_cast<std::size_t>(Sample.Kind)];
    Helper.SlowPathElapsedNs += FEXWasmMonotonicNs() - Sample.StartNs;
    ++Helper.SlowPathSampleCount;
  }
}

} // namespace FEXCore::CPU
