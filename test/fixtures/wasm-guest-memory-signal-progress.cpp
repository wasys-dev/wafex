// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Interface/Core/Runtime/MemorySignalDeferral.h"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#if !defined(ARCHITECTURE_wasm64) && !defined(__wasm64__) && !defined(__wasm__)
#  error "compile with the private Wasm guest architecture enabled"
#endif

namespace {
constexpr unsigned TimeoutMilliseconds = 5000;
constexpr std::uint32_t ExpectedGuestWord = 0x5349474E;

static_assert(std::atomic<int>::is_always_lock_free);
std::atomic<int> WriterDone {0};
std::atomic<int> HandlerCalls {0};
std::atomic<int> HandlerDone {0};
std::atomic<int> DeferredSignal {0};
std::atomic<int> UnsafeSignal {0};
std::atomic<int> DeferredActions {0};
std::uint32_t GuestWord {};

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

template<typename Predicate>
bool WaitFor(Predicate&& Ready) noexcept {
  for (unsigned Attempt = 0; Attempt < TimeoutMilliseconds; ++Attempt) {
    if (Ready()) {
      return true;
    }
    SleepMilliseconds(1);
  }
  return Ready();
}

int Finish(int Status) noexcept {
  // /init is PID 1 in the wasm runner; returning from PID 1 panics its kernel.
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

void GuestMemorySignalHandler(int) noexcept {
  HandlerCalls.fetch_add(1, std::memory_order_relaxed);
  if (FEXCore::CPU::GuestMemoryDefersAsyncSignals()) {
    DeferredSignal.store(1, std::memory_order_release);
  } else {
    UnsafeSignal.store(1, std::memory_order_release);
  }
  HandlerDone.store(1, std::memory_order_release);
}

void* WriterThread(void*) noexcept {
  auto& Lock = FEXCore::CPU::GlobalGuestMemoryRWLock;
  Lock.LockWrite();
  WriteLine("WASM_SIGNAL_WRITER_ACQUIRED\n");
  Lock.UnlockWrite();
  WriteLine("WASM_SIGNAL_WRITER_RELEASED\n");

  if (!FEXCore::CPU::GuestMemoryDefersAsyncSignals() &&
      DeferredSignal.exchange(0, std::memory_order_acq_rel) == 1) {
    Lock.LockRead();
    GuestWord = ExpectedGuestWord;
    Lock.UnlockRead();
    DeferredActions.fetch_add(1, std::memory_order_release);
    WriteLine("WASM_SIGNAL_ACTION_WRITTEN\n");
  }
  WriterDone.store(1, std::memory_order_release);
  return nullptr;
}

void RestoreSignalState(const struct sigaction& PreviousAction, const sigset_t& PreviousMask) noexcept {
  (void)sigaction(SIGUSR1, &PreviousAction, nullptr);
  (void)pthread_sigmask(SIG_SETMASK, &PreviousMask, nullptr);
}

bool JoinWriterIfDone(pthread_t Writer) noexcept {
  return WaitFor([] { return WriterDone.load(std::memory_order_acquire) != 0; }) &&
         pthread_join(Writer, nullptr) == 0;
}
} // namespace

int main() {
  struct sigaction Action {};
  struct sigaction PreviousAction {};
  Action.sa_handler = GuestMemorySignalHandler;
  sigemptyset(&Action.sa_mask);
  if (sigaction(SIGUSR1, &Action, &PreviousAction) != 0) {
    return Fail("WASM_SIGNAL_FAIL=sigaction\n");
  }

  sigset_t SignalSet;
  sigset_t PreviousMask;
  sigemptyset(&SignalSet);
  sigaddset(&SignalSet, SIGUSR1);
  if (pthread_sigmask(SIG_UNBLOCK, &SignalSet, &PreviousMask) != 0) {
    (void)sigaction(SIGUSR1, &PreviousAction, nullptr);
    return Fail("WASM_SIGNAL_FAIL=unblock\n");
  }

  auto& Lock = FEXCore::CPU::GlobalGuestMemoryRWLock;
  Lock.LockRead();
  WriteLine("WASM_SIGNAL_READER_HELD\n");

  pthread_t Writer {};
  if (pthread_create(&Writer, nullptr, WriterThread, nullptr) != 0) {
    Lock.UnlockRead();
    RestoreSignalState(PreviousAction, PreviousMask);
    return Fail("WASM_SIGNAL_FAIL=pthread_create\n");
  }

  const auto WriterIsWaiting = [&]() noexcept {
    const std::uint32_t State = Lock.WriterState.load(std::memory_order_acquire);
    return (State & (FEXCore::CPU::WasmGuestMemoryRWSpinLock::WriterActiveBit |
                     FEXCore::CPU::WasmGuestMemoryRWSpinLock::WriterWaitingBit)) ==
           (FEXCore::CPU::WasmGuestMemoryRWSpinLock::WriterActiveBit |
            FEXCore::CPU::WasmGuestMemoryRWSpinLock::WriterWaitingBit);
  };
  if (!WaitFor(WriterIsWaiting)) {
    Lock.UnlockRead();
    (void)JoinWriterIfDone(Writer);
    RestoreSignalState(PreviousAction, PreviousMask);
    return Fail("WASM_SIGNAL_FAIL=writer-wait-timeout\n");
  }
  WriteLine("WASM_SIGNAL_WRITER_WAITING\n");

  if (pthread_kill(Writer, SIGUSR1) != 0) {
    Lock.UnlockRead();
    (void)JoinWriterIfDone(Writer);
    RestoreSignalState(PreviousAction, PreviousMask);
    return Fail("WASM_SIGNAL_FAIL=pthread-kill\n");
  }
  if (!WaitFor([] { return HandlerDone.load(std::memory_order_acquire) != 0; })) {
    Lock.UnlockRead();
    // A stuck handler cannot be joined; the runner tears down this failed VM.
    RestoreSignalState(PreviousAction, PreviousMask);
    return Fail("WASM_SIGNAL_FAIL=handler-timeout\n");
  }
  if (UnsafeSignal.load(std::memory_order_acquire) != 0 ||
      DeferredSignal.load(std::memory_order_acquire) != 1) {
    Lock.UnlockRead();
    (void)JoinWriterIfDone(Writer);
    RestoreSignalState(PreviousAction, PreviousMask);
    return Fail("WASM_SIGNAL_FAIL=signal-not-deferred\n");
  }
  WriteLine("WASM_SIGNAL_DEFERRED\n");
  WriteLine("WASM_SIGNAL_READ_RELEASE\n");
  Lock.UnlockRead();

  if (!WaitFor([] { return WriterDone.load(std::memory_order_acquire) != 0; })) {
    RestoreSignalState(PreviousAction, PreviousMask);
    return Fail("WASM_SIGNAL_FAIL=writer-progress-timeout\n");
  }
  if (pthread_join(Writer, nullptr) != 0) {
    RestoreSignalState(PreviousAction, PreviousMask);
    return Fail("WASM_SIGNAL_FAIL=pthread-join\n");
  }
  WriteLine("WASM_SIGNAL_WRITER_JOINED\n");

  RestoreSignalState(PreviousAction, PreviousMask);
  if (HandlerCalls.load(std::memory_order_acquire) != 1 ||
      DeferredActions.load(std::memory_order_acquire) != 1 ||
      GuestWord != ExpectedGuestWord || !Lock.IsIdle()) {
    return Fail("WASM_SIGNAL_FAIL=final-state\n");
  }

  WriteLine("::vm-test::pass\n");
  return Finish(0);
}
