// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestInProcessExec.h"

#include "Interface/Core/Runtime/FlattenedSignal.h"
#include "Interface/Core/GeneratedCodeFork.h"
#include "Tools/LinuxEmulation/GuestAIO.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Tools/LinuxEmulation/GuestSyscallUserDispatch.h"
#include "Interface/Core/Runtime/GuestThreadSegments.h"
#include "Tools/LinuxEmulation/WasmThreadPool.h"
#include "LinuxSyscalls/SignalDelegator.h"
#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/Allocator.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include "Tools/LinuxEmulation/SyscallSoundnessValidation.h"
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

namespace FEX::HLE {
namespace {
std::atomic<WasmInProcessExecHandlerFn> ActiveInProcessExecHandler {nullptr};

struct LinuxDirent64 {
  std::uint64_t d_ino;
  std::int64_t d_off;
  std::uint16_t d_reclen;
  std::uint8_t d_type;
  char d_name[];
};

bool ParseDecimalFD(const char* Name, int& OutFD) noexcept {
  if (!Name || *Name == '\0') {
    return false;
  }
  long Val = 0;
  for (const char* P = Name; *P != '\0'; ++P) {
    if (*P < '0' || *P > '9') {
      return false;
    }
    Val = Val * 10 + (*P - '0');
    if (Val > 1'000'000) {
      return false;
    }
  }
  OutFD = static_cast<int>(Val);
  return true;
}

void ResetGuestSignalHandlersForExec(SignalDelegator& Delegator) noexcept {
  for (int Signal = 1; Signal <= static_cast<int>(SignalDelegator::MAX_SIGNALS); ++Signal) {
    if (Signal == SIGKILL || Signal == SIGSTOP) {
      continue;
    }
    GuestSigAction OldAction {};
    if (Delegator.RegisterGuestSignalHandler(Signal, nullptr, &OldAction) != 0) {
      std::_Exit(EXIT_FAILURE);
    }
    const auto OldDisposition = OldAction.sigaction_handler.handler;
    const auto Disposition = OldDisposition == SIG_IGN ? SIG_IGN : SIG_DFL;
    if (OldDisposition == Disposition && !OldAction.sa_flags && !OldAction.restorer && !OldAction.sa_mask.Val) {
      continue;
    }
    GuestSigAction Action {};
    Action.sigaction_handler.handler = Disposition;
    if (Delegator.RegisterGuestSignalHandler(Signal, &Action, nullptr) != 0) {
      std::_Exit(EXIT_FAILURE);
    }
  }
}
} // namespace

void SetWasmInProcessExecHandler(WasmInProcessExecHandlerFn Handler) noexcept {
  ActiveInProcessExecHandler.store(Handler, std::memory_order_release);
}

std::optional<std::uint64_t> TryWasmInProcessExec(FEXCore::Core::CpuStateFrame* Frame,
                                                  const WasmInProcessExecRequest& Request) {
  const auto Handler = ActiveInProcessExecHandler.load(std::memory_order_acquire);
  if (!Handler) {
    return std::nullopt;
  }
  return Handler(Frame, Request);
}

void CloseWasmCloexecGuestFDs(std::span<const int> ProtectedFDs) noexcept {
  const int DirFD = ::open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (DirFD < 0) {
    return;
  }

  std::vector<int> ToClose;
  ToClose.reserve(16);
  char Buf[4096];
  for (;;) {
    errno = 0;
    const long NRead = ::syscall(SYS_getdents64, DirFD, Buf, sizeof(Buf));
    if (NRead < 0 && errno == EINTR) {
      continue;
    }
    if (!FEX::HLE::IsValidGetdentsReadResult(NRead, sizeof(Buf))) {
      break;
    }
    for (long Pos = 0; Pos < NRead;) {
      const long Remaining = NRead - Pos;
      if (Remaining < static_cast<long>(offsetof(LinuxDirent64, d_name) + 1)) {
        break;
      }
      const auto* Entry = reinterpret_cast<const LinuxDirent64*>(Buf + Pos);
      if (!FEX::HLE::IsValidDirent64RecLen(Entry->d_reclen, static_cast<std::size_t>(Remaining), offsetof(LinuxDirent64, d_name) + 1)) {
        break;
      }
      int FD = -1;
      if (ParseDecimalFD(Entry->d_name, FD) && FD != DirFD) {
        const bool Protected = std::find(ProtectedFDs.begin(), ProtectedFDs.end(), FD) != ProtectedFDs.end();
        if (!Protected) {
          const int Flags = ::fcntl(FD, F_GETFD);
          if (Flags >= 0 && (Flags & FD_CLOEXEC) != 0) {
            ToClose.push_back(FD);
          }
        }
      }
      Pos += Entry->d_reclen;
    }
  }
  ::close(DirFD);

  for (int FD : ToClose) {
    ::close(FD);
  }
}

void ResetWasmGuestStateForExec(SyscallHandler* Handler, ThreadStateObject* ThreadObject,
                                FEXCore::Core::CpuStateFrame* Frame) noexcept {
  ResetWasmGuestStateForExecWithCacheMode(Handler, ThreadObject, Frame, false);
}

void ResetWasmGuestStateForExecWithCacheMode(SyscallHandler* Handler, ThreadStateObject* ThreadObject,
                                             FEXCore::Core::CpuStateFrame* Frame,
                                             bool PreserveCodeCache) noexcept {
  if (!Handler || !ThreadObject || !Frame || !Frame->Thread) {
    std::_Exit(EXIT_FAILURE);
  }

  WafexDrainThreadPoolForFork();
  WafexResetAIOAfterFork();
  WafexClearSyscallUserDispatchForThread(Frame);

  if (auto* Delegator = Handler->GetSignalDelegator()) {
    ResetGuestSignalHandlersForExec(*Delegator);
    stack_t Disabled {};
    Disabled.ss_flags = SS_DISABLE;
    (void)Delegator->RegisterGuestSigAltStack(ThreadObject, &Disabled, nullptr);
  }

  ThreadObject->SignalInfo.DeferredSignalFrames.clear();
  FEX::HLE::ClearWasmFlattenedSignals();

  ThreadObject->ThreadInfo.set_child_tid = nullptr;
  ThreadObject->ThreadInfo.clear_child_tid = nullptr;
  ThreadObject->ThreadInfo.robust_list_head = 0;
  ThreadObject->ThreadInfo.WasmRobustListWordSize = Handler->Is64BitMode() ? sizeof(std::uint64_t) : sizeof(std::uint32_t);

  std::memset(ThreadObject->gdt, 0, sizeof(ThreadObject->gdt));
  if (ThreadObject->ldt_entries != nullptr) {
    if (ThreadObject->ldt_entry_count > 0) {
      FEXCore::Allocator::munmap(ThreadObject->ldt_entries,
                                 ThreadObject->ldt_entry_count * SyscallHandler::LDT_ENTRY_SIZE);
    }
    ThreadObject->ldt_entries = nullptr;
    ThreadObject->ldt_entry_count = 0;
  }

  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Frame->Thread);
    Handler->VMATracking.DeleteVMARange(Frame->Thread->CTX, 0, SyscallHandler::TASK_MAX_64BIT);
    Handler->VMATracking.FlushPendingResourceDeletions();
  }

  if (Frame->WasmAddressSpace) {
    (void)Frame->WasmAddressSpace->ResetForExec(PreserveCodeCache);
  }
  if (!FEXCore::CPU::ResetWasmGeneratedCodeForExec(Frame->Thread, PreserveCodeCache)) {
    std::_Exit(EXIT_FAILURE);
  }

  const std::uint64_t SavedL1Pointer = Frame->State.L1Pointer;
  const std::uint64_t SavedL1Mask = Frame->State.L1Mask;
  const std::uint64_t SavedCallRetSP = Frame->State.callret_sp;
  auto* const SavedGDT = Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT];
  auto* const SavedLDT = &ThreadObject->gdt[0];
  const std::uint32_t SavedGuestArchTag = Frame->State.GuestExt.GuestArchTag;
  const std::uint32_t SavedModeFlags = Frame->State.GuestExt.ModeFlags;
  const FEXCore::Core::CPUState FreshState {};
  std::memcpy(&Frame->State, &FreshState, sizeof(FreshState));
  Frame->State.L1Pointer = SavedL1Pointer;
  Frame->State.L1Mask = SavedL1Mask;
  Frame->State.callret_sp = SavedCallRetSP;
  Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = SavedGDT;
  Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = SavedLDT;
  Frame->State.GuestExt.GuestArchTag = SavedGuestArchTag;
  Frame->State.GuestExt.ModeFlags = SavedModeFlags;
  Frame->State.DeferredSignalRefCount.Store(0);
  WafexInitializeThreadSegments(Frame, ThreadObject, false, Handler->Is64BitMode());

  Frame->SynchronousFaultData = {};
  Frame->WasmMemoryFaultAddress = 0;
}

} // namespace FEX::HLE
