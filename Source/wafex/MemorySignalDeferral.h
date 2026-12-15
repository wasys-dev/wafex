// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cstdint>

namespace FEXCore::CPU {
namespace GuestMemorySignalDeferralDetail {
#if defined(ARCHITECTURE_wasm64) || defined(__wasm64__) || defined(__wasm__)
inline constinit thread_local std::atomic<uint32_t> Depth {0};
static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "async signal deferral requires lock-free 32-bit atomics");

// Only this host thread mutates Depth; async signal dispatch on it queries
// the value. Relaxed accesses avoid an RMW on every lock, and the fences keep
// publication/removal ordered with the protected operation for the signal.
inline void Begin() noexcept {
  std::atomic_signal_fence(std::memory_order_seq_cst);
  const uint32_t Current = Depth.load(std::memory_order_relaxed);
  Depth.store(Current + 1, std::memory_order_relaxed);
  std::atomic_signal_fence(std::memory_order_seq_cst);
}

inline void End() noexcept {
  std::atomic_signal_fence(std::memory_order_seq_cst);
  const uint32_t Current = Depth.load(std::memory_order_relaxed);
  Depth.store(Current - 1, std::memory_order_relaxed);
  std::atomic_signal_fence(std::memory_order_seq_cst);
}
#else
// Native reference builds do not deliver these asynchronous guest signals.
inline void Begin() noexcept {}
inline void End() noexcept {}
#endif
} // namespace GuestMemorySignalDeferralDetail

inline bool GuestMemoryDefersAsyncSignals() noexcept {
#if defined(ARCHITECTURE_wasm64) || defined(__wasm64__) || defined(__wasm__)
  const bool Defers = GuestMemorySignalDeferralDetail::Depth.load(std::memory_order_relaxed) != 0;
  std::atomic_signal_fence(std::memory_order_seq_cst);
  return Defers;
#else
  return false;
#endif
}
} // namespace FEXCore::CPU
