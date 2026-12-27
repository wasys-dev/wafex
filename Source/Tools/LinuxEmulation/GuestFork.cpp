// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestFork.h"

#include "Interface/Core/Runtime/FlattenedSignal.h"
#include "Interface/Core/GeneratedCodeFork.h"
#include "Tools/LinuxEmulation/GuestAIO.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Tools/LinuxEmulation/GuestForkSyscall.h"
#include "Tools/LinuxEmulation/GuestThreadTID.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "Tools/LinuxEmulation/WasmThreadPool.h"
#include "LinuxSyscalls/SignalDelegator.h"
#include "LinuxSyscalls/Syscalls.h"
#if defined(WAFEX_SHARED_GUEST_VFORK) && WAFEX_SHARED_GUEST_VFORK
#include "Tools/LinuxEmulation/BorrowedExec.h"
#include "Tools/LinuxEmulation/BorrowedExecSignals.h"
#include "Tools/LinuxEmulation/BorrowedFaultExit.h"
#include "Tools/LinuxEmulation/BorrowedForkTLS.h"
#include "Tools/LinuxEmulation/BorrowedSignalAction.h"
#include "Tools/LinuxEmulation/BorrowedSignalMask.h"
#include "Tools/LinuxEmulation/BorrowedTaskIdentity.h"
#include "LinuxSyscalls/x64/SyscallsEnum.h"
#endif

