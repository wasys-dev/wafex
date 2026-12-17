// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/SignalSyscall.h"
#include "LinuxSyscalls/SignalDelegator.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/ThreadManager.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/LogManager.h>

#include <cerrno>
#include <cstdint>

#if !defined(ARCHITECTURE_wasm64)
#error "SignalControl.cpp is only for the wasm64 signal controller"
#endif

namespace FEX::HLE {
namespace {
  class HostErrnoRestore final {
  public:
    HostErrnoRestore() : SavedErrno {errno} {}
    HostErrnoRestore(const HostErrnoRestore&) = delete;
    HostErrnoRestore& operator=(const HostErrnoRestore&) = delete;

    ~HostErrnoRestore() {
      errno = SavedErrno;
    }

  private:
    int SavedErrno;
  };

  SyscallHandler* RequireWasmSyscallHandler(SignalDelegator* Delegator) {
    if (!_SyscallHandler || _SyscallHandler->GetSignalDelegator() != Delegator) {
      ERROR_AND_DIE_FMT("Wasm signal control requires the active syscall handler for this context");
    }
    return _SyscallHandler;
  }

  void ValidateWasmSignalSyscallState(const WasmSignals::SignalSyscallState& State) {
    constexpr unsigned long KnownFlags = WasmSignals::ValidSyscall | WasmSignals::RestartSyscall;
    if ((State.Flags & ~KnownFlags) != 0) {
      ERROR_AND_DIE_FMT("Wasm kernel signal syscall frame returned unknown flags {:#x}", State.Flags);
    }
    if ((State.Flags & WasmSignals::RestartSyscall) != 0 && (State.Flags & WasmSignals::ValidSyscall) == 0) {
      ERROR_AND_DIE_FMT("Wasm kernel signal syscall frame has restart without a valid syscall");
    }
  }

