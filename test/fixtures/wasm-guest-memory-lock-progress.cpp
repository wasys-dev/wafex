// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestMemoryCache.h"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

namespace {
constexpr unsigned TimeoutMilliseconds = 5000;
std::atomic<bool> WaiterReady {false};
std::atomic<bool> WriterUnlockReported {false};
std::atomic<int> WaiterResult {0};

template<size_t N>
void WriteLine(const char (&Line)[N]) noexcept {
  const char* Cursor = Line;
  size_t Remaining = N - 1;
  while (Remaining != 0) {
    const ssize_t Written = write(STDOUT_FILENO, Cursor, Remaining);
    if (Written > 0) {
      Cursor += Written;
      Remaining -= static_cast<size_t>(Written);
    } else if (Written < 0 && errno == EINTR) {
      continue;
    } else {
      return;
    }
  }
}

void SleepMilliseconds(long Milliseconds) noexcept {
  timespec Remaining {Milliseconds / 1000, (Milliseconds % 1000) * 1000000};
  while (nanosleep(&Remaining, &Remaining) != 0 && errno == EINTR) {
  }
}

bool WaitFor(const std::atomic<bool>& Value) noexcept {
  for (unsigned Attempt = 0; Attempt < TimeoutMilliseconds; ++Attempt) {
    if (Value.load(std::memory_order_acquire)) {
      return true;
    }
    SleepMilliseconds(1);
  }
  return Value.load(std::memory_order_acquire);
}

bool WaitForWaiterResult() noexcept {
  for (unsigned Attempt = 0; Attempt < TimeoutMilliseconds; ++Attempt) {
    if (WaiterResult.load(std::memory_order_acquire) != 0) {
      return true;
    }
    SleepMilliseconds(1);
  }
  return WaiterResult.load(std::memory_order_acquire) != 0;
}

int Finish(int Status) noexcept {
  // The wasm runner starts /init as PID 1; returning from PID 1 panics its kernel.
  if (getpid() == 1) {
    for (;;) {
      pause();
    }
  }
  return Status;
}

template<size_t N>
int Fail(const char (&Stage)[N]) noexcept {
  WriteLine(Stage);
  WriteLine("::vm-test::fail\n");
  return Finish(1);
}

void* ReaderThread(void*) noexcept {
  WriteLine("waiter-ready\n");
  WaiterReady.store(true, std::memory_order_release);

  FEXCore::CPU::GlobalGuestMemoryRWLock.LockRead();
  if (!WaitFor(WriterUnlockReported)) {
    FEXCore::CPU::GlobalGuestMemoryRWLock.UnlockRead();
    WaiterResult.store(-1, std::memory_order_release);
    return nullptr;
  }

  WriteLine("waiter-acquired\n");
  FEXCore::CPU::GlobalGuestMemoryRWLock.UnlockRead();
  WriteLine("waiter-released\n");
  WaiterResult.store(1, std::memory_order_release);
  return nullptr;
}
} // namespace

int main() {
  using FEXCore::CPU::GlobalGuestMemoryRWLock;
  GlobalGuestMemoryRWLock.LockWrite();
  WriteLine("writer-locked\n");

  pthread_t Reader {};
  if (pthread_create(&Reader, nullptr, ReaderThread, nullptr) != 0) {
    GlobalGuestMemoryRWLock.UnlockWrite();
    WriteLine("writer-unlocked\n");
    WriterUnlockReported.store(true, std::memory_order_release);
    return Fail("FAIL pthread-create\n");
  }

  if (!WaitFor(WaiterReady)) {
    GlobalGuestMemoryRWLock.UnlockWrite();
    WriteLine("writer-unlocked\n");
    WriterUnlockReported.store(true, std::memory_order_release);
    return Fail("FAIL waiter-ready-timeout\n");
  }

  // Keep the writer locked while the waiter reaches LockRead, then yield the CPU.
  SleepMilliseconds(50);
  GlobalGuestMemoryRWLock.UnlockWrite();
  WriteLine("writer-unlocked\n");
  WriterUnlockReported.store(true, std::memory_order_release);

  if (!WaitForWaiterResult()) {
    return Fail("FAIL waiter-acquire-timeout\n");
  }

  if (pthread_join(Reader, nullptr) != 0) {
    return Fail("FAIL pthread-join\n");
  }
  WriteLine("main-joined\n");

  if (WaiterResult.load(std::memory_order_acquire) != 1) {
    return Fail("FAIL waiter-unlock-report-timeout\n");
  }

  WriteLine("::vm-test::pass\n");
  return Finish(0);
}