#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/GuestArch.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/AllocatorHooks.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/sched.h>
#include <limits>
#include <poll.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace FEX::HLE {
#if defined(ARCHITECTURE_wasm64)
void WafexFlushDeferredHostSignalMask();
void WafexNoteAppliedHostSignalMask(std::uint64_t Mask) noexcept;
void WafexInvalidateHostSignalMaskCache() noexcept;
#endif
namespace {

bool IsNonX86GuestArch(FEXCore::GuestArch Arch) noexcept {
  return Arch == FEXCore::GuestArch::Arm64 || Arch == FEXCore::GuestArch::Arm32 ||
         Arch == FEXCore::GuestArch::RiscV64 || Arch == FEXCore::GuestArch::RiscV32;
}

void SetGuestChildSyscallReturn(FEXCore::Core::CPUState& State, std::uint64_t Value, bool Is64Bit) noexcept {
  const auto Arch = static_cast<FEXCore::GuestArch>(State.GuestExt.GuestArchTag);
  if (Arch == FEXCore::GuestArch::RiscV64 || Arch == FEXCore::GuestArch::RiscV32) {
    const std::uint64_t Masked = (Arch == FEXCore::GuestArch::RiscV64) ? Value : static_cast<std::uint32_t>(Value);
    State.gregs[10] = Masked;
    State.GuestExt.SyscallRet = Masked;
  } else if (Arch == FEXCore::GuestArch::Arm64 || Arch == FEXCore::GuestArch::Arm32) {
    const std::uint64_t Masked = (Arch == FEXCore::GuestArch::Arm64) ? Value : static_cast<std::uint32_t>(Value);
    State.gregs[0] = Masked;
    State.GuestExt.SyscallRet = Masked;
  } else {
    State.gregs[FEXCore::X86State::REG_RAX] = Is64Bit ? Value : static_cast<std::uint32_t>(Value);
  }
}

void SetGuestChildStackPointer(FEXCore::Core::CPUState& State, std::uint64_t StackPointer, bool Is64Bit) noexcept {
  if (StackPointer == 0) {
    return;
  }
  const auto Arch = static_cast<FEXCore::GuestArch>(State.GuestExt.GuestArchTag);
  switch (Arch) {
  case FEXCore::GuestArch::Arm64:
    State.GuestExt.ExtGPR[31u - 16u] = StackPointer;
    break;
  case FEXCore::GuestArch::Arm32:
    State.gregs[13] = static_cast<std::uint32_t>(StackPointer);
    break;
  case FEXCore::GuestArch::RiscV64:
    State.gregs[2] = StackPointer;
    break;
  case FEXCore::GuestArch::RiscV32:
    State.gregs[2] = static_cast<std::uint32_t>(StackPointer);
    break;
  default:
    State.gregs[FEXCore::X86State::REG_RSP] = Is64Bit ? StackPointer : static_cast<std::uint32_t>(StackPointer);
    break;
  }
}

using ForkWipeRange = FEXCore::CPU::WasmGuestAddressSpace::ForkWipeRange;

struct ChildLaunch {
  FEXCore::Core::CpuStateFrame* Frame;
  std::uint64_t Flags;
  std::uint64_t ChildTID;
  std::uint64_t GuestStackPointer {};
  WasmForkStack Stack {};
  std::uint64_t SignalMask {};
  int VForkPipe[2] {-1, -1};
  std::vector<ForkWipeRange> WipeRanges;
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::ForkExcludedRange> ExcludedRanges;
  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings ChildMappings;
};

constinit thread_local WasmForkStack ActiveForkStack {};

std::uint64_t ErrorResult(int Error) {
  return static_cast<std::uint64_t>(-Error);
}

void FlushDeferredHostSignalMask() {
#if defined(ARCHITECTURE_wasm64)
  FEX::HLE::WafexFlushDeferredHostSignalMask();
#endif
}

long SetSignalMask(const std::uint64_t& Mask, std::uint64_t* PreviousMask = nullptr) {
  if (PreviousMask != nullptr) {
    FlushDeferredHostSignalMask();
  }
  errno = 0;
  const long Result = ::syscall(static_cast<long>(SYS_rt_sigprocmask), static_cast<long>(SIG_SETMASK),
                                static_cast<long>(reinterpret_cast<std::uintptr_t>(&Mask)),
                                static_cast<long>(reinterpret_cast<std::uintptr_t>(PreviousMask)),
                                static_cast<long>(sizeof(Mask)), 0L, 0L);
#if defined(ARCHITECTURE_wasm64)
  if (Result == 0) {
    if (PreviousMask != nullptr) {
      FEX::HLE::WafexInvalidateHostSignalMaskCache();
    } else {
      FEX::HLE::WafexNoteAppliedHostSignalMask(Mask);
    }
  }
#endif
  return Result;
}

#if defined(WAFEX_SHARED_GUEST_VFORK) && WAFEX_SHARED_GUEST_VFORK
struct BorrowedChildLaunch {
  ThreadStateObject* Parent;
  FEXCore::Core::CpuStateFrame* ParentFrame {};
  std::uint64_t StackPointer;
  std::uint64_t SignalMask {};
  std::uint64_t ChildSignalMask {};
  WafexBorrowedForkTLS TLS {};
  BorrowedExec Exec {};
  BorrowedSignalActions SignalActions {};
  int FatalSignal {};
  bool PrivateCopy {false};
  std::uint64_t Flags {};
  std::uint64_t ChildTID {};
};

struct BorrowedChildDispatch {
  ThreadStateObject& Thread;
  BorrowedChildLaunch& Launch;
};

constinit thread_local BorrowedChildDispatch* BorrowedChild {};
constexpr std::uint64_t BorrowedBlockedSignals = ~std::uint64_t {0};

bool IsForkEnvFlagEnabled(const char* Val) noexcept {
  return Val != nullptr && Val[0] != '\0' && std::strcmp(Val, "0") != 0 &&
         std::strcmp(Val, "false") != 0 && std::strcmp(Val, "FALSE") != 0;
}

bool ShouldTraceFork() noexcept {
  static const bool TraceFork = IsForkEnvFlagEnabled(std::getenv("WAFEX_TRACE_FORK"));
  return TraceFork;
}

long ExecuteBorrowedChildExec(BorrowedChildLaunch& Launch) {
  BorrowedExecSignals Actions;
  int Error = Actions.ApplyForExec(Launch.SignalActions);
  long Result {};
  if (Error == 0) {
    if (SetSignalMask(Launch.ChildSignalMask) == 0) {
      Result = Launch.Exec.Execute();
      if (SetSignalMask(BorrowedBlockedSignals) != 0) {
        std::_Exit(125);
      }
    } else {
      const int RawError = errno;
      Error = RawError != 0 ? RawError : EIO;
    }
  }
  if (Actions.Restore() != 0) {
    std::_Exit(125);
  }
  return Error ? -Error : Result;
}

int RunBorrowedChild(void* Opaque) {
  auto& Launch = *static_cast<BorrowedChildLaunch*>(Opaque);
  if (WafexInstallBorrowedForkTLS(&Launch.TLS) != 0) {
    if (ShouldTraceFork()) {
      std::fprintf(stderr, "[fex-fork] RunBorrowedChild: WafexInstallBorrowedForkTLS failed\n");
    }
    return 125;
  }

  auto* Handler = _SyscallHandler;
  auto* ParentFrame = Launch.ParentFrame ? Launch.ParentFrame : Launch.Parent->Thread->CurrentFrame;
  FEXCore::Core::CPUState State;
  std::memcpy(&State, &ParentFrame->State, sizeof(State));
  SetGuestChildSyscallReturn(State, 0, true);
  SetGuestChildStackPointer(State, Launch.StackPointer, true);
  if (!IsNonX86GuestArch(static_cast<FEXCore::GuestArch>(State.GuestExt.GuestArchTag))) {
    State.rip += 2;
  }

  std::unique_ptr<FEXCore::CPU::WasmGuestAddressSpace> ChildAddressSpace;
  for (;;) {
    if (Launch.PrivateCopy && !ChildAddressSpace) {
      const int CloneErr = ParentFrame->WasmAddressSpace != nullptr
                             ? ParentFrame->WasmAddressSpace->ClonePrivateCopyForBorrowedFork(ChildAddressSpace)
                             : -EFAULT;
      if (CloneErr != 0) {
        if (ShouldTraceFork()) {
          std::fprintf(stderr, "[fex-fork] RunBorrowedChild: ClonePrivateCopyForBorrowedFork failed (%d)\n", CloneErr);
        }
        return 125;
      }
    }
    FEXCore::Allocator::InitializeThread();
    auto* Child = Handler->TM.CreateThread(&State, Launch.Parent->ThreadInfo.TID, Launch.Parent);
    Child->ThreadInfo.PID = static_cast<std::uint64_t>(::getpid());
    Child->ThreadInfo.TID = static_cast<std::uint64_t>(::syscall(SYS_gettid));
    Child->ThreadInfo.WasmRobustListWordSize = sizeof(std::uint64_t);
    if (Launch.PrivateCopy) {
      Child->Thread->CurrentFrame->WasmAddressSpace = ChildAddressSpace.get();
      if ((Launch.Flags & CLONE_CHILD_SETTID) != 0 && Launch.ChildTID != 0) {
        (void)CopyGuestTID(Child->Thread->CurrentFrame, Launch.ChildTID, static_cast<std::int32_t>(Child->ThreadInfo.TID));
      }
    }
    Handler->RegisterTLSState(Child);
    if (Launch.PrivateCopy) {
      Child->Thread->CurrentFrame->WasmAddressSpace = ChildAddressSpace.get();
    }
    Handler->TM.TrackThread(Child);
    Child->StatusCode = 125;
    BorrowedChildDispatch Dispatch {*Child, Launch};
    BorrowedChild = &Dispatch;
    Child->Thread->CTX->ExecuteThread(Child->Thread);
    BorrowedChild = nullptr;
    const int Status = Child->StatusCode;
    const bool PendingExec = Launch.Exec.Ready();
    if (PendingExec) {
      std::memcpy(&State, &Child->Thread->CurrentFrame->State, sizeof(State));
    }
    Handler->UninstallTLSState(Child);
    Handler->TM.DestroyThread(Child);
    // DestroyThread cleans up the thread's allocator state; release rpmalloc's
    // per-thread heap before CompilerTLS is unmapped so borrowed spawns do not
    // leak cached spans across repeated posix_spawn calls.
    FEXCore::Allocator::FinalizeThread();
    if (Launch.FatalSignal != 0) {
      if (ShouldTraceFork()) {
        std::fprintf(stderr, "[fex-fork] RunBorrowedChild: FatalSignal=%d\n", Launch.FatalSignal);
      }
      TerminateWasmBorrowedFault(Launch.FatalSignal);
    }
    if (!PendingExec) {
      return Status;
    }

    ChildAddressSpace.reset();
    // At this point the only exec inputs live in the parent's launch owner.
    // The x86 dispatcher, child code arena and signal TLS have unwound.
    const long Result = ExecuteBorrowedChildExec(Launch);
    if (ShouldTraceFork() && Result < 0) {
      std::fprintf(stderr, "[fex-fork] RunBorrowedChild: ExecuteBorrowedChildExec failed (%ld)\n", Result);
    }
    Launch.Exec.ResetAfterFailedExec();
    SetGuestChildSyscallReturn(State, static_cast<std::uint64_t>(Result), true);
  }
}

std::uint64_t LaunchBorrowedChild(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestStackPointer,
                                  bool PrivateCopy = false, std::uint64_t Flags = 0, std::uint64_t ChildTID = 0) {
  auto* Handler = _SyscallHandler;
  auto* Parent = ThreadManager::GetStateObjectFromCPUState(Frame);
  if (Handler == nullptr || Parent == nullptr || Handler->GetSignalDelegator() == nullptr) {
    return ErrorResult(EIO);
  }
  if (Handler->SeccompEmulator.HasFilter(Frame)) {
    if (ShouldTraceFork()) {
      std::fprintf(stderr, "[fex-fork] LaunchBorrowedChild: seccomp filter active -> EOPNOTSUPP\n");
    }
    return ErrorResult(EOPNOTSUPP);
  }

  BorrowedChildLaunch Launch {
    .Parent = Parent,
    .ParentFrame = Frame,
    .StackPointer = GuestStackPointer,
    .ChildSignalMask = Parent->SignalInfo.CurrentSignalMask.Val,
    .PrivateCopy = PrivateCopy,
    .Flags = Flags,
    .ChildTID = ChildTID,
  };
  auto& Delegator = *Handler->GetSignalDelegator();
  for (int Signal = 1; Signal <= static_cast<int>(SignalDelegator::MAX_SIGNALS); ++Signal) {
    GuestSigAction Action {};
    if (Delegator.RegisterGuestSignalHandler(Signal, nullptr, &Action) == 0 &&
        Action.sigaction_handler.handler == SIG_IGN) {
      Launch.SignalActions.SetInheritedIgnore(Signal);
    }
  }
  WasmForkStack Stack {};
  errno = 0;
  if (PrepareWasmForkStack(Stack) != 0) {
    const int StackError = errno;
    return ErrorResult(StackError != 0 ? StackError : ENOMEM);
  }
  int Error = WafexPrepareBorrowedForkTLS(&Launch.TLS);
  int PID = -1;
  bool SignalsBlocked = false;
  if (Error == 0) {
    if (SetSignalMask(BorrowedBlockedSignals, &Launch.SignalMask) != 0) {
      const int MaskError = errno;
      Error = MaskError != 0 ? MaskError : EIO;
    } else {
      SignalsBlocked = true;
      errno = 0;
      PID = CloneWasmSharedVFork(Stack, RunBorrowedChild, &Launch);
      if (PID < 0) {
        const int CloneError = errno;
        Error = CloneError != 0 ? CloneError : EAGAIN;
      }
    }
  }
  (void)WafexReleaseBorrowedForkTLS(&Launch.TLS);
  ReleaseWasmForkStack(Stack);
  if (SignalsBlocked) {
    (void)SetSignalMask(Launch.SignalMask);
  }
  if (ShouldTraceFork() && PID < 0) {
    std::fprintf(stderr, "[fex-fork] LaunchBorrowedChild(private=%d): failed errno=%d\n", PrivateCopy ? 1 : 0, Error);
  }
  return PID < 0 ? ErrorResult(Error != 0 ? Error : EIO) : static_cast<std::uint64_t>(PID);
}
#endif

void ClearGuestSignalHandlers(SignalDelegator& Delegator) {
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
      // Keep host-only handlers for untouched guest actions installed as is.
      continue;
    }

