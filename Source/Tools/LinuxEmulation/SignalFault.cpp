// SPDX-License-Identifier: MIT
#include "LinuxSyscalls/SignalDelegator.h"
#include "LinuxSyscalls/ThreadManager.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/LogManager.h>

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#if defined(ARCHITECTURE_wasm64)
#include "LinuxSyscalls/Syscalls.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestMemory.h"
#include "Tools/LinuxEmulation/GuestStackGrowth.h"
#if WAFEX_SHARED_GUEST_VFORK
#include "Tools/LinuxEmulation/GuestFork.h"
#endif

#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <shared_mutex>

namespace FEX::HLE {
void WafexNoteAppliedHostSignalMask(uint64_t Mask) noexcept;
void WafexInvalidateHostSignalMaskCache() noexcept;

namespace {
  class ScopedErrno final {
  public:
    ScopedErrno()
      : EntryErrno {errno} {}

    ScopedErrno(const ScopedErrno&) = delete;
    ScopedErrno& operator=(const ScopedErrno&) = delete;

    ~ScopedErrno() {
      errno = EntryErrno;
    }

  private:
    int EntryErrno;
  };

  class ClearSynchronousFaultOnExit final {
  public:
    explicit ClearSynchronousFaultOnExit(FEXCore::Core::CpuStateFrame* Frame)
      : Frame {Frame} {}

    ClearSynchronousFaultOnExit(const ClearSynchronousFaultOnExit&) = delete;
    ClearSynchronousFaultOnExit& operator=(const ClearSynchronousFaultOnExit&) = delete;

    void Clear() {
      Frame->SynchronousFaultData = {};
      Frame->WasmMemoryFaultAddress = 0;
      Cleared = true;
    }

    ~ClearSynchronousFaultOnExit() {
      if (!Cleared) {
        Frame->SynchronousFaultData = {};
        Frame->WasmMemoryFaultAddress = 0;
      }
    }

  private:
    FEXCore::Core::CpuStateFrame* Frame;
    bool Cleared {};
  };

  uint64_t GetContextSignalMask(const ucontext_t* Context) {
    uint64_t Mask {};
    std::memcpy(&Mask, &Context->uc_sigmask, sizeof(Mask));
    return Mask;
  }

  void SetContextSignalMask(ucontext_t* Context, uint64_t Mask) {
    std::memcpy(&Context->uc_sigmask, &Mask, sizeof(Mask));
  }

  uint64_t BlockHostSignalsAndGetMask() {
    const uint64_t AllSignals = UINT64_MAX;
    uint64_t PreviousMask {};
    const long Result = ::syscall(static_cast<long>(SYS_rt_sigprocmask), static_cast<long>(SIG_BLOCK),
                                  static_cast<long>(reinterpret_cast<uintptr_t>(&AllSignals)),
                                  static_cast<long>(reinterpret_cast<uintptr_t>(&PreviousMask)), 8L, 0L, 0L);
    if (Result < 0) {
      const int Error = errno;
      ERROR_AND_DIE_FMT("Failed to block host signals before Wasm guest-fault delivery: errno={} ({})", Error, std::strerror(Error));
    }
    WafexInvalidateHostSignalMaskCache();
    return PreviousMask;
  }

  void ApplyHostSignalMask(uint64_t Mask) {
    const long Result = ::syscall(static_cast<long>(SYS_rt_sigprocmask), static_cast<long>(SIG_SETMASK),
                                  static_cast<long>(reinterpret_cast<uintptr_t>(&Mask)), 0L, 8L, 0L, 0L);
    if (Result < 0) {
      const int Error = errno;
      ERROR_AND_DIE_FMT("Failed to apply host signal mask after Wasm guest-fault delivery: errno={} ({})", Error, std::strerror(Error));
    }
    WafexNoteAppliedHostSignalMask(Mask);
  }

  bool IsSupportedSynchronousGuestFault(int Signal) {
    return Signal == SIGFPE || Signal == SIGBUS || Signal == SIGILL || Signal == SIGSEGV || Signal == SIGTRAP;
  }

