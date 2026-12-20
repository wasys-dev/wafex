// SPDX-License-Identifier: MIT
#include "LinuxSyscalls/SignalDelegator.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/ThreadManager.h"
#include "Interface/Core/Runtime/MemorySignalDeferral.h"
#include "Tools/LinuxEmulation/SignalActionLock.h"
#include "Tools/LinuxEmulation/SignalMaskCache.h"
#include "Interface/Core/Dispatcher/ZygoteInProcExit.h"
#include "Tools/LinuxEmulation/SignalSyscall.h"
#include "Tools/LinuxEmulation/SignalSyscallDecision.h"

#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Utils/CompilerDefs.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXHeaderUtils/Syscalls.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <sys/syscall.h>
#include <unistd.h>

namespace FEX::HLE {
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

  constexpr uint64_t SignalBit(int Signal) {
    return uint64_t {1} << (Signal - 1);
  }

  std::atomic<uint64_t> CachedRequiredHostSignals {
    SignalBit(SIGSEGV) | SignalBit(SIGBUS) | SignalBit(SIGILL) | SignalBit(SIGFPE) | SignalBit(SIGTRAP)};
  std::atomic<uint64_t> GlobalWasmCustomGuestSignalMask {0};
  std::atomic<uint32_t> GlobalWasmHasCustomGuestSignalHandler {0};
  thread_local SignalMaskCache CachedAppliedHostSignalMask {};

  bool IsSigmaskTraceEnabled() noexcept {
    const char* Val = std::getenv("WAFEX_TRACE_SIGMASK");
    return Val != nullptr && std::strcmp(Val, "1") == 0;
  }

  bool IsGuestFaultTraceEnabled() noexcept {
    static const bool Enabled = []() noexcept {
      const char* Val = std::getenv("FEX_TRACE_GUEST_FAULTS");
      return Val != nullptr && Val[0] != '\0' && std::strcmp(Val, "0") != 0 &&
             std::strcmp(Val, "false") != 0 && std::strcmp(Val, "FALSE") != 0;
    }();
    return Enabled;
  }

  void WriteGuestFaultTraceLine(const char* Buf, int Len) noexcept {
    if (Len <= 0) {
      return;
    }
    const size_t Clamped = static_cast<size_t>(Len > 511 ? 511 : Len);
    const auto Ignored = ::write(STDERR_FILENO, Buf, Clamped);
    (void)Ignored;
  }

  const bool TraceSigmaskEnabled = IsSigmaskTraceEnabled();
  std::atomic<uint64_t> TotalLazySkippedCount {0};
  std::atomic<uint64_t> TotalStrictAppliedCount {0};
  std::atomic<uint64_t> TotalLazyAppliedCount {0};
  std::atomic<uint64_t> TotalFlushCount {0};
  std::atomic<uint64_t> TotalUncoveredMaskBits {0};

  struct ThreadSigmaskStatsGuard final {
    SignalMaskCacheStats Stats {};
    ~ThreadSigmaskStatsGuard() {
      if (!TraceSigmaskEnabled) {
        return;
      }
      if (Stats.LazySkippedCount != 0) {
        TotalLazySkippedCount.fetch_add(Stats.LazySkippedCount, std::memory_order_relaxed);
      }
      if (Stats.StrictAppliedCount != 0) {
        TotalStrictAppliedCount.fetch_add(Stats.StrictAppliedCount, std::memory_order_relaxed);
      }
      if (Stats.LazyAppliedCount != 0) {
        TotalLazyAppliedCount.fetch_add(Stats.LazyAppliedCount, std::memory_order_relaxed);
      }
      if (Stats.FlushCount != 0) {
        TotalFlushCount.fetch_add(Stats.FlushCount, std::memory_order_relaxed);
      }
      if (Stats.UncoveredMaskBits != 0) {
        TotalUncoveredMaskBits.fetch_or(Stats.UncoveredMaskBits, std::memory_order_relaxed);
      }
    }
  };

