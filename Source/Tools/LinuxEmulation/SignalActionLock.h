// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/LogManager.h>

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <mutex>
#include <sys/syscall.h>
#include <unistd.h>

namespace FEX::HLE {
// Signals must be blocked before taking the disposition lock: an interrupted
// registration cannot let its own signal handler recursively take that lock.
// Member destruction releases the mutex before restoring the caller's mask.
#ifndef WAFEX_SIGNAL_ACTION_LOCK_CLASS_INCLUDED
#define WAFEX_SIGNAL_ACTION_LOCK_CLASS_INCLUDED

class WasmSignalActionLock final {
  class HostMask final {
  public:
    HostMask() {
      const uint64_t All = ~uint64_t {0};
      const long Result = ::syscall(static_cast<long>(SYS_rt_sigprocmask), static_cast<long>(SIG_BLOCK),
                                    static_cast<long>(reinterpret_cast<uintptr_t>(&All)),
                                    static_cast<long>(reinterpret_cast<uintptr_t>(&Previous)), 8L, 0L, 0L);
      if (Result == -1) {
        ERROR_AND_DIE_FMT("Failed to block Wasm signals before action lock: errno={}", errno);
      }
    }
    ~HostMask() {
      const long Result = ::syscall(static_cast<long>(SYS_rt_sigprocmask), static_cast<long>(SIG_SETMASK),
                                    static_cast<long>(reinterpret_cast<uintptr_t>(&Previous)), 0L, 8L, 0L, 0L);
      if (Result == -1) {
        ERROR_AND_DIE_FMT("Failed to restore Wasm signals after action lock: errno={}", errno);
      }
    }

    HostMask(const HostMask&) = delete;
    HostMask& operator=(const HostMask&) = delete;

  private:
    uint64_t Previous {};
  };

public:
  explicit WasmSignalActionLock(std::mutex& Mutex)
    : Mask {}
    , Lock {Mutex} {}

  WasmSignalActionLock(const WasmSignalActionLock&) = delete;
  WasmSignalActionLock& operator=(const WasmSignalActionLock&) = delete;

private:
  HostMask Mask;
  std::lock_guard<std::mutex> Lock;
};

#endif // WAFEX_SIGNAL_ACTION_LOCK_CLASS_INCLUDED
} // namespace FEX::HLE