  void ClassifyInstructionFetchFault(FEXCore::Core::InternalThreadState* Thread, FEXCore::Core::CpuStateFrame* Frame) {
    auto& Fault = Frame->SynchronousFaultData;
    if (Fault.TrapNo != FEXCore::X86State::X86_TRAPNO_PF || (Fault.err_code & FEXCore::X86State::X86_PF_INSTR) == 0) {
      return;
    }

    if (_SyscallHandler == nullptr) {
      ERROR_AND_DIE_FMT("Wasm instruction-fetch fault has no syscall handler for VMA classification");
    }

    const uint64_t FaultAddress = Frame->WasmMemoryFaultAddress;
    bool IsMapped {};
    bool IsExecutable {};
    bool HasAnyPermissions {};
    {
      auto Lock = FEXCore::GuardSignalDeferringSection<std::shared_lock>(_SyscallHandler->VMATracking.Mutex, Thread);
      const auto Entry = _SyscallHandler->VMATracking.FindVMAEntry(FaultAddress);
      if (Entry != _SyscallHandler->VMATracking.VMAs.end()) {
        IsMapped = true;
        IsExecutable = Entry->second.Prot.Executable;
        HasAnyPermissions = Entry->second.Prot.All != 0;
      }
    }

    if (!IsMapped) {
      Fault.si_code = SEGV_MAPERR;
      Fault.err_code = static_cast<uint16_t>(Fault.err_code & ~FEXCore::X86State::X86_PF_PROT);
    } else if (!IsExecutable) {
      Fault.si_code = SEGV_ACCERR;
      if (HasAnyPermissions) {
        Fault.err_code = static_cast<uint16_t>(Fault.err_code | FEXCore::X86State::X86_PF_PROT);
      } else {
        // A mapped PROT_NONE range is classified as ACCERR, but hardware
        // reports P=0 because the page is not present for guest access.
        Fault.err_code = static_cast<uint16_t>(Fault.err_code & ~FEXCore::X86State::X86_PF_PROT);
      }
    }

    // An execute-protected VMA remains SIGSEGV. The address-space check only
    // classifies a file-backed range as SIGBUS after confirming execute access
    // is permitted, preserving the ordinary MAPERR/ACCERR classification above.
    if (auto* AddressSpace = Frame->WasmAddressSpace; AddressSpace != nullptr) {
      FEXCore::CPU::WasmGuestMemoryGuard Guard;
      if (AddressSpace->PermissionsEnabledLocked(Guard)) {
        const auto Check = AddressSpace->CheckLocked(FaultAddress, 1, FEXCore::CPU::WasmGuestAddressSpace::Execute, Guard);
        if (Check.Kind == FEXCore::CPU::WasmGuestAddressSpace::CheckKind::BusError) {
          Fault.Signal = SIGBUS;
          Fault.si_code = BUS_ADRERR;
          // The underlying guest mapping is present and executable. Retain
          // the user/instruction bits while clearing the protection bit.
          Fault.err_code = static_cast<uint16_t>(Fault.err_code & ~FEXCore::X86State::X86_PF_PROT);
          Frame->WasmMemoryFaultAddress = Check.Address;
        }
      }
    }
  }
} // namespace

bool SignalDelegator::HandleWasmGuestFault(FEXCore::Core::InternalThreadState* Thread) {
  ScopedErrno ErrnoScope;

  // Keep pending host signals from observing a half-constructed synthetic
  // context or mutating guest state while it is being prepared.
  const uint64_t PreviousHostMask = BlockHostSignalsAndGetMask();

  if (Thread == nullptr || Thread->CTX != CTX || Thread->CurrentFrame == nullptr) {
    ERROR_AND_DIE_FMT("Wasm guest-fault delivery received an invalid FEX thread");
  }

  auto* Frame = Thread->CurrentFrame;
  if (Frame->Thread != Thread) {
    ERROR_AND_DIE_FMT("Wasm guest-fault frame does not belong to the active FEX thread");
  }

  auto* ThreadObject = ThreadManager::GetStateObjectFromFEXCoreThread(Thread);
  if (ThreadObject == nullptr || ThreadObject->Thread != Thread || ThreadObject->SignalInfo.Delegator != this) {
    ERROR_AND_DIE_FMT("Wasm guest-fault frame has no matching Linux signal thread object");
  }

  if (!Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
    ERROR_AND_DIE_FMT("Wasm guest-fault exit is missing generated-fault metadata");
  }
  ClassifyInstructionFetchFault(Thread, Frame);
  const auto Fault = Frame->SynchronousFaultData;
  if (!IsSupportedSynchronousGuestFault(Fault.Signal)) {
    ERROR_AND_DIE_FMT("Wasm generated guest fault has unsupported signal {}", Fault.Signal);
  }

  ClearSynchronousFaultOnExit ClearFault {Frame};

#if WAFEX_SOFTWARE_MAPPINGS
  if (Fault.TrapNo == FEXCore::X86State::X86_TRAPNO_PF && Fault.Signal == SIGSEGV && Fault.si_code == SEGV_MAPERR &&
      FEX::HLE::WasmTryGrowGuestStack(Frame, _SyscallHandler, Thread, Frame->WasmMemoryFaultAddress, Fault.err_code)) {
    // The generated load/store fault has been resolved by extending the
    // matching grow-down VMA. Clear it before restoring host signals, then let
    // the dispatcher retry the same guest instruction.
    ClearFault.Clear();
    if (PreviousHostMask != UINT64_MAX) {
      ApplyHostSignalMask(PreviousHostMask);
    }
    return true;
  }
#endif

#if WAFEX_SHARED_GUEST_VFORK
  if (FEX::HLE::TryStopWasmBorrowedForkOnFault(Frame, Fault.Signal)) {
    // A borrowed child must not enter handlers owned by its suspended parent.
    // The dispatcher observes its stopped state after this safe boundary.
    ClearFault.Clear();
    if (PreviousHostMask != UINT64_MAX) {
      ApplyHostSignalMask(PreviousHostMask);
    }
    return true;
  }
#endif

  siginfo_t Info {};
  Info.si_signo = Fault.Signal;
  Info.si_code = Fault.si_code;
  const bool HasNullFaultAddress = (Fault.TrapNo == FEXCore::X86State::X86_TRAPNO_GP && Fault.Signal == SIGSEGV) ||
                                   Fault.TrapNo == FEXCore::X86State::X86_TRAPNO_NP || Fault.TrapNo == FEXCore::X86State::X86_TRAPNO_SS;
  const uint64_t FaultAddress = Fault.TrapNo == FEXCore::X86State::X86_TRAPNO_PF ? Frame->WasmMemoryFaultAddress :
                               HasNullFaultAddress ? 0 : Frame->State.rip;
  Info.si_addr = reinterpret_cast<void*>(static_cast<uintptr_t>(FaultAddress));

  // The synthetic context contains only fields consumed by signal delivery:
  // the interrupted host mask and the current host alternate-stack state.
  ucontext_t SyntheticContext {};
  SetContextSignalMask(&SyntheticContext, PreviousHostMask);
  if (::sigaltstack(nullptr, &SyntheticContext.uc_stack) == -1) {
    const int Error = errno;
    ERROR_AND_DIE_FMT("Failed to query host altstack for Wasm guest fault: errno={} ({})", Error, std::strerror(Error));
  }

  DispatchWasmGuestSignal(ThreadObject, Fault.Signal, &Info, &SyntheticContext, false);

  // Guest signal return may have changed its mask. Apply that resulting mask,
  // filtered for host-managed signals, rather than restoring the old one.
  // Clear the incoming generated-fault marker first: applying the mask may
  // immediately deliver a pending asynchronous host signal.
  ClearFault.Clear();
  ApplyHostSignalMask(GetWasmHostSignalMask(GetContextSignalMask(&SyntheticContext)));
  return true;
}
} // namespace FEX::HLE
#endif