  struct ProcessSigmaskTraceReporter final {
    ~ProcessSigmaskTraceReporter() {
      if (!TraceSigmaskEnabled) {
        return;
      }
      std::fprintf(stderr,
                   "[fex-sigmask] lazy_skipped=%llu strict_applied=%llu lazy_applied=%llu flushes=%llu uncovered_bits=0x%llx\n",
                   static_cast<unsigned long long>(TotalLazySkippedCount.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(TotalStrictAppliedCount.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(TotalLazyAppliedCount.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(TotalFlushCount.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(TotalUncoveredMaskBits.load(std::memory_order_relaxed)));
    }
  };

  const ProcessSigmaskTraceReporter SigmaskTraceReporter {};
  thread_local ThreadSigmaskStatsGuard ThreadSigmaskStats {};

  SignalMaskCacheStats* ActiveSigmaskStats() noexcept {
    return TraceSigmaskEnabled ? &ThreadSigmaskStats.Stats : nullptr;
  }

  uint64_t GetContextSignalMask(const ucontext_t* Context) {
    uint64_t Mask {};
    std::memcpy(&Mask, &Context->uc_sigmask, sizeof(Mask));
    return Mask;
  }

  void SetContextSignalMask(ucontext_t* Context, uint64_t Mask) {
    std::memcpy(&Context->uc_sigmask, &Mask, sizeof(Mask));
  }

  void CommitHostSignalMaskSyscall(uint64_t Mask) {
    const long Result = ::syscall(static_cast<long>(SYS_rt_sigprocmask), static_cast<long>(SIG_SETMASK),
                                  static_cast<long>(reinterpret_cast<uintptr_t>(&Mask)), 0L, 8L, 0L, 0L);
    if (Result == -1) {
      const int Error = errno;
      ERROR_AND_DIE_FMT("Failed to apply Wasm host signal mask: errno={} ({})", Error, std::strerror(Error));
    }
    CachedAppliedHostSignalMask.NoteApplied(Mask);
  }

  void ApplyHostSignalMask(uint64_t Mask) {
    if (!CachedAppliedHostSignalMask.ShouldApplyStrict(Mask, ActiveSigmaskStats())) {
      return;
    }
    CommitHostSignalMaskSyscall(Mask);
  }

  class ScopedKernelSignalFrame final {
  public:
    ScopedKernelSignalFrame(ThreadStateObject* Thread, bool Available)
      : Thread {Thread}
      , Previous {Thread->SignalInfo.WasmKernelSignalFrameAvailable} {
      Thread->SignalInfo.WasmKernelSignalFrameAvailable = Available;
    }

    ScopedKernelSignalFrame(const ScopedKernelSignalFrame&) = delete;
    ScopedKernelSignalFrame& operator=(const ScopedKernelSignalFrame&) = delete;

    ~ScopedKernelSignalFrame() {
      Thread->SignalInfo.WasmKernelSignalFrameAvailable = Previous;
    }

  private:
    ThreadStateObject* Thread;
    bool Previous;
  };
} // namespace

bool SignalDelegator::IsWasmAsyncSignal(const siginfo_t* Info, int Signal) {
  if (Info == nullptr || Info->si_code <= SI_USER) {
    // Signals explicitly sent by userspace are asynchronous even when sent
    // with tgkill or sigqueue.
    return true;
  }

  switch (Signal) {
  case SIGBUS:
  case SIGFPE:
  case SIGILL:
  case SIGSEGV:
  case SIGTRAP: return false;
  default: return true;
  }
}

uint64_t SignalDelegator::GetWasmHostSignalMask(uint64_t GuestMask) const {
  uint64_t RequiredMask = 0;
  for (size_t Index = 0; Index < MAX_SIGNALS; ++Index) {
    if (HostHandlers[Index + 1].Required.load(std::memory_order_relaxed)) {
      RequiredMask |= (uint64_t {1} << Index);
    }
  }
  CachedRequiredHostSignals.store(RequiredMask, std::memory_order_relaxed);
  return MaskWasmHostSignals(GuestMask, RequiredMask);
}

uint64_t ComputeWasmHostSignalMask(uint64_t GuestMask) noexcept {
  return MaskWasmHostSignals(GuestMask, CachedRequiredHostSignals.load(std::memory_order_relaxed));
}

void WafexApplyHostSignalMaskIfChanged(uint64_t Mask) {
  ApplyHostSignalMask(Mask);
}

void WafexApplyHostSignalMaskIfChanged(uint64_t HostMask, uint64_t InstalledHostHandlerMask) {
  if (!CachedAppliedHostSignalMask.ShouldApplyLazy(HostMask, InstalledHostHandlerMask, ActiveSigmaskStats())) {
    return;
  }
  CommitHostSignalMaskSyscall(HostMask);
}

void WafexFlushDeferredHostSignalMask() {
  const auto PendingMask = CachedAppliedHostSignalMask.TakeDeferredMaskToFlush(ActiveSigmaskStats());
  if (!PendingMask.has_value()) {
    return;
  }
  CommitHostSignalMaskSyscall(*PendingMask);
}

void WafexNoteAppliedHostSignalMask(uint64_t Mask) noexcept {
  CachedAppliedHostSignalMask.NoteApplied(Mask);
}

void WafexInvalidateHostSignalMaskCache() noexcept {
  CachedAppliedHostSignalMask.Invalidate();
}

void WafexNoteGuestSignalAction(int Signal, bool HasCustomHandler) noexcept {
  if (Signal < 1 || Signal > 64) {
    return;
  }
  const uint64_t Bit = SignalBit(Signal);
  const uint64_t NewMask = HasCustomHandler
    ? (GlobalWasmCustomGuestSignalMask.fetch_or(Bit, std::memory_order_acq_rel) | Bit)
    : (GlobalWasmCustomGuestSignalMask.fetch_and(~Bit, std::memory_order_acq_rel) & ~Bit);
  GlobalWasmHasCustomGuestSignalHandler.store(NewMask != 0 ? 1u : 0u, std::memory_order_release);
}

extern "C" FEX_DEFAULT_VISIBILITY const std::atomic<uint32_t>* WafexGetHasCustomGuestSignalHandlerPtr() noexcept {
  return &GlobalWasmHasCustomGuestSignalHandler;
}

void SignalDelegator::HandleGuestSignal(ThreadStateObject* Thread, int Signal, void* Info, void* UContext) {
  if (Thread == nullptr || Info == nullptr || UContext == nullptr) {
    ERROR_AND_DIE_FMT("Wasm guest signal callback received an incomplete signal frame");
  }
  DispatchWasmGuestSignal(Thread, Signal, static_cast<siginfo_t*>(Info), static_cast<ucontext_t*>(UContext), true);
}

void SignalDelegator::DispatchWasmGuestSignal(ThreadStateObject* Thread, int Signal, siginfo_t* Info, ucontext_t* Context, bool HasKernelFrame) {
  if (Thread == nullptr || Thread->Thread == nullptr || Info == nullptr || Context == nullptr || Signal <= 0 ||
      Signal > static_cast<int>(MAX_SIGNALS)) {
    ERROR_AND_DIE_FMT("Wasm guest signal dispatch received invalid state (signal={})", Signal);
  }

  ScopedErrno ErrnoScope;
  ScopedKernelSignalFrame KernelFrameScope {Thread, HasKernelFrame};
  const uint64_t Bit = SignalBit(Signal);
  const uint64_t OriginalHostMask = GetContextSignalMask(Context);
  const bool GeneratedSynchronousFault = Thread->Thread->CurrentFrame->SynchronousFaultData.FaultToTopAndGeneratedException;
  // Generated guest faults are synchronous even when their stored si_code is
  // zero (for example FEX's invalid-opcode path). Do not infer asynchrony from
  // that guest siginfo value.
  const bool Async = GeneratedSynchronousFault ? false : IsWasmAsyncSignal(Info, Signal);
  const bool GuestMasked = (Thread->SignalInfo.CurrentSignalMask.Val & Bit) != 0;
  const bool MustDefer = Thread->Thread->CurrentFrame->State.DeferredSignalRefCount.Load() != 0 ||
                         (Async && FEXCore::CPU::GuestMemoryDefersAsyncSignals());
  bool DeferInProgressSyscall = false;
  if (Async && HasKernelFrame && !MustDefer && !GuestMasked &&
      Thread->Thread->CurrentFrame->WasmSyscallDepth != 0) {
    static const bool HasSignalSyscallABIv1 = (WasmSignals::WafexSignalSyscallABI() == 1);
    WasmSignals::SignalSyscallState SyscallSnapshot {};
    const bool SnapshotAvailable =
      HasSignalSyscallABIv1 &&
      WasmSignals::WafexSignalSyscallFrame(&SyscallSnapshot) == 0;
    DeferInProgressSyscall = ShouldDeferAsyncSignalDuringSyscall(
      Async, HasKernelFrame, MustDefer, GuestMasked,
      Thread->Thread->CurrentFrame->WasmSyscallDepth, SnapshotAvailable, SyscallSnapshot);
  }
  SignalHandler& Handler = HostHandlers[Signal];
  GuestSigAction GuestAction;
  kernel_sigaction OldAction;
  bool ResetToDefault;
  {
    WasmSignalActionLock Lock {GuestDelegatorMutex};
    GuestAction = Handler.GuestAction;
    OldAction = Handler.OldAction;
    ResetToDefault = Handler.WasmResetToDefault;
    const auto Disposition = GuestAction.sigaction_handler.handler;
    const bool DeliverUserHandler = Disposition != SIG_DFL && Disposition != SIG_IGN &&
      !(!Async && GuestMasked) &&
      !(Async && (MustDefer || DeferInProgressSyscall || GuestMasked));
    if (DeliverUserHandler && (GuestAction.sa_flags & SA_RESETHAND)) {
      Handler.GuestAction.sigaction_handler.handler = SIG_DFL;
      Handler.WasmResetToDefault = true;
    }
  }

  if (Async && (MustDefer || DeferInProgressSyscall || GuestMasked)) {
    auto& Deferred = Thread->SignalInfo.DeferredSignalFrames;
    if (Deferred.size() >= Deferred.capacity()) {
      ERROR_AND_DIE_FMT("Wasm deferred signal queue exhausted its pre-reserved capacity {} while retaining signal {}; "
                        "this build cannot safely retain more queued signals",
                        Deferred.capacity(), Signal);
    }

    Deferred.emplace_back(ThreadStateObject::DeferredSignalState {
      .Info = *Info,
      .Signal = Signal,
      .SigMask = OriginalHostMask,
    });

    if (GuestMasked) {
      Thread->SignalInfo.PendingSignals |= Bit;
    }

    const uint64_t ActionMask = GuestAction.sa_mask.Val | ((GuestAction.sa_flags & SA_NODEFER) ? 0 : Bit);
    const uint64_t ResumeGuestMask =
      MustDefer ? (Thread->SignalInfo.CurrentSignalMask.Val | ActionMask) : Thread->SignalInfo.CurrentSignalMask.Val;
    const uint64_t ResumeHostMask = GetWasmHostSignalMask(ResumeGuestMask);
    SetContextSignalMask(Context, ResumeHostMask);
    if (HasKernelFrame) {
      // Kernel rt_sigreturn will install Context->uc_sigmask upon return.
      WafexNoteAppliedHostSignalMask(ResumeHostMask);
    }
    return;
  }

  if (Async) {
    Thread->SignalInfo.PendingSignals &= ~Bit;
  }

  const auto GuestDisposition = GuestAction.sigaction_handler.handler;
  const auto OldDisposition = OldAction.handler;
  const bool ForceDefaultForSynchronousFault =
    !Async && (GuestMasked || GuestDisposition == SIG_IGN || GuestDisposition == SIG_DFL);
  if (__builtin_expect((Signal == SIGSEGV || Signal == SIGBUS || Signal == SIGILL) && IsGuestFaultTraceEnabled(), 0)) {
    const auto& State = Thread->Thread->CurrentFrame->State;
    char Buf[512];
    const int Len = std::snprintf(
      Buf, sizeof(Buf),
      "[fex-sigqueue] tid=%ld sig=%d async=%u si_code=%d si_addr=0x%llx guest_disp=0x%llx guest_masked=%u force_dfl=%u rip=0x%llx rsp=0x%llx old_disp=0x%llx\n",
      static_cast<long>(FHU::Syscalls::gettid()),
      Signal,
      Async ? 1u : 0u,
      Info->si_code,
      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(Info->si_addr)),
      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(GuestDisposition)),
      GuestMasked ? 1u : 0u,
      ForceDefaultForSynchronousFault ? 1u : 0u,
      static_cast<unsigned long long>(State.rip),
      static_cast<unsigned long long>(State.gregs[FEXCore::X86State::REG_RSP]),
      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(OldDisposition)));
    WriteGuestFaultTraceLine(Buf, Len);
  }
  if (GuestDisposition == SIG_IGN && !ForceDefaultForSynchronousFault) {
    // A real kernel context will restore its saved mask automatically. A
    // synthesized deferred context has no sigreturn, so keep the actual host
    // mask aligned with the current guest mask here.
    if (!HasKernelFrame) {
      SetContextSignalMask(Context, GetWasmHostSignalMask(Thread->SignalInfo.CurrentSignalMask.Val));
    }
    return;
  }