    GuestSigAction Action {};
    Action.sigaction_handler.handler = Disposition;
    if (Delegator.RegisterGuestSignalHandler(Signal, &Action, nullptr) != 0) {
      std::_Exit(EXIT_FAILURE);
    }
  }
}

int PrepareForkWipeRanges(FEXCore::CPU::WasmGuestAddressSpace& AddressSpace, std::vector<ForkWipeRange>& Ranges) {
  const int Result = AddressSpace.CaptureForkWipeRanges(Ranges);
  if (Result != 0) {
    return -Result;
  }
  for (const auto& Range : Ranges) {
    const auto* Backing = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Range.BackingBase));
    const int Error = WafexValidateUserRange(Backing, Range.Length);
    if (Error != 0) {
      return Error;
    }
  }
  return 0;
}

int RunForkChild(void* Opaque) {
  // The callback already runs on its new C stack. Complete the loads from
  // the copied caller stack before reclaiming an earlier callback's stack.
  auto Launch = std::move(*static_cast<ChildLaunch*>(Opaque));
  std::atomic_signal_fence(std::memory_order_acq_rel);
  auto PreviousStack = ActiveForkStack;
  ActiveForkStack = Launch.Stack;

  auto* Frame = Launch.Frame;
  auto* Handler = _SyscallHandler;
  auto* ThreadObject = ThreadManager::GetStateObjectFromCPUState(Frame);
  Handler->UnlockAfterFork(Frame->Thread, true);
  if (!FEXCore::CPU::ResetWasmGeneratedCodeAfterFork(Frame->Thread)) {
    std::_Exit(EXIT_FAILURE);
  }
  WafexResetAIOAfterFork();
  ReleaseWasmForkStack(PreviousStack);
  if (Launch.ChildMappings) {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Frame->Thread);
    if (Frame->WasmAddressSpace->PublishMappings(std::move(Launch.ChildMappings)) != 0) {
      std::_Exit(EXIT_FAILURE);
    }
    for (const auto& Range : Launch.ExcludedRanges) {
      Handler->TrackMunmap(Frame->Thread, reinterpret_cast<void*>(static_cast<std::uintptr_t>(Range.Base)), Range.Length);
    }
  }
  if (!Launch.ExcludedRanges.empty()) {
    // A forked child can still hold copied lookup metadata even when SMC
    // checks are disabled, so invalidate the removed ranges unconditionally.
    for (const auto& Range : Launch.ExcludedRanges) {
      Handler->TM.InvalidateGuestCodeRange(Frame->Thread, Range.Base, Range.Length);
    }
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Frame->Thread);
    Handler->VMATracking.FlushPendingResourceDeletions();
  }
  {
    // The kernel admitted a private copy with no other user of this mm.
    // Zero backing directly, including guest pages protected with PROT_NONE.
    auto WipeRanges = std::move(Launch.WipeRanges);
    for (const auto& Range : WipeRanges) {
      auto* Backing = reinterpret_cast<void*>(static_cast<std::uintptr_t>(Range.BackingBase));
      std::memset(Backing, 0, Range.Length);
    }
    for (const auto& Range : WipeRanges) {
      // Parent JIT blocks can outlive a permission change. Child invalidation
      // is required even when normal SMC tracking is disabled.
      Handler->TM.InvalidateGuestCodeRange(Frame->Thread, Range.GuestBase, Range.Length);
    }
  }
  if (Launch.VForkPipe[0] >= 0) {
    // Its write end stays open until this process execs or exits.
    close(Launch.VForkPipe[0]);
  }

  auto& Info = ThreadObject->ThreadInfo;
  // The cloned musl pthread record still contains the parent's cached TID.
  const auto TID = static_cast<std::int32_t>(::syscall(static_cast<long>(SYS_gettid), 0L, 0L, 0L, 0L, 0L, 0L));
  Info.TID = TID;
  Info.PID = ::getpid();
  Handler->FM.UpdatePID(Info.PID);

  Info.set_child_tid = nullptr;
  Info.clear_child_tid = nullptr;
  Info.robust_list_head = 0;
  const auto Is64Bit = Handler->Is64BitMode();
  Info.WasmRobustListWordSize = Is64Bit ? sizeof(std::uint64_t) : sizeof(std::uint32_t);
  ThreadObject->SignalInfo.PendingSignals = 0;
  ThreadObject->SignalInfo.DeferredSignalFrames.clear();
  FEX::HLE::ClearWasmFlattenedSignals();

  auto* ChildTID = reinterpret_cast<std::int32_t*>(static_cast<std::uintptr_t>(Launch.ChildTID));
  if (Launch.Flags & CLONE_CHILD_SETTID) {
    Info.set_child_tid = ChildTID;
    (void)CopyGuestTID(Frame, Launch.ChildTID, TID);
  }
  if (Launch.Flags & CLONE_CHILD_CLEARTID) {
    Info.clear_child_tid = ChildTID;
  }

  if (Launch.Flags & CLONE_CLEAR_SIGHAND) {
    ClearGuestSignalHandlers(*Handler->GetSignalDelegator());
  }
  Frame->WasmSyscallDepth = 0;
  SetGuestChildSyscallReturn(Frame->State, 0, Is64Bit);
  SetGuestChildStackPointer(Frame->State, Launch.GuestStackPointer, Is64Bit);
  if (!IsNonX86GuestArch(static_cast<FEXCore::GuestArch>(Frame->State.GuestExt.GuestArchTag))) {
    // Both syscall and int 0x80 are two bytes. Compat EIP wraps at 32 bits.
    auto& RIP = Frame->State.rip;
    RIP = Is64Bit ? RIP + 2 : static_cast<std::uint32_t>(RIP + 2);
  }

  if (SetSignalMask(Launch.SignalMask) != 0) {
    std::_Exit(EXIT_FAILURE);
  }
  Frame->Thread->CTX->ExecuteThread(Frame->Thread);

  // Terminate the process even if the guest created other threads since
  // the fork. Its active callback stack is still in use here.
  std::_Exit(ThreadObject->StatusCode);
}

} // namespace

