// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSyscallUserDispatch.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <mutex>
#include <unordered_map>

namespace {

constexpr uint64_t kPrSysDispatchOff = 0;
constexpr uint64_t kPrSysDispatchOn = 1;
constexpr uint8_t kSyscallDispatchFilterAllow = 0;

struct SyscallUserDispatchState {
  bool Enabled {false};
  uint64_t Offset {0};
  uint64_t Length {0};
  uint64_t SelectorGuestAddr {0};
};

std::mutex g_sud_mutex;
std::unordered_map<const void*, SyscallUserDispatchState> g_sud_per_frame;
std::atomic<uint32_t> g_sud_enabled_frames {0};
std::atomic<uint64_t> g_sud_epoch {1};
thread_local SyscallUserDispatchState g_sud_tls_fallback {};

struct SyscallUserDispatchTlsCache {
  const void* Frame {nullptr};
  uint64_t Epoch {0};
  SyscallUserDispatchState State {};
};

thread_local SyscallUserDispatchTlsCache g_sud_tls_cache {};

SyscallUserDispatchState GetStateForFrame(const FEXCore::Core::CpuStateFrame* Frame) noexcept {
  if (__builtin_expect(!Frame, 0)) {
    return g_sud_tls_fallback;
  }
  if (__builtin_expect(g_sud_enabled_frames.load(std::memory_order_acquire) == 0, 1)) {
    return SyscallUserDispatchState {};
  }
  const uint64_t Epoch = g_sud_epoch.load(std::memory_order_acquire);
  if (__builtin_expect(g_sud_tls_cache.Frame == Frame && g_sud_tls_cache.Epoch == Epoch, 1)) {
    return g_sud_tls_cache.State;
  }
  std::lock_guard<std::mutex> Lock(g_sud_mutex);
  const auto It = g_sud_per_frame.find(Frame);
  const SyscallUserDispatchState State = (It != g_sud_per_frame.end()) ? It->second : SyscallUserDispatchState {};
  g_sud_tls_cache = {Frame, g_sud_epoch.load(std::memory_order_relaxed), State};
  return State;
}

void SetStateForFrame(const FEXCore::Core::CpuStateFrame* Frame, const SyscallUserDispatchState& State) noexcept {
  if (!Frame) {
    g_sud_tls_fallback = State;
    return;
  }
  std::lock_guard<std::mutex> Lock(g_sud_mutex);
  if (!State.Enabled) {
    if (g_sud_per_frame.erase(Frame) != 0) {
      g_sud_enabled_frames.fetch_sub(1, std::memory_order_release);
      g_sud_epoch.fetch_add(1, std::memory_order_release);
    }
  } else {
    auto [It, Inserted] = g_sud_per_frame.emplace(Frame, State);
    if (!Inserted) {
      It->second = State;
    } else {
      g_sud_enabled_frames.fetch_add(1, std::memory_order_release);
    }
    g_sud_epoch.fetch_add(1, std::memory_order_release);
  }
  g_sud_tls_cache = {Frame, g_sud_epoch.load(std::memory_order_relaxed), State};
}

} // namespace

extern "C" FEX_DEFAULT_VISIBILITY int WafexHasSyscallUserDispatchEnabled() noexcept {
  return g_sud_enabled_frames.load(std::memory_order_acquire) != 0 ? 1 : 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexSetSyscallUserDispatch64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Mode, std::uint64_t Offset,
  std::uint64_t Length, std::uint64_t SelectorGuestAddr) {
  if (Mode == kPrSysDispatchOff) {
    if (Offset != 0 || Length != 0 || SelectorGuestAddr != 0) {
      return static_cast<std::uint64_t>(-EINVAL);
    }
    SetStateForFrame(Frame, SyscallUserDispatchState {});
    return 0;
  }

  if (Mode != kPrSysDispatchOn) {
    return static_cast<std::uint64_t>(-EINVAL);
  }

  if (Length > std::numeric_limits<std::uint64_t>::max() - Offset) {
    return static_cast<std::uint64_t>(-EINVAL);
  }

  if (SelectorGuestAddr != 0) {
    if (SelectorGuestAddr > std::numeric_limits<std::uintptr_t>::max()) {
      return static_cast<std::uint64_t>(-EINVAL);
    }
    std::uint8_t SelectorProbe = 0;
    if (Wasm64CopyFromUser(
          &SelectorProbe,
          reinterpret_cast<const void*>(static_cast<std::uintptr_t>(SelectorGuestAddr)),
          sizeof(SelectorProbe)) != 0) {
      return static_cast<std::uint64_t>(-EINVAL);
    }
  }

  SetStateForFrame(Frame, SyscallUserDispatchState {true, Offset, Length, SelectorGuestAddr});
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY int WafexTrySyscallUserDispatch(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t JITPC) {
  const SyscallUserDispatchState State = GetStateForFrame(Frame);
  if (!State.Enabled) {
    return 0;
  }

  if (State.Length > 0 && JITPC >= State.Offset && JITPC < State.Offset + State.Length) {
    return 0;
  }

  if (State.SelectorGuestAddr == 0) {
    return 1;
  }

  std::uint8_t Selector = 0;
  if (Wasm64CopyFromUser(
        &Selector,
        reinterpret_cast<const void*>(static_cast<std::uintptr_t>(State.SelectorGuestAddr)),
        sizeof(Selector)) != 0) {
    return 1;
  }

  return (Selector == kSyscallDispatchFilterAllow) ? 0 : 1;
}

extern "C" FEX_DEFAULT_VISIBILITY void WafexClearSyscallUserDispatchForThread(
  FEXCore::Core::CpuStateFrame* Frame) {
  SetStateForFrame(Frame, SyscallUserDispatchState {});
}

FEX_DEFAULT_VISIBILITY const std::atomic<std::uint32_t>* WafexGetSyscallUserDispatchFlagPtr() noexcept {
  return &g_sud_enabled_frames;
}

extern "C" FEX_DEFAULT_VISIBILITY void WafexResetSUDThreadState() noexcept {
  g_sud_tls_fallback = {};
  g_sud_tls_cache = {};
}