  void CancelWasmSignalSyscallRestart(WasmSignals::SignalSyscallState& State) {
    if ((State.Flags & WasmSignals::RestartSyscall) == 0) {
      return;
    }

    State.Result = -EINTR;
    State.Flags &= ~WasmSignals::RestartSyscall;
    const int FinishResult = WasmSignals::WafexSignalSyscallFinish(&State);
    if (FinishResult != 0) {
      ERROR_AND_DIE_FMT("Could not cancel the interrupted Wasm kernel syscall: {}", FinishResult);
    }
  }
} // namespace

bool SignalDelegator::HandleSignalPause(FEXCore::Core::InternalThreadState* Thread, int* SignalPtr, void* Info, void* UContext) {
  const int Signal = SignalPtr ? *SignalPtr : 0;
  HostErrnoRestore RestoreErrno;
  (void)Info;
  (void)UContext;

  if (!Thread || !Thread->CurrentFrame) {
    ERROR_AND_DIE_FMT("Wasm internal signal requires an active FEX thread and frame");
  }
  if (!CTX || Thread->CTX != CTX) {
    ERROR_AND_DIE_FMT("Wasm internal signal belongs to a different context");
  }

  auto* ThreadObject = ThreadManager::GetStateObjectFromFEXCoreThread(Thread);
  if (!ThreadObject || ThreadObject->Thread != Thread) {
    ERROR_AND_DIE_FMT("Wasm internal signal thread state is unavailable");
  }
  if (ThreadObject->SignalInfo.Delegator != this) {
    ERROR_AND_DIE_FMT("Wasm internal signal delegator does not match its FEX context");
  }
  auto* SyscallHandler = RequireWasmSyscallHandler(this);

  const SignalEvent Reason = ThreadObject->SignalReason.load(std::memory_order_acquire);
  if (Reason == SignalEvent::Nothing) {
    return false;
  }
  if (Reason == SignalEvent::Return || Reason == SignalEvent::ReturnRT) {
    ERROR_AND_DIE_FMT("Native signal-return event is invalid on the Wasm signal path");
  }
  if (Signal != SignalDelegator::SIGNAL_FOR_PAUSE) {
    ERROR_AND_DIE_FMT("Wasm control event {} arrived on signal {} instead of the internal signal",
                      static_cast<uint32_t>(Reason), Signal);
  }
  if (Reason != SignalEvent::Pause && Reason != SignalEvent::Stop) {
    ERROR_AND_DIE_FMT("Unsupported Wasm internal signal event {}", static_cast<uint32_t>(Reason));
  }

  if (FEX::HLE::WasmSignals::WafexSignalSyscallABI() != 1) {
    ERROR_AND_DIE_FMT("Wasm signal syscall ABI v1 is unavailable");
  }

  FEX::HLE::WasmSignals::SignalSyscallState SyscallState {};
  const int FrameResult = FEX::HLE::WasmSignals::WafexSignalSyscallFrame(&SyscallState);
  if (FrameResult != 0) {
    ERROR_AND_DIE_FMT("Could not read the active Wasm kernel signal syscall frame: {}", FrameResult);
  }
  ValidateWasmSignalSyscallState(SyscallState);

  SignalEvent CurrentReason = Reason;
  if (CurrentReason == SignalEvent::Pause && !ThreadObject->ThreadSleeping.load(std::memory_order_acquire)) {
    // Wait in the real host signal callback while its kernel signal frame is
    // still active. The blocking syscall's restart decision is left intact if
    // Run clears Pause; Stop wakes this wait and cancels that restart below.
    while (CurrentReason == SignalEvent::Pause) {
      SyscallHandler->TM.SleepThread(CTX, Thread->CurrentFrame);
      CurrentReason = ThreadObject->SignalReason.load(std::memory_order_acquire);
      if (CurrentReason == SignalEvent::Return || CurrentReason == SignalEvent::ReturnRT) {
        ERROR_AND_DIE_FMT("Native signal-return event is invalid on the Wasm signal path");
      }
      if (CurrentReason != SignalEvent::Nothing && CurrentReason != SignalEvent::Pause && CurrentReason != SignalEvent::Stop) {
        ERROR_AND_DIE_FMT("Unsupported Wasm internal signal event {}", static_cast<uint32_t>(CurrentReason));
      }
    }
  }

  // A queued Pause must wait here when no dispatcher boundary has already put
  // this thread to sleep. Only Stop cancels a pending kernel restart; a normal
  // Run preserves the kernel's original restart decision.
  if (CurrentReason == SignalEvent::Stop) {
    CancelWasmSignalSyscallRestart(SyscallState);
  }

  // Preserve Pause/Stop for the dispatcher boundary. In particular, this
  // callback never edits host PC/SP or consumes a stop event.
  return true;
}

bool SignalDelegator::CheckWasmPendingSignals(FEXCore::Core::InternalThreadState* Thread) {
  if (!Thread || !Thread->CurrentFrame) {
    ERROR_AND_DIE_FMT("Wasm signal check requires an active FEX thread and frame");
  }
  if (!CTX || Thread->CTX != CTX) {
    ERROR_AND_DIE_FMT("Wasm signal check belongs to a different context");
  }

  auto* ThreadObject = ThreadManager::GetStateObjectFromFEXCoreThread(Thread);
  if (!ThreadObject || ThreadObject->Thread != Thread) {
    ERROR_AND_DIE_FMT("Wasm signal thread state is unavailable");
  }
  if (ThreadObject->SignalInfo.Delegator != this) {
    ERROR_AND_DIE_FMT("Wasm signal delegator does not match its FEX context");
  }
  auto* SyscallHandler = RequireWasmSyscallHandler(this);

  if (ThreadObject->SignalReason.load(std::memory_order_acquire) == SignalEvent::Nothing &&
      ThreadObject->SignalInfo.DeferredSignalFrames.empty()) {
    return true;
  }

  HostErrnoRestore RestoreErrno;

  auto LoadReason = [&]() { return ThreadObject->SignalReason.load(std::memory_order_acquire); };
  auto ValidateReason = [](SignalEvent Reason) {
    if (Reason == SignalEvent::Return || Reason == SignalEvent::ReturnRT) {
      ERROR_AND_DIE_FMT("Native signal-return event is invalid on the Wasm signal path");
    }
    if (Reason != SignalEvent::Nothing && Reason != SignalEvent::Pause && Reason != SignalEvent::Stop) {
      ERROR_AND_DIE_FMT("Unsupported Wasm signal event {}", static_cast<uint32_t>(Reason));
    }
  };

  bool DrainedDeferredSignals = false;
  for (;;) {
    SignalEvent Reason = LoadReason();
    ValidateReason(Reason);
    if (Reason == SignalEvent::Stop) {
      return false;
    }

    // Keep Pause published while sleeping. The resume path clears it with an
    // atomic transition and notifies ThreadPaused; a concurrent Stop therefore
    // remains visible and a newer Pause is not consumed by this waiter.
    if (Reason == SignalEvent::Pause) {
      SyscallHandler->TM.SleepThread(CTX, Thread->CurrentFrame);
      continue;
    }

    if (DrainedDeferredSignals) {
      // The last load observed Nothing. In particular, a Pause raised by a
      // deferred guest handler has been cleared by the external Run path.
      return true;
    }

    // Drain once per dispatch boundary. A deferred guest handler can publish
    // Pause or Stop synchronously; loop back to handle that event before the
    // dispatcher starts another guest block, without recursively draining.
    DrainedDeferredSignals = true;
    DrainWasmDeferredSignals(ThreadObject);
  }
}
} // namespace FEX::HLE
