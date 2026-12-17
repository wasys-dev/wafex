// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestThreadTID.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestFutex.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "Tools/LinuxEmulation/WasmThreadPool.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/ThreadManager.h"
#include "LinuxSyscalls/Utils/Threads.h"

#include <FEXCore/Utils/Allocator.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
struct PendingWasmPThreadExitState {
  bool Active {};
  int Status {};
};

constinit thread_local PendingWasmPThreadExitState PendingWasmPThreadExit {};
} // namespace

namespace FEX::HLE {
int CopyGuestTID(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress, std::int32_t TID) noexcept {
  constexpr std::uint64_t MaxAddress = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
  if (Frame == nullptr || GuestAddress == 0 || GuestAddress > MaxAddress || sizeof(TID) > MaxAddress - GuestAddress) {
    return EFAULT;
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  if (Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), &TID, sizeof(TID)) != 0) {
    return EFAULT;
  }
  return 0;
}

void ClearGuestTID(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress) noexcept {
  if (CopyGuestTID(Frame, GuestAddress, 0) != 0) {
    return;
  }

  // Linux clear_child_tid uses a shared-key FUTEX_WAKE. The current Wasm
  // futex backend can reject shared-key wakeups; do not substitute PRIVATE,
  // which would falsely claim the Linux join notification semantics.
  (void)WafexGuestFutex(Frame, GuestAddress, FUTEX_WAKE, 1, 0, 0, 0);
}

bool TryPrepareWasmThreadExit(FEXCore::Core::CpuStateFrame* Frame, int Status) noexcept {
  if (Frame == nullptr || Frame->Thread == nullptr) {
    return false;
  }

  auto* ThreadObject = FEX::HLE::ThreadManager::GetStateObjectFromFEXCoreThread(Frame->Thread);
  if (ThreadObject == nullptr || ThreadObject->Thread != Frame->Thread || !ThreadObject->ExecutionThread) {
    return false;
  }

  // Wasm64 libc does not implement _longjmp; prepare pthread-backed guest
  // threads to unwind normally out of RunDispatchLoop -> InitializeThread.
  ThreadObject->WasmExiting.store(true, std::memory_order_release);
  if (ThreadObject->ThreadInfo.clear_child_tid != nullptr) {
    ClearGuestTID(Frame, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(ThreadObject->ThreadInfo.clear_child_tid)));
  }
  ThreadObject->StatusCode = Status;
  // Returning true unwinds CTX->ExecuteThread directly to its caller
  // (Thread.cpp:99 / Thread.cpp:305 / GuestFork.cpp:213), which owns
  // UninstallTLSState(Thread) immediately before TM.DestroyThread(Thread)
  // (where WafexUntrackActiveThread() is called).
  PendingWasmPThreadExit = {.Active = true, .Status = Status};
  return true;
}

extern "C" FEX_DEFAULT_VISIBILITY void WafexMaybeFinishPThreadExit(std::uint64_t StackTop) noexcept {
  if (!PendingWasmPThreadExit.Active) {
    return;
  }
  const int Status = PendingWasmPThreadExit.Status;
  PendingWasmPThreadExit = {};
  if (WafexIsCurrentThreadPooledWorker()) {
    if (FEXCore::CPU::GlobalWasmActiveThreadCount.load(std::memory_order_acquire) == 0) {
      ::syscall(static_cast<long>(SYS_exit_group), static_cast<long>(Status), 0L, 0L, 0L, 0L, 0L);
    }
    return;
  }
  FEXCore::Allocator::YesIKnowImNotSupposedToUseTheGlibcAllocator::HardDisable();
  void* StackBase =
    reinterpret_cast<void*>(static_cast<std::uintptr_t>(StackTop - FEX::LinuxEmulation::Threads::STACK_SIZE));
  FEX::LinuxEmulation::Threads::DeallocateStackObjectAndExit(StackBase, Status);
}
} // namespace FEX::HLE