#if defined(WAFEX_SHARED_GUEST_VFORK) && WAFEX_SHARED_GUEST_VFORK
bool IsWasmBorrowedForkFrame(FEXCore::Core::CpuStateFrame* Frame) noexcept {
  return BorrowedChild && Frame == BorrowedChild->Thread.Thread->CurrentFrame;
}

bool TryStopWasmBorrowedForkOnFault(FEXCore::Core::CpuStateFrame* Frame, int Signal) noexcept {
  if (!IsWasmBorrowedForkFrame(Frame)) {
    return false;
  }
  if (ShouldTraceFork()) {
    auto* ParentAS = BorrowedChild->Launch.ParentFrame ? BorrowedChild->Launch.ParentFrame->WasmAddressSpace : nullptr;
    std::fprintf(stderr, "[fex-fork] BorrowedFault: sig=%d rip=0x%llx addr=0x%llx code=%d err=0x%x as=0x%llx parent_as=0x%llx\n",
                 Signal,
                 static_cast<unsigned long long>(Frame->State.rip),
                 static_cast<unsigned long long>(Frame->WasmMemoryFaultAddress),
                 Frame->SynchronousFaultData.si_code,
                 static_cast<unsigned int>(Frame->SynchronousFaultData.err_code),
                 static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(Frame->WasmAddressSpace)),
                 static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(ParentAS)));
  }
  // A synchronous fault terminates even when its signal was blocked or ignored.
  BorrowedChild->Launch.FatalSignal = Signal;
  BorrowedChild->Thread.SignalReason.store(SignalEvent::Stop, std::memory_order_release);
  return true;
}

std::optional<std::uint64_t> TryQueueWasmBorrowedExec(FEXCore::Core::CpuStateFrame* Frame, int DirFD, const char* Path,
                                                   char* const* Argv, char* const* Envp, int Flags, int InheritedChildFD) noexcept {
  if (!IsWasmBorrowedForkFrame(Frame)) {
    return std::nullopt;
  }
  if (DirFD != AT_FDCWD || Flags != 0) {
    return ErrorResult(EOPNOTSUPP);
  }
  const int Error = BorrowedChild->Launch.Exec.Capture(Path, Argv, Envp, InheritedChildFD);
  if (Error != 0) {
    return ErrorResult(Error);
  }
  BorrowedChild->Thread.SignalReason.store(SignalEvent::Stop, std::memory_order_release);
  return 0;
}

