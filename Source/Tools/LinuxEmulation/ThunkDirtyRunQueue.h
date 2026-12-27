// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace FEX::HLE::ThunkDirtyRunQueue {

using Run = std::pair<std::size_t, std::size_t>;

// Accumulates contiguous dirty byte runs into a caller-supplied vector so a
// caller holding a read lock can defer invoking the user callback until the
// lock is released.
template<typename RunVec = std::vector<Run>>
class BasicRunRecorder final {
public:
  explicit BasicRunRecorder(RunVec& Runs) noexcept
    : Runs_ {Runs} {
    Runs_.clear();
  }

  // Ends the current contiguous run so the next changed span starts a new entry.
  // Always noexcept because slots are appended eagerly on change.
  void Break() noexcept {
    Active_ = false;
  }

  // Compares [Src, Src + Len) against [HostBytes + Pos, HostBytes + Pos + Len).
  // When bytes differ, reserves/appends the run slot BEFORE modifying HostBytes
  // so HostBytes is never updated without a recorded run and allocation failure
  // returns false cleanly instead of terminating a noexcept caller.
  bool DiffAndCopy(const std::uint8_t* Src, std::uint8_t* HostBytes, std::size_t Pos, std::size_t Len) noexcept {
    if (Len == 0) {
      return true;
    }
    if (std::memcmp(Src, HostBytes + Pos, Len) == 0) {
      Active_ = false;
      return true;
    }
    if (Active_ && !Runs_.empty() && Runs_.back().first <= Pos && Pos - Runs_.back().first == Runs_.back().second) {
      Runs_.back().second += Len;
    } else {
#if defined(__cpp_exceptions)
      try {
        Runs_.emplace_back(Pos, Len);
      } catch (...) {
        return false;
      }
#else
      Runs_.emplace_back(Pos, Len);
#endif
      Active_ = true;
    }
    std::memcpy(HostBytes + Pos, Src, Len);
    return true;
  }

  RunVec& Runs() noexcept {
    return Runs_;
  }

private:
  RunVec& Runs_;
  bool Active_ {false};
};

using RunRecorder = BasicRunRecorder<std::vector<Run>>;

// Moves accumulated runs out of Cache into a local vector before invoking
// Callback, preventing iterator invalidation / use-after-free if Callback
// re-enters the caller on the same thread. Restores the backing buffer to Cache
// on exit when Cache is still empty.
template<typename CallbackFn>
void DispatchRuns(std::vector<Run>& Cache, CallbackFn&& Callback) noexcept {
  if (Cache.empty()) {
    return;
  }
  std::vector<Run> LocalRuns;
  LocalRuns.swap(Cache);
  for (const auto& [Off, Len] : LocalRuns) {
    Callback(Off, Len);
  }
  LocalRuns.clear();
  if (Cache.empty()) {
    Cache.swap(LocalRuns);
  }
}

} // namespace FEX::HLE::ThunkDirtyRunQueue
