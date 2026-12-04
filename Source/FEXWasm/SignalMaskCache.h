// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <optional>

namespace FEX::HLE {

/**
 * Per-thread host signal mask cache supporting safe lazy user-space masking.
 *
 * When every signal bit differing between the desired host mask and the
 * currently applied kernel mask has an installed host signal handler,
 * `ApplyLazy` skips `SYS_rt_sigprocmask` and records a deferred mask that can
 * be flushed lazily before leaving user-space/HLE boundaries via
 * `FlushDeferred`.
 */
struct SignalMaskCacheStats final {
  uint64_t LazySkippedCount {};
  uint64_t StrictAppliedCount {};
  uint64_t LazyAppliedCount {};
  uint64_t FlushCount {};
  uint64_t UncoveredMaskBits {};
};

struct SignalMaskCache final {
  std::optional<uint64_t> AppliedHostMask {};
  uint64_t DesiredHostMask {};
  bool HasDeferredHostMask {false};

  bool ShouldApplyStrict(uint64_t HostMask, SignalMaskCacheStats* Stats = nullptr) noexcept {
    if (AppliedHostMask.has_value() && *AppliedHostMask == HostMask) {
      DesiredHostMask = HostMask;
      HasDeferredHostMask = false;
      return false;
    }
    if (Stats != nullptr) {
      Stats->StrictAppliedCount += 1;
    }
    return true;
  }

  bool ShouldApplyLazy(uint64_t HostMask, uint64_t InstalledHostHandlerMask,
                       SignalMaskCacheStats* Stats = nullptr) noexcept {
    if (AppliedHostMask.has_value()) {
      if (*AppliedHostMask == HostMask) {
        DesiredHostMask = HostMask;
        HasDeferredHostMask = false;
        if (Stats != nullptr) {
          Stats->LazySkippedCount += 1;
        }
        return false;
      }
      const uint64_t DiffMask = HostMask ^ *AppliedHostMask;
      const uint64_t Uncovered = DiffMask & ~InstalledHostHandlerMask;
      if (Uncovered == 0) {
        DesiredHostMask = HostMask;
        HasDeferredHostMask = true;
        if (Stats != nullptr) {
          Stats->LazySkippedCount += 1;
        }
        return false;
      }
      if (Stats != nullptr) {
        Stats->UncoveredMaskBits |= Uncovered;
      }
    }
    if (Stats != nullptr) {
      Stats->LazyAppliedCount += 1;
    }
    return true;
  }

  std::optional<uint64_t> TakeDeferredMaskToFlush(SignalMaskCacheStats* Stats = nullptr) noexcept {
    if (!HasDeferredHostMask) {
      return std::nullopt;
    }
    if (AppliedHostMask.has_value() && *AppliedHostMask == DesiredHostMask) {
      HasDeferredHostMask = false;
      return std::nullopt;
    }
    if (Stats != nullptr) {
      Stats->FlushCount += 1;
    }
    return DesiredHostMask;
  }

  void NoteApplied(uint64_t HostMask) noexcept {
    AppliedHostMask = HostMask;
    DesiredHostMask = HostMask;
    HasDeferredHostMask = false;
  }

  void Invalidate() noexcept {
    AppliedHostMask.reset();
    DesiredHostMask = 0;
    HasDeferredHostMask = false;
  }
};

} // namespace FEX::HLE