std::optional<std::uint64_t> TryWasmBorrowedForkSyscall(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Number, std::uint64_t Arg0,
                                                     std::uint64_t Arg1, std::uint64_t Arg2, std::uint64_t Arg3) {
  if (!IsWasmBorrowedForkFrame(Frame)) {
    return std::nullopt;
  }
  switch (Number) {
  case FEX::HLE::x64::SYSCALL_x64_rt_sigprocmask:
    return WasmBorrowedSignalMask(Frame, BorrowedChild->Launch.ChildSignalMask, static_cast<int>(Arg0), Arg1, Arg2, Arg3);
  case FEX::HLE::x64::SYSCALL_x64_rt_sigaction:
    return BorrowedChild->Launch.SignalActions.Syscall(Frame, static_cast<int>(Arg0), Arg1, Arg2, Arg3);
  case FEX::HLE::x64::SYSCALL_x64_exit:
  case FEX::HLE::x64::SYSCALL_x64_exit_group:
    BorrowedChild->Thread.StatusCode = static_cast<int>(Arg0 & 0xff);
    BorrowedChild->Thread.SignalReason.store(SignalEvent::Stop, std::memory_order_release);
    return 0;
  case FEX::HLE::x64::SYSCALL_x64_getpid: return BorrowedChild->Thread.ThreadInfo.PID;
  case FEX::HLE::x64::SYSCALL_x64_gettid: return BorrowedChild->Thread.ThreadInfo.TID;
  default: break;
  }

  if (BorrowedChild->Launch.PrivateCopy) {
    switch (Number) {
    case FEX::HLE::x64::SYSCALL_x64_mmap:
    case FEX::HLE::x64::SYSCALL_x64_munmap:
    case FEX::HLE::x64::SYSCALL_x64_mprotect:
    case FEX::HLE::x64::SYSCALL_x64_mremap:
    case FEX::HLE::x64::SYSCALL_x64_brk:
      if (ShouldTraceFork()) {
        std::fprintf(stderr, "[fex-fork] TryWasmBorrowedForkSyscall(private=1): memory syscall %llu rejected (-EOPNOTSUPP)\n",
                     static_cast<unsigned long long>(Number));
      }
      return ErrorResult(EOPNOTSUPP);
    case FEX::HLE::x64::SYSCALL_x64_madvise:
    case FEX::HLE::x64::SYSCALL_x64_set_robust_list:
    case FEX::HLE::x64::SYSCALL_x64_get_robust_list:
    case FEX::HLE::x64::SYSCALL_x64_rseq:
      return 0;
    case FEX::HLE::x64::SYSCALL_x64_arch_prctl:
    case FEX::HLE::x64::SYSCALL_x64_rt_sigreturn:
    case FEX::HLE::x64::SYSCALL_x64_getrlimit:
    case FEX::HLE::x64::SYSCALL_x64_setrlimit:
    case FEX::HLE::x64::SYSCALL_x64_read:
    case FEX::HLE::x64::SYSCALL_x64_write:
    case FEX::HLE::x64::SYSCALL_x64_writev:
    case FEX::HLE::x64::SYSCALL_x64_readv:
    case FEX::HLE::x64::SYSCALL_x64_close:
    case FEX::HLE::x64::SYSCALL_x64_close_range:
    case FEX::HLE::x64::SYSCALL_x64_dup:
    case FEX::HLE::x64::SYSCALL_x64_dup2:
    case FEX::HLE::x64::SYSCALL_x64_dup3:
    case FEX::HLE::x64::SYSCALL_x64_pipe:
    case FEX::HLE::x64::SYSCALL_x64_pipe2:
    case FEX::HLE::x64::SYSCALL_x64_fcntl:
    case FEX::HLE::x64::SYSCALL_x64_setsid:
    case FEX::HLE::x64::SYSCALL_x64_setpgid:
    case FEX::HLE::x64::SYSCALL_x64_getpgid:
    case FEX::HLE::x64::SYSCALL_x64_getppid:
    case FEX::HLE::x64::SYSCALL_x64_getuid:
    case FEX::HLE::x64::SYSCALL_x64_geteuid:
    case FEX::HLE::x64::SYSCALL_x64_getgid:
    case FEX::HLE::x64::SYSCALL_x64_getegid:
    case FEX::HLE::x64::SYSCALL_x64_chdir:
    case FEX::HLE::x64::SYSCALL_x64_fchdir:
    case FEX::HLE::x64::SYSCALL_x64_umask:
    case FEX::HLE::x64::SYSCALL_x64_openat:
    case FEX::HLE::x64::SYSCALL_x64_fstat:
    case FEX::HLE::x64::SYSCALL_x64_newfstatat:
    case FEX::HLE::x64::SYSCALL_x64_stat:
    case FEX::HLE::x64::SYSCALL_x64_lstat:
    case FEX::HLE::x64::SYSCALL_x64_access:
    case FEX::HLE::x64::SYSCALL_x64_faccessat:
    case FEX::HLE::x64::SYSCALL_x64_lseek:
    case FEX::HLE::x64::SYSCALL_x64_poll:
    case FEX::HLE::x64::SYSCALL_x64_ppoll:
    case FEX::HLE::x64::SYSCALL_x64_ioctl:
    case FEX::HLE::x64::SYSCALL_x64_socketpair:
    case FEX::HLE::x64::SYSCALL_x64_sendmsg:
    case FEX::HLE::x64::SYSCALL_x64_recvmsg:
    case FEX::HLE::x64::SYSCALL_x64_sendto:
    case FEX::HLE::x64::SYSCALL_x64_recvfrom:
    case FEX::HLE::x64::SYSCALL_x64_shutdown:
    case FEX::HLE::x64::SYSCALL_x64_clone:
    case FEX::HLE::x64::SYSCALL_x64_clone3:
    case FEX::HLE::x64::SYSCALL_x64_fork:
    case FEX::HLE::x64::SYSCALL_x64_vfork:
    case FEX::HLE::x64::SYSCALL_x64_wait4:
    case FEX::HLE::x64::SYSCALL_x64_waitid:
    case FEX::HLE::x64::SYSCALL_x64_kill:
    case FEX::HLE::x64::SYSCALL_x64_tgkill:
    case FEX::HLE::x64::SYSCALL_x64_futex:
    case FEX::HLE::x64::SYSCALL_x64_clock_gettime:
    case FEX::HLE::x64::SYSCALL_x64_nanosleep:
    case FEX::HLE::x64::SYSCALL_x64_sched_yield:
    case FEX::HLE::x64::SYSCALL_x64_prlimit_64:
    case FEX::HLE::x64::SYSCALL_x64_set_tid_address:
    case FEX::HLE::x64::SYSCALL_x64_getrandom:
    case FEX::HLE::x64::SYSCALL_x64_prctl:
    case FEX::HLE::x64::SYSCALL_x64_sigaltstack:
    case FEX::HLE::x64::SYSCALL_x64_eventfd2:
    case FEX::HLE::x64::SYSCALL_x64_epoll_create1:
    case FEX::HLE::x64::SYSCALL_x64_epoll_ctl:
    case FEX::HLE::x64::SYSCALL_x64_epoll_wait:
    case FEX::HLE::x64::SYSCALL_x64_epoll_pwait:
    case FEX::HLE::x64::SYSCALL_x64_memfd_create:
    case FEX::HLE::x64::SYSCALL_x64_ftruncate:
    case FEX::HLE::x64::SYSCALL_x64_statx:
    case FEX::HLE::x64::SYSCALL_x64_fstatfs:
    case FEX::HLE::x64::SYSCALL_x64_readlink:
    case FEX::HLE::x64::SYSCALL_x64_readlinkat:
    case FEX::HLE::x64::SYSCALL_x64_getcwd:
    case FEX::HLE::x64::SYSCALL_x64_getdents64:
    case FEX::HLE::x64::SYSCALL_x64_flock:
    case FEX::HLE::x64::SYSCALL_x64_fsync:
    case FEX::HLE::x64::SYSCALL_x64_fdatasync:
    case FEX::HLE::x64::SYSCALL_x64_sched_getaffinity:
    case FEX::HLE::x64::SYSCALL_x64_sched_setaffinity:
    case FEX::HLE::x64::SYSCALL_x64_getpriority:
    case FEX::HLE::x64::SYSCALL_x64_setpriority:
    case FEX::HLE::x64::SYSCALL_x64_socket:
    case FEX::HLE::x64::SYSCALL_x64_connect:
    case FEX::HLE::x64::SYSCALL_x64_getsockopt:
    case FEX::HLE::x64::SYSCALL_x64_setsockopt:
    case FEX::HLE::x64::SYSCALL_x64_getsockname:
    case FEX::HLE::x64::SYSCALL_x64_getpeername:
    case FEX::HLE::x64::SYSCALL_x64_bind:
    case FEX::HLE::x64::SYSCALL_x64_listen:
    case FEX::HLE::x64::SYSCALL_x64_accept:
    case FEX::HLE::x64::SYSCALL_x64_accept4:
    case FEX::HLE::x64::SYSCALL_x64_mkdir:
    case FEX::HLE::x64::SYSCALL_x64_unlink:
    case FEX::HLE::x64::SYSCALL_x64_rename:
    case FEX::HLE::x64::SYSCALL_x64_chmod:
    case FEX::HLE::x64::SYSCALL_x64_fchmod:
    case FEX::HLE::x64::SYSCALL_x64_select:
    case FEX::HLE::x64::SYSCALL_x64_pselect6:
    case FEX::HLE::x64::SYSCALL_x64_pread_64:
    case FEX::HLE::x64::SYSCALL_x64_pwrite_64:
    case FEX::HLE::x64::SYSCALL_x64_execve:
    case FEX::HLE::x64::SYSCALL_x64_execveat:
      return std::nullopt;
    default:
      if (const auto Result = TryBorrowedTaskIdentitySyscall(Number, Arg0, Arg1, Arg2)) {
        return *Result;
      }
      if (ShouldTraceFork()) {
        std::fprintf(stderr, "[fex-fork] TryWasmBorrowedForkSyscall(private=1): syscall %llu rejected (-EOPNOTSUPP)\n",
                     static_cast<unsigned long long>(Number));
      }
      return ErrorResult(EOPNOTSUPP);
    }
  }

  switch (Number) {
  case FEX::HLE::x64::SYSCALL_x64_execve:
  case FEX::HLE::x64::SYSCALL_x64_execveat:
  case FEX::HLE::x64::SYSCALL_x64_openat:
  case FEX::HLE::x64::SYSCALL_x64_prlimit_64:
  case FEX::HLE::x64::SYSCALL_x64_close:
  case FEX::HLE::x64::SYSCALL_x64_close_range:
  case FEX::HLE::x64::SYSCALL_x64_dup2:
  case FEX::HLE::x64::SYSCALL_x64_dup3:
  case FEX::HLE::x64::SYSCALL_x64_pipe2:
  case FEX::HLE::x64::SYSCALL_x64_write:
  case FEX::HLE::x64::SYSCALL_x64_getppid:
  case FEX::HLE::x64::SYSCALL_x64_setrlimit:
  case FEX::HLE::x64::SYSCALL_x64_prctl:
  case FEX::HLE::x64::SYSCALL_x64_setpgid:
  case FEX::HLE::x64::SYSCALL_x64_umask:
  case FEX::HLE::x64::SYSCALL_x64_fstat:
  case FEX::HLE::x64::SYSCALL_x64_newfstatat:
  case FEX::HLE::x64::SYSCALL_x64_statx:
    return std::nullopt;
  // The host callback clone does not share fs_struct or the descriptor table.
  case FEX::HLE::x64::SYSCALL_x64_chdir:
  case FEX::HLE::x64::SYSCALL_x64_fchdir:
  case FEX::HLE::x64::SYSCALL_x64_setsid:
  // The existing adapters copy the guest sched_param and let Linux enforce
  // policy and permissions on the borrowed child task.
  case FEX::HLE::x64::SYSCALL_x64_sched_setparam:
  case FEX::HLE::x64::SYSCALL_x64_sched_setscheduler:
    return std::nullopt;
  case FEX::HLE::x64::SYSCALL_x64_fcntl:
    if (const auto Command = static_cast<int>(Arg1);
        Command == F_GETFD || Command == F_SETFD || Command == F_DUPFD || Command == F_DUPFD_CLOEXEC) {
      return std::nullopt;
    }
    if (ShouldTraceFork()) {
      std::fprintf(stderr, "[fex-fork] TryWasmBorrowedForkSyscall(private=0): fcntl cmd=%d rejected (-EOPNOTSUPP)\n",
                   static_cast<int>(Arg1));
    }
    return ErrorResult(EOPNOTSUPP);
  default:
    if (const auto Result = TryBorrowedTaskIdentitySyscall(Number, Arg0, Arg1, Arg2)) {
      return *Result;
    }
    if (ShouldTraceFork()) {
      std::fprintf(stderr, "[fex-fork] TryWasmBorrowedForkSyscall(private=0): syscall %llu rejected (-EOPNOTSUPP)\n",
                   static_cast<unsigned long long>(Number));
    }
    return ErrorResult(EOPNOTSUPP);
  }
}
#endif