  if (GuestDisposition != SIG_DFL && !ForceDefaultForSynchronousFault) {
    if (HandleDispatcherGuestSignal(Thread->Thread, Signal, Info, Context, &GuestAction, &Thread->SignalInfo.GuestAltStack)) {
      // The Wasm delivery callback updates the ucontext mask itself. Do not
      // overwrite it here with a mask derived from the pre-handler state.
      return;
    }
    ERROR_AND_DIE_FMT("Unhandled Wasm guest exception for signal {}", Signal);
  }

  auto TerminateWithDefaultDisposition = [&] {
    if (__builtin_expect(IsGuestFaultTraceEnabled(), 0)) {
      const auto& State = Thread->Thread->CurrentFrame->State;
      char Buf[512];
      const int Len = std::snprintf(
        Buf, sizeof(Buf),
        "[fex-sigqueue-dfl] tid=%ld sig=%d async=%u si_code=%d si_addr=0x%llx guest_disp=0x%llx guest_masked=%u force_dfl=%u rip=0x%llx rsp=0x%llx old_disp=0x%llx\n",
        static_cast<long>(FHU::Syscalls::gettid()),
        Signal,
        Async ? 1u : 0u,
        Info->si_code,
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(Info->si_addr)),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(GuestDisposition)),
        GuestMasked ? 1u : 0u,
        ForceDefaultForSynchronousFault ? 1u : 0u,
        static_cast<unsigned long long>(State.rip),
        static_cast<unsigned long long>(State.gregs[FEXCore::X86State::REG_RSP]),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(OldDisposition)));
      WriteGuestFaultTraceLine(Buf, Len);
    }
    const bool DefaultStop = Signal == SIGTSTP || Signal == SIGTTIN || Signal == SIGTTOU;
    if (!DefaultStop && Wafex::IsZygoteInProcessActive()) {
      const bool IsSingleThread =
        FEX::HLE::_SyscallHandler == nullptr || FEX::HLE::_SyscallHandler->TM.GetThreads()->size() <= 1;
      if (IsSingleThread && Wafex::TryExitZygoteInProcess(128 + Signal)) {
        Thread->Thread->CurrentFrame->CooperativeDispatchBudget = 0;
        if (!HasKernelFrame) {
          SetContextSignalMask(Context, GetWasmHostSignalMask(Thread->SignalInfo.CurrentSignalMask.Val));
        }
        return;
      }
    }
    if (!DefaultStop) {
      if (CTX != nullptr) {
        CTX->FlushAndCloseCodeMap();
      }
      SaveTelemetry();
      if (FEX::HLE::_SyscallHandler != nullptr) {
        FEX::HLE::_SyscallHandler->TM.CleanupForExit();
      }
    }

    kernel_sigaction DefaultAction {};
    DefaultAction.handler = SIG_DFL;
    const long Result =
      ::syscall(static_cast<long>(SYS_rt_sigaction), static_cast<long>(Signal),
                static_cast<long>(reinterpret_cast<uintptr_t>(&DefaultAction)), 0L, static_cast<long>(sizeof(uint64_t)), 0L, 0L);
    if (Result < 0) {
      const int Error = errno;
      ERROR_AND_DIE_FMT("Failed to restore default host disposition for Wasm signal {}: errno={} ({})", Signal, Error, std::strerror(Error));
    }

    if (ForceDefaultForSynchronousFault) {
      // Generated faults have no kernel signal frame to restore the old mask.
      // Unblock the signal explicitly so the default action runs before this
      // path can return to code that may have destroyed the thread object.
      WafexInvalidateHostSignalMaskCache();
      const uint64_t SignalMask = Bit;
      const long UnblockResult =
        ::syscall(static_cast<long>(SYS_rt_sigprocmask), static_cast<long>(SIG_UNBLOCK),
                  static_cast<long>(reinterpret_cast<uintptr_t>(&SignalMask)), 0L, 8L, 0L, 0L);
      if (UnblockResult < 0) {
        const int Error = errno;
        ERROR_AND_DIE_FMT("Failed to unblock Wasm synchronous fault {} before default delivery: errno={} ({})", Signal, Error,
                          std::strerror(Error));
      }
    }

    // Wasm has no native faulting PC to resume and fault again. Always raise
    // once more after installing DFL so the process observes the real default
    // signal disposition, including when the original si_code is SI_KERNEL.
    const int RedeliveryResult = FHU::Syscalls::tgkill(::getpid(), FHU::Syscalls::gettid(), Signal);
    if (RedeliveryResult < 0) {
      const int Error = errno;
      ERROR_AND_DIE_FMT("Failed to re-deliver Wasm default signal {}: errno={} ({})", Signal, Error, std::strerror(Error));
    }
    if (ForceDefaultForSynchronousFault) {
      ERROR_AND_DIE_FMT("Wasm synchronous fault {} default disposition unexpectedly returned", Signal);
    }
  };

  // The guest has SIG_DFL for this signal. Let the previous host action see
  // it where one exists, but never invoke a null SIG_DFL function pointer.
  if (!ForceDefaultForSynchronousFault &&
      ((ResetToDefault && Handler.DefaultBehaviour == DEFAULT_IGNORE) ||
       (!ResetToDefault && (OldDisposition == SIG_IGN || (OldDisposition == SIG_DFL && Handler.DefaultBehaviour == DEFAULT_IGNORE))))) {
    if (!HasKernelFrame) {
      SetContextSignalMask(Context, GetWasmHostSignalMask(Thread->SignalInfo.CurrentSignalMask.Val));
    }
    return;
  }

  if (ForceDefaultForSynchronousFault || ResetToDefault || OldDisposition == SIG_DFL) {
    TerminateWithDefaultDisposition();
  } else if (OldAction.sa_flags & SA_SIGINFO) {
    OldAction.sigaction(Signal, Info, Context);
  } else {
    OldAction.handler(Signal);
  }
}