std::optional<std::uint64_t> TryWasmGuestFork(FEXCore::Core::CpuStateFrame* Frame, const clone3_args& Clone) {
  const auto& Args = Clone.args;
  const auto Flags = Args.flags;
  const bool IsVFork = (Flags & CLONE_VFORK) != 0;
  const bool SharesMemory = (Flags & CLONE_VM) != 0;
  const bool UseVForkPipe = IsVFork && SharesMemory;
  const bool ClearSighand = (Flags & CLONE_CLEAR_SIGHAND) != 0;
  const bool CreatePIDFD = (Flags & CLONE_PIDFD) != 0;
  const auto PIDFDAddress = Clone.Type == TYPE_CLONE3 ? Args.pidfd : Args.parent_tid;
  constexpr std::uint64_t AllowedFlags =
    CLONE_PARENT_SETTID | CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID | CLONE_VFORK | CLONE_VM | CLONE_CLEAR_SIGHAND | CLONE_PIDFD;

  auto* Handler = _SyscallHandler;
  if (Handler == nullptr) {
    return ErrorResult(EIO);
  }
  const bool Is64Bit = Handler->Is64BitMode();
  if (CreatePIDFD && (Flags & CLONE_PARENT_SETTID) && PIDFDAddress == Args.parent_tid) {
    return ErrorResult(EINVAL);
  }
#if defined(WAFEX_SHARED_GUEST_VFORK) && WAFEX_SHARED_GUEST_VFORK
  if (Is64Bit && Clone.Type == TYPE_CLONE3 && Args.exit_signal == SIGCHLD &&
      Flags == (static_cast<std::uint64_t>(CLONE_VM | CLONE_VFORK) | CLONE_CLEAR_SIGHAND) &&
      !Args.set_tid && !Args.set_tid_size) {
    if (!Args.stack || !Args.stack_size || Args.stack > SyscallHandler::TASK_MAX_64BIT ||
        Args.stack_size > SyscallHandler::TASK_MAX_64BIT - Args.stack) {
      return ErrorResult(EINVAL);
    }
    if (!Frame || !Frame->Thread || !Frame->WasmAddressSpace) {
      return ErrorResult(EFAULT);
    }
    if (Frame->WasmSyscallDepth != 1 || Frame->WasmSignalHandlerDepth) {
      if (ShouldTraceFork()) {
        std::fprintf(stderr, "[fex-fork] TryWasmGuestFork: clone3 vfork depth=%u sig=%u -> EOPNOTSUPP\n",
                     Frame->WasmSyscallDepth, Frame->WasmSignalHandlerDepth);
      }
      return ErrorResult(EOPNOTSUPP);
    }
    if (ShouldTraceFork()) {
      std::fprintf(stderr, "[fex-fork] TryWasmGuestFork: clone3 flags=0x%llx -> borrowed(vfork)\n",
                   static_cast<unsigned long long>(Flags));
    }
    return LaunchBorrowedChild(Frame, Args.stack + Args.stack_size);
  }
  if (Is64Bit && Clone.Type != TYPE_CLONE3 && Args.exit_signal == SIGCHLD &&
      Flags == (CLONE_VM | CLONE_VFORK) && Args.stack != 0 &&
      Args.stack <= SyscallHandler::TASK_MAX_64BIT && !Args.set_tid && !Args.set_tid_size) {
    if (!Frame || !Frame->Thread || !Frame->WasmAddressSpace) {
      return ErrorResult(EFAULT);
    }
    if (Frame->WasmSyscallDepth != 1 || Frame->WasmSignalHandlerDepth) {
      if (ShouldTraceFork()) {
        std::fprintf(stderr, "[fex-fork] TryWasmGuestFork: clone vfork depth=%u sig=%u -> EOPNOTSUPP\n",
                     Frame->WasmSyscallDepth, Frame->WasmSignalHandlerDepth);
      }
      return ErrorResult(EOPNOTSUPP);
    }
    if (ShouldTraceFork()) {
      std::fprintf(stderr, "[fex-fork] TryWasmGuestFork: clone flags=0x%llx -> borrowed(vfork)\n",
                   static_cast<unsigned long long>(Flags));
    }
    return LaunchBorrowedChild(Frame, Args.stack);
  }
#endif
  // AArch64 glibc implements vfork with legacy clone and passes the
  // caller's current SP explicitly. Treat this as the inherited stack,
  // keeping the normal vfork parent wait and single-thread checks.
  const bool InheritedStack = Frame && Clone.Type == TYPE_CLONE2 && Flags == (CLONE_VM | CLONE_VFORK) &&
    static_cast<FEXCore::GuestArch>(Frame->State.GuestExt.GuestArchTag) == FEXCore::GuestArch::Arm64 &&
    Args.stack == Frame->State.GuestExt.ExtGPR[31u - 16u];
  if ((UseVForkPipe && (!Is64Bit || (Args.stack && !InheritedStack) || Args.stack_size)) || Args.exit_signal != SIGCHLD ||
      Args.set_tid || Args.set_tid_size || (Flags & ~AllowedFlags) || (SharesMemory && !IsVFork) ||
      (ClearSighand && (Clone.Type != TYPE_CLONE3 || SharesMemory)) || (CreatePIDFD && SharesMemory)) {
    if (CreatePIDFD) {
      // The fallback clone drops CLONE_PIDFD and would create a child without
      // the descriptor the caller asked for.
      return ErrorResult(EOPNOTSUPP);
    }
    return std::nullopt;
  }
  // Legacy clone receives the new SP directly. clone3 describes the stack
  // mapping and starts at its high end on both x86 ABIs.
  std::uint64_t GuestStackPointer = Args.stack;
  if (Clone.Type == TYPE_CLONE3) {
    const std::uint64_t Limit = Is64Bit ? SyscallHandler::TASK_MAX_64BIT : std::numeric_limits<std::uint32_t>::max();
    if ((Args.stack == 0) != (Args.stack_size == 0) ||
        Args.stack > Limit || Args.stack_size > Limit - Args.stack) {
      return ErrorResult(EINVAL);
    }
    GuestStackPointer += Args.stack_size;
  }
  if (!Frame || !Frame->Thread) {
    return ErrorResult(EFAULT);
  }
  auto* Parent = ThreadManager::GetStateObjectFromCPUState(Frame);
  if (Frame->WasmSyscallDepth != 1 || Frame->WasmSignalHandlerDepth != 0) {
    return ErrorResult(EOPNOTSUPP);
  }
  if (Parent->ExecutionThread || !Handler->TM.IsOnlyWasmThread(Parent)) {
#if defined(WAFEX_SHARED_GUEST_VFORK) && WAFEX_SHARED_GUEST_VFORK
    if (!SharesMemory && !CreatePIDFD && Frame->WasmAddressSpace != nullptr) {
      if (ShouldTraceFork()) {
        std::fprintf(stderr, "[fex-fork] TryWasmGuestFork: type=%d flags=0x%llx -> borrowed(private-copy)\n",
                     static_cast<int>(Clone.Type), static_cast<unsigned long long>(Flags));
      }
      return LaunchBorrowedChild(Frame, GuestStackPointer, /*PrivateCopy=*/true, Flags, Args.child_tid);
    }
    if (ShouldTraceFork()) {
      std::fprintf(stderr, "[fex-fork] TryWasmGuestFork: type=%d flags=0x%llx multithreaded -> EOPNOTSUPP\n",
                   static_cast<int>(Clone.Type), static_cast<unsigned long long>(Flags));
    }
#endif
    return ErrorResult(EOPNOTSUPP);
  }

  ChildLaunch Launch {.Frame = Frame, .Flags = Flags, .ChildTID = Args.child_tid, .GuestStackPointer = GuestStackPointer};
  errno = 0;
  if (PrepareWasmForkStack(Launch.Stack) != 0) {
    const int StackError = errno;
    return ErrorResult(StackError != 0 ? StackError : ENOMEM);
  }
  auto FailSetup = [&](int Error) {
    if (Launch.VForkPipe[0] >= 0) {
      close(Launch.VForkPipe[0]);
      close(Launch.VForkPipe[1]);
    }
    ReleaseWasmForkStack(Launch.Stack);
    errno = Error;
    return ErrorResult(Error);
  };
  if (UseVForkPipe && pipe2(Launch.VForkPipe, O_CLOEXEC) != 0) {
    return FailSetup(errno);
  }

  const std::uint64_t BlockedSignals = ~std::uint64_t {0};
  if (SetSignalMask(BlockedSignals, &Launch.SignalMask) != 0) {
    return FailSetup(errno);
  }
  if (CreatePIDFD) {
    const int WriteError = WafexPrepareGuestRangeForIO(Frame, PIDFDAddress, sizeof(std::int32_t),
                                                        FEXCore::CPU::WasmGuestAddressSpace::Write);
    if (WriteError != 0) {
      (void)SetSignalMask(Launch.SignalMask);
      return FailSetup(WriteError);
    }
  }

  WafexDrainThreadPoolForFork();

  Handler->LockBeforeFork(Frame->Thread);
  if (!SharesMemory && Frame->WasmAddressSpace) {
    const int Exclusions = Frame->WasmAddressSpace->PrepareForkExclusions(Launch.ExcludedRanges, Launch.ChildMappings);
    const int PrepareError = Exclusions == 0 ? PrepareForkWipeRanges(*Frame->WasmAddressSpace, Launch.WipeRanges) : -Exclusions;
    if (PrepareError != 0) {
      Handler->UnlockAfterFork(Frame->Thread, false);
      (void)SetSignalMask(Launch.SignalMask);
      return FailSetup(PrepareError);
    }
  }
  // Each side unlocks its private copy. For CLONE_VFORK without CLONE_VM,
  // Linux suspends the parent until the child execs or exits.
  int PIDFD = -1;
  const int PID = CloneWasmFork(Launch.Stack, RunForkChild, &Launch, IsVFork && !SharesMemory, CreatePIDFD ? &PIDFD : nullptr);
  const int CloneError = errno;
  Handler->UnlockAfterFork(Frame->Thread, false);
  ReleaseWasmForkStack(Launch.Stack);

  int OutputError = 0;
  if (PID > 0 && CreatePIDFD) {
    // The kernel accepted the private fork with no other user of the parent
    // mm, and signals remain blocked until both parent-only copies complete.
    OutputError = PIDFD >= 0 ? CopyGuestTID(Frame, PIDFDAddress, PIDFD) : EIO;
    if (OutputError != 0 && PIDFD >= 0) {
      close(PIDFD);
    }
  }
  if (PID > 0 && (Flags & CLONE_PARENT_SETTID)) {
    (void)CopyGuestTID(Frame, Args.parent_tid, PID);
  }
  if (UseVForkPipe) {
    close(Launch.VForkPipe[1]);
    if (PID > 0) {
      // The pipe is only a lifetime notification. Do not reap the child.
      pollfd Wait {Launch.VForkPipe[0], 0, 0};
      while (ppoll(&Wait, 1, nullptr, nullptr) == -1 && errno == EINTR) {
      }
    }
    close(Launch.VForkPipe[0]);
  }
  (void)SetSignalMask(Launch.SignalMask);
  if (PID < 0) {
    errno = CloneError;
    return ErrorResult(CloneError);
  }
  if (OutputError != 0) {
    return ErrorResult(OutputError);
  }
  return static_cast<std::uint64_t>(PID);
}
} // namespace FEX::HLE