void SignalDelegator::DrainWasmDeferredSignals(ThreadStateObject* Thread) {
  if (Thread == nullptr || Thread->Thread == nullptr) {
    ERROR_AND_DIE_FMT("Cannot drain Wasm deferred signals without a live thread");
  }

  auto& Deferred = Thread->SignalInfo.DeferredSignalFrames;
  if (__builtin_expect(Deferred.empty(), 1) || FEXCore::CPU::GuestMemoryDefersAsyncSignals() ||
      Thread->Thread->CurrentFrame->State.DeferredSignalRefCount.Load() != 0) {
    return;
  }

  ScopedErrno ErrnoScope;
  // Rebuild only the blocked mask bits represented by this retained queue.
  // Other pending signals may have been queued by the host independently.
  for (const auto& Entry : Deferred) {
    if (Thread->SignalInfo.CurrentSignalMask.Val & SignalBit(Entry.Signal)) {
      Thread->SignalInfo.PendingSignals |= SignalBit(Entry.Signal);
    }
  }

  while (Thread->Thread->CurrentFrame->State.DeferredSignalRefCount.Load() == 0 &&
         !FEXCore::CPU::GuestMemoryDefersAsyncSignals()) {
    size_t Selected = Deferred.size();
    for (size_t Index = Deferred.size(); Index != 0; --Index) {
      const auto& Candidate = Deferred[Index - 1];
      const uint64_t CandidateBit = SignalBit(Candidate.Signal);
      if ((Thread->SignalInfo.CurrentSignalMask.Val & CandidateBit) == 0) {
        Selected = Index - 1;
        break;
      }
    }

    if (Selected == Deferred.size()) {
      break;
    }

    ThreadStateObject::DeferredSignalState Entry = Deferred[Selected];
    Deferred.erase(Deferred.begin() + Selected);

    const uint64_t Bit = SignalBit(Entry.Signal);
    if ((Thread->SignalInfo.CurrentSignalMask.Val & Bit) == 0) {
      Thread->SignalInfo.PendingSignals &= ~Bit;
    }

    // This ucontext intentionally carries only the mask and stack fields. The
    // Wasm delivery path has no interrupted native PC to restore or invent.
    ucontext_t SyntheticContext {};
    SetContextSignalMask(&SyntheticContext, Entry.SigMask);
    if (::sigaltstack(nullptr, &SyntheticContext.uc_stack) == -1) {
      const int Error = errno;
      ERROR_AND_DIE_FMT("Failed to query host altstack while draining Wasm signal {}: errno={} ({})", Entry.Signal, Error, std::strerror(Error));
    }

    DispatchWasmGuestSignal(Thread, Entry.Signal, &Entry.Info, &SyntheticContext, false);

    // The Wasm delivery callback has written any new guest handler mask into
    // the synthetic context. Apply its host-filtered form because no kernel
    // sigreturn exists for this deferred delivery.
    ApplyHostSignalMask(GetWasmHostSignalMask(GetContextSignalMask(&SyntheticContext)));
    if (Wafex::IsZygoteInProcessExitRequested()) {
      break;
    }
  }
}
} // namespace FEX::HLE
