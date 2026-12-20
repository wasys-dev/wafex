// SPDX-License-Identifier: MIT
/*
$info$
meta: LinuxSyscalls|syscalls-shared ~ Syscall implementations shared between x86 and x86-64
tags: LinuxSyscalls|syscalls-shared
$end_info$
*/

#include "LinuxSyscalls/Syscalls.h"
#if ARCHITECTURE_wasm64
#include "Interface/Core/Dispatcher/ZygoteInProcExit.h"
#include "LinuxSyscalls/SignalDelegator.h"
#include "LinuxSyscalls/WasmSyscallNumbers.h"
#include "Tools/LinuxEmulation/GuestAIO.h"
#include "Tools/LinuxEmulation/GuestIO.h"
#include "Tools/LinuxEmulation/GuestIOVector.h"
#include "Tools/LinuxEmulation/GuestNuma.h"
#include "Tools/LinuxEmulation/GuestFileExtents.h"
#include "Tools/LinuxEmulation/GuestResidency.h"
#include "Tools/LinuxEmulation/GuestMappingSync.h"
#include "Tools/LinuxEmulation/GuestFileFlags.h"
#include "Tools/LinuxEmulation/GuestFileClone.h"
#include "Tools/LinuxEmulation/GuestFileTransfer.h"
#include "Tools/LinuxEmulation/GuestVMSplice.h"
#include "Tools/LinuxEmulation/GuestRandom.h"
#include "Tools/LinuxEmulation/GuestSocket.h"
#include "Tools/LinuxEmulation/GuestTime.h"
#include "Tools/LinuxEmulation/GuestClockSetting.h"
#include "Tools/LinuxEmulation/GuestClockAdjustment.h"
#include "Tools/LinuxEmulation/GuestSleep.h"
#include "Tools/LinuxEmulation/GuestStatFS.h"
#include "Tools/LinuxEmulation/GuestFileAllocation.h"
#include "Tools/LinuxEmulation/GuestFileMutation.h"
#include "Tools/LinuxEmulation/GuestLegacyMount.h"
#include "Tools/LinuxEmulation/GuestWorkingDirectory.h"
#include "Tools/LinuxEmulation/GuestIoctl.h"
#include "Tools/LinuxEmulation/GuestLSM.h"
#include "Tools/LinuxEmulation/GuestBlockIoctl.h"
#include "Tools/LinuxEmulation/GuestMessage.h"
#include "Tools/LinuxEmulation/GuestSysVMessage.h"
#include "Tools/LinuxEmulation/GuestSharedMemoryControl.h"
#include "Tools/LinuxEmulation/GuestFutex.h"
#include "Tools/LinuxEmulation/GuestRobustList.h"
#include "Tools/LinuxEmulation/GuestProcessMemory.h"
#include "Tools/LinuxEmulation/GuestProcessAdvice.h"
#include "Tools/LinuxEmulation/GuestMessageControl.h"
#include "Tools/LinuxEmulation/GuestMessageQueue.h"
#include "Tools/LinuxEmulation/GuestMessageQueueNotify.h"
#include "Tools/LinuxEmulation/GuestMessageQueueAttributes.h"
#include "Tools/LinuxEmulation/GuestFilesystemContext.h"
#include "Tools/LinuxEmulation/GuestSchedulerAttributes.h"
#include "Tools/LinuxEmulation/GuestInotify.h"
#include "Tools/LinuxEmulation/GuestFileHandle.h"
#include "Tools/LinuxEmulation/GuestKcmp.h"
#include "Tools/LinuxEmulation/GuestLandlock.h"
#include "Tools/LinuxEmulation/GuestMemoryLock.h"
#include "Tools/LinuxEmulation/GuestMiscSyscalls.h"
#include "Tools/LinuxEmulation/GuestFanotify.h"
#include "Tools/LinuxEmulation/GuestMountQuery.h"
#include "Tools/LinuxEmulation/GuestMountOperations.h"
#include "Tools/LinuxEmulation/GuestKeys.h"
#include "Tools/LinuxEmulation/GuestCacheStat.h"
#include "Tools/LinuxEmulation/GuestPidfdSignal.h"
#include "Tools/LinuxEmulation/GuestWaitID.h"
#include "Tools/LinuxEmulation/GuestNetworkIoctl.h"
#include "Tools/LinuxEmulation/GuestSocketIoctl.h"
#include "Tools/LinuxEmulation/GuestSocketTimestampIoctl.h"
#include "Tools/LinuxEmulation/GuestInterfaceList.h"
#include "Tools/LinuxEmulation/GuestTerminalControl.h"
#include "Tools/LinuxEmulation/GuestSyslog.h"
#include "Tools/LinuxEmulation/GuestMemfd.h"
#include "Tools/LinuxEmulation/GuestNodeCreation.h"
#include "Tools/LinuxEmulation/GuestPathAt.h"
#include "Tools/LinuxEmulation/GuestIntervalTimer.h"
#include "Tools/LinuxEmulation/GuestPosixTimer.h"
#include "Tools/LinuxEmulation/GuestResource.h"
#include "Tools/LinuxEmulation/GuestWait.h"
#include "Tools/LinuxEmulation/GuestSystemInfo.h"
#include "Tools/LinuxEmulation/GuestGroups.h"
#include "Tools/LinuxEmulation/GuestSetgroups.h"
#include "Tools/LinuxEmulation/GuestIdentity.h"
#include "Tools/LinuxEmulation/GuestCapabilities.h"
#include "Tools/LinuxEmulation/GuestPoll.h"
#include "Tools/LinuxEmulation/GuestSemaphore.h"
#include "Tools/LinuxEmulation/GuestPselect.h"
#include "Tools/LinuxEmulation/GuestFileAttributes.h"
#include "Tools/LinuxEmulation/GuestQuota.h"
#include "Tools/LinuxEmulation/GuestCPUQuery.h"
#include "Tools/LinuxEmulation/GuestSignalSend.h"
#include "Tools/LinuxEmulation/GuestUtimens.h"
#include "Tools/LinuxEmulation/GuestScheduler.h"
#include "Tools/LinuxEmulation/GuestAffinity.h"
#include "Tools/LinuxEmulation/GuestSocketOptions.h"
#include "Tools/LinuxEmulation/GuestTimerFD.h"
#include "Tools/LinuxEmulation/GuestXAttr.h"
#include "Tools/LinuxEmulation/GuestXAttrWrite.h"
#endif
#include "LinuxSyscalls/x64/Syscalls.h"
#include "LinuxSyscalls/x32/Syscalls.h"

#include <stdint.h>
#include <sys/epoll.h>
#if ARCHITECTURE_wasm64
#include <cerrno>
#include <csignal>
#include <ctime>
#include <sys/ioctl.h>
#include <linux/sockios.h>
#endif

namespace FEX::HLE {
#ifdef ARCHITECTURE_arm64
template<int syscall_num>
requires (syscall_num != -1)
uint64_t SyscallPassthrough0(FEXCore::Core::CpuStateFrame* Frame) {
  register uint64_t x0 asm("x0");
  register int x8 asm("x8") = syscall_num;
  __asm volatile(R"(
    svc #0;
  )"
                 : "=r"(x0)
                 : "r"(x8)
                 : "memory");
  return x0;
}

template<int syscall_num>
requires (syscall_num != -1)
uint64_t SyscallPassthrough1(FEXCore::Core::CpuStateFrame* Frame, uint64_t arg1) {
  register uint64_t x0 asm("x0") = arg1;
  register int x8 asm("x8") = syscall_num;
  __asm volatile(R"(
    svc #0;
  )"
                 : "=r"(x0)
                 : "r"(x8), "r"(x0)
                 : "memory");
  return x0;
}

template<int syscall_num>
requires (syscall_num != -1)
uint64_t SyscallPassthrough2(FEXCore::Core::CpuStateFrame* Frame, uint64_t arg1, uint64_t arg2) {
  register uint64_t x0 asm("x0") = arg1;
  register uint64_t x1 asm("x1") = arg2;
  register int x8 asm("x8") = syscall_num;
  __asm volatile(R"(
    svc #0;
  )"
                 : "=r"(x0)
                 : "r"(x8), "r"(x0), "r"(x1)
                 : "memory");
  return x0;
}

template<int syscall_num>
requires (syscall_num != -1)
uint64_t SyscallPassthrough3(FEXCore::Core::CpuStateFrame* Frame, uint64_t arg1, uint64_t arg2, uint64_t arg3) {
  register uint64_t x0 asm("x0") = arg1;
  register uint64_t x1 asm("x1") = arg2;
  register uint64_t x2 asm("x2") = arg3;
  register int x8 asm("x8") = syscall_num;
  __asm volatile(R"(
    svc #0;
  )"
                 : "=r"(x0)
                 : "r"(x8), "r"(x0), "r"(x1), "r"(x2)
                 : "memory");
  return x0;
}

template<int syscall_num>
requires (syscall_num != -1)
uint64_t SyscallPassthrough4(FEXCore::Core::CpuStateFrame* Frame, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4) {
  register uint64_t x0 asm("x0") = arg1;
  register uint64_t x1 asm("x1") = arg2;
  register uint64_t x2 asm("x2") = arg3;
  register uint64_t x3 asm("x3") = arg4;
  register int x8 asm("x8") = syscall_num;
  __asm volatile(R"(
    svc #0;
  )"
                 : "=r"(x0)
                 : "r"(x8), "r"(x0), "r"(x1), "r"(x2), "r"(x3)
                 : "memory");
  return x0;
}

template<int syscall_num>
requires (syscall_num != -1)
uint64_t SyscallPassthrough5(FEXCore::Core::CpuStateFrame* Frame, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5) {
  register uint64_t x0 asm("x0") = arg1;
  register uint64_t x1 asm("x1") = arg2;
  register uint64_t x2 asm("x2") = arg3;
  register uint64_t x3 asm("x3") = arg4;
  register uint64_t x4 asm("x4") = arg5;
  register int x8 asm("x8") = syscall_num;
  __asm volatile(R"(
    svc #0;
  )"
                 : "=r"(x0)
                 : "r"(x8), "r"(x0), "r"(x1), "r"(x2), "r"(x3), "r"(x4)
                 : "memory");
  return x0;
}

template<int syscall_num>
requires (syscall_num != -1)
uint64_t SyscallPassthrough6(FEXCore::Core::CpuStateFrame* Frame, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5,
                             uint64_t arg6) {
  register uint64_t x0 asm("x0") = arg1;
  register uint64_t x1 asm("x1") = arg2;
  register uint64_t x2 asm("x2") = arg3;
  register uint64_t x3 asm("x3") = arg4;
  register uint64_t x4 asm("x4") = arg5;
  register uint64_t x5 asm("x5") = arg6;
  register int x8 asm("x8") = syscall_num;
  __asm volatile(R"(
    svc #0;
  )"
                 : "=r"(x0)
                 : "r"(x8), "r"(x0), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                 : "memory");
  return x0;
}

template<int syscall_num>
requires (syscall_num != -1)
uint64_t SyscallPassthrough7(FEXCore::Core::CpuStateFrame* Frame, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5,
                             uint64_t arg6, uint64_t arg7) {
  register uint64_t x0 asm("x0") = arg1;
  register uint64_t x1 asm("x1") = arg2;
  register uint64_t x2 asm("x2") = arg3;
  register uint64_t x3 asm("x3") = arg4;
  register uint64_t x4 asm("x4") = arg5;
  register uint64_t x5 asm("x5") = arg6;
  register uint64_t x6 asm("x6") = arg7;
  register int x8 asm("x8") = syscall_num;
  __asm volatile(R"(
    svc #0;
  )"
                 : "=r"(x0)
                 : "r"(x8), "r"(x0), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6)
                 : "memory");
  return x0;
}
#else
template<int syscall_num>
requires (syscall_num != -1)
uint64_t SyscallPassthrough0(FEXCore::Core::CpuStateFrame* Frame) {
  uint64_t Result = ::syscall(syscall_num);
  SYSCALL_ERRNO();
}

template<int syscall_num>
requires (syscall_num != -1)
uint64_t SyscallPassthrough1(FEXCore::Core::CpuStateFrame* Frame, uint64_t arg1) {
  uint64_t Result = ::syscall(syscall_num, arg1);
  SYSCALL_ERRNO();
}

template<int syscall_num>
requires (syscall_num != -1)
uint64_t SyscallPassthrough2(FEXCore::Core::CpuStateFrame* Frame, uint64_t arg1, uint64_t arg2) {
  uint64_t Result = ::syscall(syscall_num, arg1, arg2);
  SYSCALL_ERRNO();
}

template<int syscall_num>
requires (syscall_num != -1)
uint64_t SyscallPassthrough3(FEXCore::Core::CpuStateFrame* Frame, uint64_t arg1, uint64_t arg2, uint64_t arg3) {
  uint64_t Result = ::syscall(syscall_num, arg1, arg2, arg3);
  SYSCALL_ERRNO();
}

template<int syscall_num>
requires (syscall_num != -1)
uint64_t SyscallPassthrough4(FEXCore::Core::CpuStateFrame* Frame, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4) {
  uint64_t Result = ::syscall(syscall_num, arg1, arg2, arg3, arg4);
  SYSCALL_ERRNO();
}

template<int syscall_num>
requires (syscall_num != -1)
uint64_t SyscallPassthrough5(FEXCore::Core::CpuStateFrame* Frame, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5) {
  uint64_t Result = ::syscall(syscall_num, arg1, arg2, arg3, arg4, arg5);
  SYSCALL_ERRNO();
}

template<int syscall_num>
requires (syscall_num != -1)
uint64_t SyscallPassthrough6(FEXCore::Core::CpuStateFrame* Frame, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5,
                             uint64_t arg6) {
  uint64_t Result = ::syscall(syscall_num, arg1, arg2, arg3, arg4, arg5, arg6);
  SYSCALL_ERRNO();
}

#if !ARCHITECTURE_wasm64
template<int syscall_num>
requires (syscall_num != -1)
uint64_t SyscallPassthrough7(FEXCore::Core::CpuStateFrame* Frame, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5,
                             uint64_t arg6, uint64_t arg7) {
  uint64_t Result = ::syscall(syscall_num, arg1, arg2, arg3, arg4, arg5, arg6, arg7);
  SYSCALL_ERRNO();
}
#endif
#endif

#if ARCHITECTURE_wasm64
static bool WouldZygoteInProcessFatalSelfSignal(FEXCore::Core::CpuStateFrame* Frame, int Signal) noexcept {
  if (__builtin_expect(!Wafex::IsZygoteInProcessActive(), 1) || Signal <= 0 || Signal > 64 ||
      Signal > static_cast<int>(FEX::HLE::SignalDelegator::MAX_SIGNALS)) {
    return false;
  }
  auto* Handler = FEX::HLE::_SyscallHandler;
  if (Handler != nullptr && Handler->TM.GetThreads()->size() > 1) {
    return false;
  }
  if (Signal == SIGKILL) {
    return true;
  }
  // Ignore / stop / continue signals do not terminate under SIG_DFL.
  if (Signal == SIGCHLD || Signal == SIGURG || Signal == SIGWINCH || Signal == SIGCONT ||
      Signal == SIGSTOP || Signal == SIGTSTP || Signal == SIGTTIN || Signal == SIGTTOU) {
    return false;
  }
  auto* ThreadObject = Frame ? FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame) : nullptr;
  auto* Delegator = Handler ? Handler->GetSignalDelegator() : nullptr;
  if (!ThreadObject || !Delegator) {
    return false;
  }
  const uint64_t Bit = uint64_t {1} << (Signal - 1);
  if ((ThreadObject->SignalInfo.CurrentSignalMask.Val & Bit) != 0) {
    return false;
  }
  FEX::HLE::GuestSigAction Act {};
  if (Delegator->RegisterGuestSignalHandler(Signal, nullptr, &Act) != 0) {
    return false;
  }
  return Act.sigaction_handler.handler == SIG_DFL;
}

static bool TryHandleZygoteInProcessFatalSelfSignal(FEXCore::Core::CpuStateFrame* Frame, int Signal) noexcept {
  if (!WouldZygoteInProcessFatalSelfSignal(Frame, Signal)) {
    return false;
  }
  return Wafex::TryExitZygoteInProcess(128 + Signal);
}
#endif

static void RegisterCommon(FEX::HLE::SyscallHandler* Handler) {
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(read, WafexGuestRead);
  REGISTER_SYSCALL_IMPL(write, WafexGuestWrite);
#else
  REGISTER_SYSCALL_IMPL(read, SyscallPassthrough3<SYSCALL_DEF(read)>);
  REGISTER_SYSCALL_IMPL(write, SyscallPassthrough3<SYSCALL_DEF(write)>);
#endif
  REGISTER_SYSCALL_IMPL(lseek, SyscallPassthrough3<SYSCALL_DEF(lseek)>);
  REGISTER_SYSCALL_IMPL(sched_yield, SyscallPassthrough0<SYSCALL_DEF(sched_yield)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(msync, WafexGuestMsync64);
  REGISTER_SYSCALL_IMPL_X32(msync, [](FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Address, std::uint32_t Length,
                                      std::int32_t Flags) -> std::uint64_t {
    return WafexGuestMsync64(Frame, static_cast<std::uint64_t>(Address), static_cast<std::uint64_t>(Length),
                               static_cast<std::uint32_t>(Flags));
  });
#else
  REGISTER_SYSCALL_IMPL(msync, SyscallPassthrough3<SYSCALL_DEF(msync)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(mincore, WafexGuestMincore64);
  REGISTER_SYSCALL_IMPL_X32(mincore, [](FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Address, std::uint32_t Length,
                                        std::uint32_t VectorAddress) -> std::uint64_t {
    return WafexGuestMincore64(Frame, static_cast<std::uint64_t>(Address), static_cast<std::uint64_t>(Length),
                                 static_cast<std::uint64_t>(VectorAddress));
  });
#else
  REGISTER_SYSCALL_IMPL(mincore, SyscallPassthrough3<SYSCALL_DEF(mincore)>);
#endif
  REGISTER_SYSCALL_IMPL(shmget, SyscallPassthrough3<SYSCALL_DEF(shmget)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(shmctl, WafexGuestShmctl64);
  REGISTER_SYSCALL_IMPL_X32(shmctl, WafexGuestShmctlDirect32);
#else
  REGISTER_SYSCALL_IMPL(shmctl, SyscallPassthrough3<SYSCALL_DEF(shmctl)>);
#endif
  REGISTER_SYSCALL_IMPL(getpid, SyscallPassthrough0<SYSCALL_DEF(getpid)>);
  REGISTER_SYSCALL_IMPL(socket, SyscallPassthrough3<SYSCALL_DEF(socket)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(connect, WafexGuestConnect);
#else
  REGISTER_SYSCALL_IMPL(connect, SyscallPassthrough3<SYSCALL_DEF(connect)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(sendto, WafexGuestSendTo);
  REGISTER_SYSCALL_IMPL(recvfrom, WafexGuestRecvFrom);
#else
  REGISTER_SYSCALL_IMPL(sendto, SyscallPassthrough6<SYSCALL_DEF(sendto)>);
  REGISTER_SYSCALL_IMPL(recvfrom, SyscallPassthrough6<SYSCALL_DEF(recvfrom)>);
#endif
  REGISTER_SYSCALL_IMPL(shutdown, SyscallPassthrough2<SYSCALL_DEF(shutdown)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(bind, WafexGuestBind);
#else
  REGISTER_SYSCALL_IMPL(bind, SyscallPassthrough3<SYSCALL_DEF(bind)>);
#endif
  REGISTER_SYSCALL_IMPL(listen, SyscallPassthrough2<SYSCALL_DEF(listen)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(getsockname, WafexGuestGetSockName);
  REGISTER_SYSCALL_IMPL(getpeername, WafexGuestGetPeerName);
  REGISTER_SYSCALL_IMPL(socketpair, WafexGuestSocketPair);
#else
  REGISTER_SYSCALL_IMPL(getsockname, SyscallPassthrough3<SYSCALL_DEF(getsockname)>);
  REGISTER_SYSCALL_IMPL(getpeername, SyscallPassthrough3<SYSCALL_DEF(getpeername)>);
  REGISTER_SYSCALL_IMPL(socketpair, SyscallPassthrough4<SYSCALL_DEF(socketpair)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(kill, [](FEXCore::Core::CpuStateFrame* Frame, pid_t Pid, int Sig) -> uint64_t {
    if (Wafex::IsZygoteInProcessActive() && Pid == ::getpid() && TryHandleZygoteInProcessFatalSelfSignal(Frame, Sig)) {
      return 0;
    }
    // For caller's own process group (Pid == 0 or Pid == -getpgrp()), still
    // deliver the signal through the kernel to all other group members while
    // converting self's fatal SIG_DFL into a cooperative in-process exit so
    // the zygote server survives.
    if (Wafex::IsZygoteInProcessActive() && Sig != SIGKILL &&
        (Pid == 0 || (Pid < -1 && Pid == -::getpgrp())) &&
        WouldZygoteInProcessFatalSelfSignal(Frame, Sig)) {
      sigset_t Mask {};
      sigset_t OldMask {};
      ::sigemptyset(&Mask);
      ::sigaddset(&Mask, Sig);
      if (::sigprocmask(SIG_BLOCK, &Mask, &OldMask) == 0) {
        const uint64_t Res = SyscallPassthrough2<SYSCALL_DEF(kill)>(Frame, static_cast<uint64_t>(Pid), static_cast<uint64_t>(Sig));
        struct timespec ZeroTs {};
        while (::sigtimedwait(&Mask, nullptr, &ZeroTs) < 0 && errno == EINTR) {
        }
        (void)::sigprocmask(SIG_SETMASK, &OldMask, nullptr);
        if (Res == 0) {
          (void)Wafex::TryExitZygoteInProcess(128 + Sig);
        }
        return Res;
      }
    }
    return SyscallPassthrough2<SYSCALL_DEF(kill)>(Frame, static_cast<uint64_t>(Pid), static_cast<uint64_t>(Sig));
  });
#else
  REGISTER_SYSCALL_IMPL(kill, SyscallPassthrough2<SYSCALL_DEF(kill)>);
#endif
  REGISTER_SYSCALL_IMPL(semget, SyscallPassthrough3<SYSCALL_DEF(semget)>);
  REGISTER_SYSCALL_IMPL(msgget, SyscallPassthrough2<SYSCALL_DEF(msgget)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(msgsnd, WafexGuestMsgsnd64);
  REGISTER_SYSCALL_IMPL_X32(msgsnd, WafexGuestMsgsnd32);
  REGISTER_SYSCALL_IMPL_X64(msgrcv, WafexGuestMsgrcv64);
  REGISTER_SYSCALL_IMPL_X32(msgrcv, WafexGuestMsgrcv32);
  REGISTER_SYSCALL_IMPL_X64(msgctl, WafexGuestMsgctl64);
  REGISTER_SYSCALL_IMPL_X32(msgctl, WafexGuestMsgctlDirect32);
#else
  REGISTER_SYSCALL_IMPL(msgsnd, SyscallPassthrough4<SYSCALL_DEF(msgsnd)>);
  REGISTER_SYSCALL_IMPL(msgrcv, SyscallPassthrough5<SYSCALL_DEF(msgrcv)>);
  REGISTER_SYSCALL_IMPL(msgctl, SyscallPassthrough3<SYSCALL_DEF(msgctl)>);
#endif
  REGISTER_SYSCALL_IMPL(flock, SyscallPassthrough2<SYSCALL_DEF(flock)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(fsync, [](FEXCore::Core::CpuStateFrame* Frame, int32_t FD) -> uint64_t {
    return WafexGuestSyncFile(Frame, FD, false);
  });
  REGISTER_SYSCALL_IMPL(fdatasync, [](FEXCore::Core::CpuStateFrame* Frame, int32_t FD) -> uint64_t {
    return WafexGuestSyncFile(Frame, FD, true);
  });
#else
  REGISTER_SYSCALL_IMPL(fsync, SyscallPassthrough1<SYSCALL_DEF(fsync)>);
  REGISTER_SYSCALL_IMPL(fdatasync, SyscallPassthrough1<SYSCALL_DEF(fdatasync)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(truncate, FEX::HLE::WafexTruncate);
#else
  REGISTER_SYSCALL_IMPL(truncate, SyscallPassthrough2<SYSCALL_DEF(truncate)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(getcwd, WafexGuestGetcwd);
  REGISTER_SYSCALL_IMPL(chdir, WafexGuestChdir);
#else
  REGISTER_SYSCALL_IMPL(getcwd, SyscallPassthrough2<SYSCALL_DEF(getcwd)>);
  REGISTER_SYSCALL_IMPL(chdir, SyscallPassthrough1<SYSCALL_DEF(chdir)>);
#endif
  REGISTER_SYSCALL_IMPL(fchdir, SyscallPassthrough1<SYSCALL_DEF(fchdir)>);
  REGISTER_SYSCALL_IMPL(fchmod, SyscallPassthrough2<SYSCALL_DEF(fchmod)>);
  REGISTER_SYSCALL_IMPL(fchown, SyscallPassthrough3<SYSCALL_DEF(fchown)>);
  REGISTER_SYSCALL_IMPL(umask, SyscallPassthrough1<SYSCALL_DEF(umask)>);
  REGISTER_SYSCALL_IMPL(getuid, SyscallPassthrough0<SYSCALL_DEF(getuid)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(syslog, WafexGuestSyslog64);
  REGISTER_SYSCALL_IMPL_X32(syslog, WafexGuestSyslog32);
#else
  REGISTER_SYSCALL_IMPL(syslog, SyscallPassthrough3<SYSCALL_DEF(syslog)>);
#endif
  REGISTER_SYSCALL_IMPL(getgid, SyscallPassthrough0<SYSCALL_DEF(getgid)>);
  REGISTER_SYSCALL_IMPL(setuid, SyscallPassthrough1<SYSCALL_DEF(setuid)>);
  REGISTER_SYSCALL_IMPL(setgid, SyscallPassthrough1<SYSCALL_DEF(setgid)>);
  REGISTER_SYSCALL_IMPL(geteuid, SyscallPassthrough0<SYSCALL_DEF(geteuid)>);
  REGISTER_SYSCALL_IMPL(getegid, SyscallPassthrough0<SYSCALL_DEF(getegid)>);
  REGISTER_SYSCALL_IMPL(setpgid, SyscallPassthrough2<SYSCALL_DEF(setpgid)>);
  REGISTER_SYSCALL_IMPL(getppid, SyscallPassthrough0<SYSCALL_DEF(getppid)>);
  REGISTER_SYSCALL_IMPL(setsid, SyscallPassthrough0<SYSCALL_DEF(setsid)>);
  REGISTER_SYSCALL_IMPL(setreuid, SyscallPassthrough2<SYSCALL_DEF(setreuid)>);
  REGISTER_SYSCALL_IMPL(setregid, SyscallPassthrough2<SYSCALL_DEF(setregid)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(getgroups, WafexGuestGetgroups64);
  REGISTER_SYSCALL_IMPL_X32(getgroups, WafexGuestGetgroups16);
#else
  REGISTER_SYSCALL_IMPL(getgroups, SyscallPassthrough2<SYSCALL_DEF(getgroups)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(setgroups, WafexGuestSetgroups64);
  REGISTER_SYSCALL_IMPL_X32(setgroups, WafexGuestSetgroups16);
#else
  REGISTER_SYSCALL_IMPL(setgroups, SyscallPassthrough2<SYSCALL_DEF(setgroups)>);
#endif
  REGISTER_SYSCALL_IMPL(setresuid, SyscallPassthrough3<SYSCALL_DEF(setresuid)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(getresuid, WafexGuestGetresuid64);
  REGISTER_SYSCALL_IMPL_X32(getresuid, WafexGuestGetresuid16);
#else
  REGISTER_SYSCALL_IMPL(getresuid, SyscallPassthrough3<SYSCALL_DEF(getresuid)>);
#endif
  REGISTER_SYSCALL_IMPL(setresgid, SyscallPassthrough3<SYSCALL_DEF(setresgid)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(getresgid, WafexGuestGetresgid64);
  REGISTER_SYSCALL_IMPL_X32(getresgid, WafexGuestGetresgid16);
#else
  REGISTER_SYSCALL_IMPL(getresgid, SyscallPassthrough3<SYSCALL_DEF(getresgid)>);
#endif
  REGISTER_SYSCALL_IMPL(getpgid, SyscallPassthrough1<SYSCALL_DEF(getpgid)>);
  REGISTER_SYSCALL_IMPL(setfsuid, SyscallPassthrough1<SYSCALL_DEF(setfsuid)>);
  REGISTER_SYSCALL_IMPL(setfsgid, SyscallPassthrough1<SYSCALL_DEF(setfsgid)>);
  REGISTER_SYSCALL_IMPL(getsid, SyscallPassthrough1<SYSCALL_DEF(getsid)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(capget, WafexGuestCapget64);
  REGISTER_SYSCALL_IMPL_X64(capset, WafexGuestCapset64);
  REGISTER_SYSCALL_IMPL_X32(capget, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestHeader, uint32_t GuestData) -> uint64_t {
    return WafexGuestCapget64(Frame, GuestHeader, GuestData);
  });
  REGISTER_SYSCALL_IMPL_X32(capset, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestHeader, uint32_t GuestData) -> uint64_t {
    return WafexGuestCapset64(Frame, GuestHeader, GuestData);
  });
#else
  REGISTER_SYSCALL_IMPL(capget, SyscallPassthrough2<SYSCALL_DEF(capget)>);
  REGISTER_SYSCALL_IMPL(capset, SyscallPassthrough2<SYSCALL_DEF(capset)>);
#endif
  REGISTER_SYSCALL_IMPL(getpriority, SyscallPassthrough2<SYSCALL_DEF(getpriority)>);
  REGISTER_SYSCALL_IMPL(setpriority, SyscallPassthrough3<SYSCALL_DEF(setpriority)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(sched_setparam, WafexGuestSchedSetparam);
  REGISTER_SYSCALL_IMPL(sched_getparam, WafexGuestSchedGetparam);
  REGISTER_SYSCALL_IMPL(sched_setscheduler, WafexGuestSchedSetscheduler);
#else
  REGISTER_SYSCALL_IMPL(sched_setparam, SyscallPassthrough2<SYSCALL_DEF(sched_setparam)>);
  REGISTER_SYSCALL_IMPL(sched_getparam, SyscallPassthrough2<SYSCALL_DEF(sched_getparam)>);
  REGISTER_SYSCALL_IMPL(sched_setscheduler, SyscallPassthrough3<SYSCALL_DEF(sched_setscheduler)>);
#endif
  REGISTER_SYSCALL_IMPL(sched_getscheduler, SyscallPassthrough1<SYSCALL_DEF(sched_getscheduler)>);
  REGISTER_SYSCALL_IMPL(sched_get_priority_max, SyscallPassthrough1<SYSCALL_DEF(sched_get_priority_max)>);
  REGISTER_SYSCALL_IMPL(sched_get_priority_min, SyscallPassthrough1<SYSCALL_DEF(sched_get_priority_min)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(mlock, WafexGuestMlock64);
  REGISTER_SYSCALL_IMPL_X32(mlock, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t Addr, uint32_t Len) -> uint64_t {
    return WafexGuestMlock64(Frame, static_cast<uint64_t>(Addr), static_cast<uint64_t>(Len));
  });
  REGISTER_SYSCALL_IMPL_X64(munlock, WafexGuestMunlock64);
  REGISTER_SYSCALL_IMPL_X32(munlock, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t Addr, uint32_t Len) -> uint64_t {
    return WafexGuestMunlock64(Frame, static_cast<uint64_t>(Addr), static_cast<uint64_t>(Len));
  });
  REGISTER_SYSCALL_IMPL(sync, SyscallPassthrough0<SYSCALL_DEF(sync)>);
  REGISTER_SYSCALL_IMPL_X64(acct, WafexGuestAcct64);
  REGISTER_SYSCALL_IMPL_X32(acct, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestFilename) -> uint64_t {
    return WafexGuestAcct64(Frame, static_cast<uint64_t>(GuestFilename));
  });
#else
  REGISTER_SYSCALL_IMPL(mlock, SyscallPassthrough2<SYSCALL_DEF(mlock)>);
  REGISTER_SYSCALL_IMPL(munlock, SyscallPassthrough2<SYSCALL_DEF(munlock)>);
  REGISTER_SYSCALL_IMPL(sync, SyscallPassthrough0<SYSCALL_DEF(sync)>);
  REGISTER_SYSCALL_IMPL(acct, SyscallPassthrough1<SYSCALL_DEF(acct)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(chroot, [](FEXCore::Core::CpuStateFrame* Frame, uint64_t Path) -> uint64_t {
    return WafexChroot(Frame, &FEX::HLE::_SyscallHandler->FM, Path);
  });
  REGISTER_SYSCALL_IMPL_X32(chroot, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t Path) -> uint64_t {
    return WafexChroot(Frame, &FEX::HLE::_SyscallHandler->FM, static_cast<uint64_t>(Path));
  });
  REGISTER_SYSCALL_IMPL_X64(pivot_root, [](FEXCore::Core::CpuStateFrame* Frame, uint64_t NewRoot, uint64_t PutOld) -> uint64_t {
    return WafexPivotRoot(Frame, &FEX::HLE::_SyscallHandler->FM, NewRoot, PutOld);
  });
  REGISTER_SYSCALL_IMPL_X32(pivot_root, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t NewRoot, uint32_t PutOld) -> uint64_t {
    return WafexPivotRoot(Frame, &FEX::HLE::_SyscallHandler->FM, static_cast<uint64_t>(NewRoot), static_cast<uint64_t>(PutOld));
  });
  REGISTER_SYSCALL_IMPL_X64(mount,
                            [](FEXCore::Core::CpuStateFrame* Frame, const char* Source, const char* Target, const char* Filesystem,
                               unsigned long Flags, const void* Data) -> uint64_t {
                              return WafexMount(Frame, &FEX::HLE::_SyscallHandler->FM,
                                                  static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Source)),
                                                  static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Target)),
                                                  static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Filesystem)),
                                                  static_cast<uint64_t>(Flags), static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Data)));
                            });
  REGISTER_SYSCALL_IMPL_X32(mount,
                            [](FEXCore::Core::CpuStateFrame* Frame, const char* Source, const char* Target, const char* Filesystem,
                               unsigned long Flags, const void* Data) -> uint64_t {
                              return WafexMount(Frame, &FEX::HLE::_SyscallHandler->FM,
                                                  static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Source)),
                                                  static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Target)),
                                                  static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Filesystem)),
                                                  static_cast<uint64_t>(Flags), static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Data)));
                            });
  REGISTER_SYSCALL_IMPL_X64(umount2, [](FEXCore::Core::CpuStateFrame* Frame, const char* Target, int32_t Flags) -> uint64_t {
    return WafexUmount2(Frame, &FEX::HLE::_SyscallHandler->FM, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Target)), Flags);
  });
  REGISTER_SYSCALL_IMPL_X32(umount2, [](FEXCore::Core::CpuStateFrame* Frame, const char* Target, int32_t Flags) -> uint64_t {
    return WafexUmount2(Frame, &FEX::HLE::_SyscallHandler->FM, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Target)), Flags);
  });
#else
  REGISTER_SYSCALL_IMPL(pivot_root, SyscallPassthrough2<SYSCALL_DEF(pivot_root)>);
  REGISTER_SYSCALL_IMPL(chroot, SyscallPassthrough1<SYSCALL_DEF(chroot)>);
  REGISTER_SYSCALL_IMPL(mount, SyscallPassthrough5<SYSCALL_DEF(mount)>);
  REGISTER_SYSCALL_IMPL(umount2, SyscallPassthrough2<SYSCALL_DEF(umount2)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(swapon, WafexGuestSwapon64);
  REGISTER_SYSCALL_IMPL_X32(swapon, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestPath, int32_t SwapFlags) -> uint64_t {
    return WafexGuestSwapon64(Frame, static_cast<uint64_t>(GuestPath), SwapFlags);
  });
  REGISTER_SYSCALL_IMPL_X64(swapoff, WafexGuestSwapoff64);
  REGISTER_SYSCALL_IMPL_X32(swapoff, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestPath) -> uint64_t {
    return WafexGuestSwapoff64(Frame, static_cast<uint64_t>(GuestPath));
  });
#else
  REGISTER_SYSCALL_IMPL(swapon, SyscallPassthrough2<SYSCALL_DEF(swapon)>);
  REGISTER_SYSCALL_IMPL(swapoff, SyscallPassthrough1<SYSCALL_DEF(swapoff)>);
#endif
  REGISTER_SYSCALL_IMPL(gettid, SyscallPassthrough0<SYSCALL_DEF(gettid)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(
    fsetxattr, [](FEXCore::Core::CpuStateFrame* Frame, int FD, const char* Name, const void* Value, size_t Size, int Flags) -> uint64_t {
      return FEX::HLE::WafexFSetxattr(Frame, FD, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Name)),
                                        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Value)), Size, Flags);
    });
  REGISTER_SYSCALL_IMPL(fgetxattr, [](FEXCore::Core::CpuStateFrame* Frame, int FD, const char* Name, void* Value, size_t Size) -> uint64_t {
    return FEX::HLE::WafexFGetxattr(Frame, FD, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Name)),
                                      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Value)), Size);
  });
  REGISTER_SYSCALL_IMPL(flistxattr, [](FEXCore::Core::CpuStateFrame* Frame, int FD, char* List, size_t Size) -> uint64_t {
    return FEX::HLE::WafexFListxattr(Frame, FD, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(List)), Size);
  });
  REGISTER_SYSCALL_IMPL(fremovexattr, [](FEXCore::Core::CpuStateFrame* Frame, int FD, const char* Name) -> uint64_t {
    return FEX::HLE::WafexFRemovexattr(Frame, FD, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Name)));
  });
#else
  REGISTER_SYSCALL_IMPL(fsetxattr, SyscallPassthrough5<SYSCALL_DEF(fsetxattr)>);
  REGISTER_SYSCALL_IMPL(fgetxattr, SyscallPassthrough4<SYSCALL_DEF(fgetxattr)>);
  REGISTER_SYSCALL_IMPL(flistxattr, SyscallPassthrough3<SYSCALL_DEF(flistxattr)>);
  REGISTER_SYSCALL_IMPL(fremovexattr, SyscallPassthrough2<SYSCALL_DEF(fremovexattr)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(tkill, [](FEXCore::Core::CpuStateFrame* Frame, pid_t Tid, int Sig) -> uint64_t {
    if (Wafex::IsZygoteInProcessActive() && Tid == static_cast<pid_t>(::syscall(SYS_gettid)) &&
        TryHandleZygoteInProcessFatalSelfSignal(Frame, Sig)) {
      return 0;
    }
    return SyscallPassthrough2<SYSCALL_DEF(tkill)>(Frame, static_cast<uint64_t>(Tid), static_cast<uint64_t>(Sig));
  });
#else
  REGISTER_SYSCALL_IMPL(tkill, SyscallPassthrough2<SYSCALL_DEF(tkill)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(sched_setaffinity, WafexGuestSchedSetaffinity);
  REGISTER_SYSCALL_IMPL_X32(sched_setaffinity, WafexGuestSchedSetaffinity32);
  REGISTER_SYSCALL_IMPL_X64(sched_getaffinity, WafexGuestSchedGetaffinity);
  REGISTER_SYSCALL_IMPL_X32(sched_getaffinity, WafexGuestSchedGetaffinity32);
#else
  REGISTER_SYSCALL_IMPL(sched_setaffinity, SyscallPassthrough3<SYSCALL_DEF(sched_setaffinity)>);
  REGISTER_SYSCALL_IMPL(sched_getaffinity, SyscallPassthrough3<SYSCALL_DEF(sched_getaffinity)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(io_setup, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t nr_events, uint64_t ctxp) -> uint64_t {
    return WafexGuestIoSetup(Frame, nr_events, ctxp, false);
  });
  REGISTER_SYSCALL_IMPL_X32(io_setup, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t nr_events, uint32_t ctxp) -> uint64_t {
    return WafexGuestIoSetup(Frame, nr_events, ctxp, true);
  });
  REGISTER_SYSCALL_IMPL_X64(io_destroy, WafexGuestIoDestroy);
  REGISTER_SYSCALL_IMPL_X32(io_destroy, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t ctx) -> uint64_t {
    return WafexGuestIoDestroy(Frame, ctx);
  });
  REGISTER_SYSCALL_IMPL_X64(io_submit, [](FEXCore::Core::CpuStateFrame* Frame, uint64_t ctx, int64_t nr, uint64_t iocbpp) -> uint64_t {
    return WafexGuestIoSubmit(Frame, ctx, nr, iocbpp, false);
  });
  REGISTER_SYSCALL_IMPL_X32(io_submit, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t ctx, int32_t nr, uint32_t iocbpp) -> uint64_t {
    return WafexGuestIoSubmit(Frame, ctx, nr, iocbpp, true);
  });
  REGISTER_SYSCALL_IMPL_X64(io_cancel, WafexGuestIoCancel);
  REGISTER_SYSCALL_IMPL_X32(io_cancel, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t ctx, uint32_t iocb, uint32_t result) -> uint64_t {
    return WafexGuestIoCancel(Frame, ctx, iocb, result);
  });
#else
  REGISTER_SYSCALL_IMPL(io_setup, SyscallPassthrough2<SYSCALL_DEF(io_setup)>);
  REGISTER_SYSCALL_IMPL(io_destroy, SyscallPassthrough1<SYSCALL_DEF(io_destroy)>);
  REGISTER_SYSCALL_IMPL(io_submit, SyscallPassthrough3<SYSCALL_DEF(io_submit)>);
  REGISTER_SYSCALL_IMPL(io_cancel, SyscallPassthrough3<SYSCALL_DEF(io_cancel)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(remap_file_pages, WafexGuestRemapFilePages64);
  REGISTER_SYSCALL_IMPL_X32(remap_file_pages, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t Addr, uint32_t Size, int32_t Prot,
                                                 uint32_t Pgoff, uint32_t Flags) -> uint64_t {
    return WafexGuestRemapFilePages64(Frame, static_cast<uint64_t>(Addr), static_cast<uint64_t>(Size), Prot,
                                        static_cast<uint64_t>(Pgoff), Flags);
  });
#else
  REGISTER_SYSCALL_IMPL(remap_file_pages, SyscallPassthrough5<SYSCALL_DEF(remap_file_pages)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(timer_getoverrun, WafexGuestTimerGetoverrun);
  REGISTER_SYSCALL_IMPL(timer_delete, WafexGuestTimerDelete);
#else
  REGISTER_SYSCALL_IMPL(timer_getoverrun, SyscallPassthrough1<SYSCALL_DEF(timer_getoverrun)>);
  REGISTER_SYSCALL_IMPL(timer_delete, SyscallPassthrough1<SYSCALL_DEF(timer_delete)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(tgkill, [](FEXCore::Core::CpuStateFrame* Frame, pid_t Tgid, pid_t Tid, int Sig) -> uint64_t {
    if (Wafex::IsZygoteInProcessActive() && Tgid == ::getpid() && Tid == static_cast<pid_t>(::syscall(SYS_gettid)) &&
        TryHandleZygoteInProcessFatalSelfSignal(Frame, Sig)) {
      return 0;
    }
    return SyscallPassthrough3<SYSCALL_DEF(tgkill)>(
      Frame, static_cast<uint64_t>(Tgid), static_cast<uint64_t>(Tid), static_cast<uint64_t>(Sig));
  });
#else
  REGISTER_SYSCALL_IMPL(tgkill, SyscallPassthrough3<SYSCALL_DEF(tgkill)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(mbind, [](FEXCore::Core::CpuStateFrame* Frame, uint64_t Addr, uint64_t Len, int32_t Mode,
                                      uint64_t Nodemask, uint64_t Maxnode, uint32_t Flags) -> uint64_t {
    return WafexGuestMbind(Frame, Addr, Len, Mode, Nodemask, Maxnode, Flags, false);
  });
  REGISTER_SYSCALL_IMPL_X32(mbind, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t Addr, uint32_t Len, int32_t Mode,
                                      uint32_t Nodemask, uint32_t Maxnode, uint32_t Flags) -> uint64_t {
    return WafexGuestMbind(Frame, Addr, Len, Mode, Nodemask, Maxnode, Flags, true);
  });
  REGISTER_SYSCALL_IMPL_X64(set_mempolicy, [](FEXCore::Core::CpuStateFrame* Frame, int32_t Mode, uint64_t Nodemask,
                                              uint64_t Maxnode) -> uint64_t {
    return WafexGuestSetMempolicy(Frame, Mode, Nodemask, Maxnode, false);
  });
  REGISTER_SYSCALL_IMPL_X32(set_mempolicy, [](FEXCore::Core::CpuStateFrame* Frame, int32_t Mode, uint32_t Nodemask,
                                              uint32_t Maxnode) -> uint64_t {
    return WafexGuestSetMempolicy(Frame, Mode, Nodemask, Maxnode, true);
  });
  REGISTER_SYSCALL_IMPL_X64(get_mempolicy, [](FEXCore::Core::CpuStateFrame* Frame, uint64_t ModeOut, uint64_t NodemaskOut,
                                              uint64_t Maxnode, uint64_t Addr, uint64_t Flags) -> uint64_t {
    return WafexGuestGetMempolicy(Frame, ModeOut, NodemaskOut, Maxnode, Addr, Flags, false);
  });
  REGISTER_SYSCALL_IMPL_X32(get_mempolicy, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t ModeOut, uint32_t NodemaskOut,
                                              uint32_t Maxnode, uint32_t Addr, uint32_t Flags) -> uint64_t {
    return WafexGuestGetMempolicy(Frame, ModeOut, NodemaskOut, Maxnode, Addr, Flags, true);
  });
#else
  REGISTER_SYSCALL_IMPL(mbind, SyscallPassthrough6<SYSCALL_DEF(mbind)>);
  REGISTER_SYSCALL_IMPL(set_mempolicy, SyscallPassthrough3<SYSCALL_DEF(set_mempolicy)>);
  REGISTER_SYSCALL_IMPL(get_mempolicy, SyscallPassthrough5<SYSCALL_DEF(get_mempolicy)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(mq_unlink, WafexGuestMqUnlink64);
  REGISTER_SYSCALL_IMPL_X32(mq_unlink, [](FEXCore::Core::CpuStateFrame* Frame, std::uint32_t GuestName) -> std::uint64_t {
    return WafexGuestMqUnlink64(Frame, GuestName);
  });
#else
  REGISTER_SYSCALL_IMPL(mq_unlink, SyscallPassthrough1<SYSCALL_DEF(mq_unlink)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(add_key, WafexGuestAddKey64);
  REGISTER_SYSCALL_IMPL_X64(request_key, WafexGuestRequestKey64);
  REGISTER_SYSCALL_IMPL_X64(keyctl, WafexGuestKeyctl64);
  REGISTER_SYSCALL_IMPL_X32(add_key, WafexGuestAddKey32);
  REGISTER_SYSCALL_IMPL_X32(request_key, WafexGuestRequestKey32);
  REGISTER_SYSCALL_IMPL_X32(keyctl, WafexGuestKeyctl32);
#else
  REGISTER_SYSCALL_IMPL(add_key, SyscallPassthrough5<SYSCALL_DEF(add_key)>);
  REGISTER_SYSCALL_IMPL(request_key, SyscallPassthrough4<SYSCALL_DEF(request_key)>);
  REGISTER_SYSCALL_IMPL(keyctl, SyscallPassthrough5<SYSCALL_DEF(keyctl)>);
#endif
  REGISTER_SYSCALL_IMPL(ioprio_set, SyscallPassthrough2<SYSCALL_DEF(ioprio_set)>);
  REGISTER_SYSCALL_IMPL(ioprio_get, SyscallPassthrough3<SYSCALL_DEF(ioprio_get)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(inotify_add_watch, WafexGuestInotifyAddWatch64);
  REGISTER_SYSCALL_IMPL_X32(inotify_add_watch, [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                   std::uint32_t GuestPath, std::uint32_t Mask) -> std::uint64_t {
    return WafexGuestInotifyAddWatch64(Frame, FD, static_cast<std::uint64_t>(GuestPath), Mask);
  });
#else
  REGISTER_SYSCALL_IMPL(inotify_add_watch, SyscallPassthrough3<SYSCALL_DEF(inotify_add_watch)>);
#endif
  REGISTER_SYSCALL_IMPL(inotify_rm_watch, SyscallPassthrough2<SYSCALL_DEF(inotify_rm_watch)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(migrate_pages, [](FEXCore::Core::CpuStateFrame* Frame, int32_t Pid, uint64_t Maxnode,
                                              uint64_t OldNodes, uint64_t NewNodes) -> uint64_t {
    return WafexGuestMigratePages(Frame, Pid, Maxnode, OldNodes, NewNodes, false);
  });
  REGISTER_SYSCALL_IMPL_X32(migrate_pages, [](FEXCore::Core::CpuStateFrame* Frame, int32_t Pid, uint32_t Maxnode,
                                              uint32_t OldNodes, uint32_t NewNodes) -> uint64_t {
    return WafexGuestMigratePages(Frame, Pid, Maxnode, OldNodes, NewNodes, true);
  });
#else
  REGISTER_SYSCALL_IMPL(migrate_pages, SyscallPassthrough4<SYSCALL_DEF(migrate_pages)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(mkdirat, [](FEXCore::Core::CpuStateFrame* Frame, int DirFD, const char* Path, mode_t Mode) -> uint64_t {
    return FEX::HLE::WafexMkdirat(Frame, DirFD, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Path)), Mode);
  });
#else
  REGISTER_SYSCALL_IMPL(mkdirat, SyscallPassthrough3<SYSCALL_DEF(mkdirat)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(mknodat, WafexGuestMknodat64);
  REGISTER_SYSCALL_IMPL_X32(mknodat, [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD,
                                         std::uint32_t GuestPath, std::uint32_t Mode,
                                         std::uint32_t Device) -> std::uint64_t {
    return WafexGuestMknodat64(Frame, DirFD, static_cast<std::uint64_t>(GuestPath), Mode, Device);
  });
#else
  REGISTER_SYSCALL_IMPL(mknodat, SyscallPassthrough4<SYSCALL_DEF(mknodat)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(fchownat, WafexGuestFchownat64);
  REGISTER_SYSCALL_IMPL_X32(fchownat, [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD,
                                          std::uint32_t GuestPath, std::uint32_t Owner,
                                          std::uint32_t Group, std::int32_t Flags) -> std::uint64_t {
    return WafexGuestFchownat64(Frame, DirFD, static_cast<std::uint64_t>(GuestPath), Owner, Group, Flags);
  });
#else
  REGISTER_SYSCALL_IMPL(fchownat, SyscallPassthrough5<SYSCALL_DEF(fchownat)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(unlinkat, [](FEXCore::Core::CpuStateFrame* Frame, int DirFD, const char* Path, int Flags) -> uint64_t {
    return FEX::HLE::WafexUnlinkat(Frame, DirFD, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Path)), Flags);
  });
  REGISTER_SYSCALL_IMPL(
    renameat, [](FEXCore::Core::CpuStateFrame* Frame, int OldDirFD, const char* OldPath, int NewDirFD, const char* NewPath) -> uint64_t {
      return FEX::HLE::WafexRenameat(Frame, OldDirFD, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(OldPath)), NewDirFD,
                                       static_cast<uint64_t>(reinterpret_cast<uintptr_t>(NewPath)));
    });
  REGISTER_SYSCALL_IMPL(
    linkat, [](FEXCore::Core::CpuStateFrame* Frame, int OldDirFD, const char* OldPath, int NewDirFD, const char* NewPath, int Flags) -> uint64_t {
      return FEX::HLE::WafexLinkat(Frame, OldDirFD, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(OldPath)), NewDirFD,
                                     static_cast<uint64_t>(reinterpret_cast<uintptr_t>(NewPath)), Flags);
    });
  REGISTER_SYSCALL_IMPL(symlinkat, [](FEXCore::Core::CpuStateFrame* Frame, const char* Target, int NewDirFD, const char* LinkPath) -> uint64_t {
    return FEX::HLE::WafexSymlinkat(Frame, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Target)), NewDirFD,
                                      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(LinkPath)));
  });
  REGISTER_SYSCALL_IMPL(renameat2,
                        [](FEXCore::Core::CpuStateFrame* Frame, int OldDirFD, const char* OldPath, int NewDirFD, const char* NewPath,
                           unsigned int Flags) -> uint64_t {
                          return FEX::HLE::WafexRenameat2(Frame, OldDirFD, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(OldPath)),
                                                            NewDirFD, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(NewPath)), Flags);
                        });
#else
  REGISTER_SYSCALL_IMPL(unlinkat, SyscallPassthrough3<SYSCALL_DEF(unlinkat)>);
  REGISTER_SYSCALL_IMPL(renameat, SyscallPassthrough4<SYSCALL_DEF(renameat)>);
  REGISTER_SYSCALL_IMPL(linkat, SyscallPassthrough5<SYSCALL_DEF(linkat)>);
  REGISTER_SYSCALL_IMPL(symlinkat, SyscallPassthrough3<SYSCALL_DEF(symlinkat)>);
  REGISTER_SYSCALL_IMPL(renameat2, SyscallPassthrough5<SYSCALL_DEF(renameat2)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(fchmodat, WafexGuestFchmodat64);
  REGISTER_SYSCALL_IMPL_X32(fchmodat, [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD,
                                          std::uint32_t GuestPath, std::uint32_t Mode) -> std::uint64_t {
    return WafexGuestFchmodat64(Frame, DirFD, static_cast<std::uint64_t>(GuestPath), Mode);
  });
#else
  REGISTER_SYSCALL_IMPL(fchmodat, SyscallPassthrough3<SYSCALL_DEF(fchmodat)>);
#endif
  REGISTER_SYSCALL_IMPL(unshare, SyscallPassthrough1<SYSCALL_DEF(unshare)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(splice, WafexGuestSplice64);
  REGISTER_SYSCALL_IMPL_X32(splice, WafexGuestSplice32);
#else
  REGISTER_SYSCALL_IMPL(splice, SyscallPassthrough6<SYSCALL_DEF(splice)>);
#endif
  REGISTER_SYSCALL_IMPL(tee, SyscallPassthrough4<SYSCALL_DEF(tee)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(move_pages, [](FEXCore::Core::CpuStateFrame* Frame, int32_t Pid, uint64_t Count, uint64_t Pages,
                                           uint64_t Nodes, uint64_t Status, int32_t Flags) -> uint64_t {
    return WafexGuestMovePages(Frame, Pid, Count, Pages, Nodes, Status, Flags, false);
  });
  REGISTER_SYSCALL_IMPL_X32(move_pages, [](FEXCore::Core::CpuStateFrame* Frame, int32_t Pid, uint32_t Count, uint32_t Pages,
                                           uint32_t Nodes, uint32_t Status, int32_t Flags) -> uint64_t {
    return WafexGuestMovePages(Frame, Pid, Count, Pages, Nodes, Status, Flags, true);
  });
#else
  REGISTER_SYSCALL_IMPL(move_pages, SyscallPassthrough6<SYSCALL_DEF(move_pages)>);
#endif
  REGISTER_SYSCALL_IMPL(timerfd_create, SyscallPassthrough2<SYSCALL_DEF(timerfd_create)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(accept4, WafexGuestAccept4);
#else
  REGISTER_SYSCALL_IMPL(accept4, SyscallPassthrough4<SYSCALL_DEF(accept4)>);
#endif
  REGISTER_SYSCALL_IMPL(eventfd2, SyscallPassthrough2<SYSCALL_DEF(eventfd2)>);
  REGISTER_SYSCALL_IMPL(epoll_create1, SyscallPassthrough1<SYSCALL_DEF(epoll_create1)>);
  REGISTER_SYSCALL_IMPL(inotify_init1, SyscallPassthrough1<SYSCALL_DEF(inotify_init1)>);
  REGISTER_SYSCALL_IMPL(fanotify_init, SyscallPassthrough2<SYSCALL_DEF(fanotify_init)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(fanotify_mark, WafexGuestFanotifyMark64);
  REGISTER_SYSCALL_IMPL_X32(
    fanotify_mark, [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Flags, std::uint32_t MaskLow,
                      std::uint32_t MaskHigh, std::int32_t DirFD, std::uint32_t GuestPath) -> std::uint64_t {
      const std::uint64_t Mask = static_cast<std::uint64_t>(MaskLow) | (static_cast<std::uint64_t>(MaskHigh) << 32);
      return WafexGuestFanotifyMark64(Frame, FD, Flags, Mask, DirFD, GuestPath);
    });
#else
  REGISTER_SYSCALL_IMPL(fanotify_mark, SyscallPassthrough5<SYSCALL_DEF(fanotify_mark)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(
    prlimit_64, [](FEXCore::Core::CpuStateFrame* Frame, uint64_t Pid, uint64_t Resource, uint64_t NewRlimit, uint64_t OldRlimit) -> uint64_t {
      return WafexGuestPrlimit64(Frame, static_cast<int32_t>(Pid), static_cast<uint32_t>(Resource), NewRlimit, OldRlimit);
    });
#else
  REGISTER_SYSCALL_IMPL(prlimit_64, SyscallPassthrough4<SYSCALL_DEF(prlimit_64)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(name_to_handle_at, WafexGuestNameToHandleAt);
  REGISTER_SYSCALL_IMPL_X32(name_to_handle_at, WafexGuestNameToHandleAt32);
  REGISTER_SYSCALL_IMPL_X64(open_by_handle_at, WafexGuestOpenByHandleAt);
  REGISTER_SYSCALL_IMPL_X32(open_by_handle_at, WafexGuestOpenByHandleAt32);
#else
  REGISTER_SYSCALL_IMPL(name_to_handle_at, SyscallPassthrough5<SYSCALL_DEF(name_to_handle_at)>);
  REGISTER_SYSCALL_IMPL(open_by_handle_at, SyscallPassthrough3<SYSCALL_DEF(open_by_handle_at)>);
#endif
  REGISTER_SYSCALL_IMPL(syncfs, SyscallPassthrough1<SYSCALL_DEF(syncfs)>);
  REGISTER_SYSCALL_IMPL(setns, SyscallPassthrough2<SYSCALL_DEF(setns)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(getcpu, WafexGuestGetcpu64);
  REGISTER_SYSCALL_IMPL_X32(getcpu, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t CpuOut, uint32_t NodeOut, uint32_t Cache) -> uint64_t {
    return WafexGuestGetcpu64(Frame, static_cast<uint64_t>(CpuOut), static_cast<uint64_t>(NodeOut), static_cast<uint64_t>(Cache));
  });
#else
  REGISTER_SYSCALL_IMPL(getcpu, SyscallPassthrough3<SYSCALL_DEF(getcpu)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(kcmp, WafexGuestKcmp64);
  REGISTER_SYSCALL_IMPL_X32(kcmp, [](FEXCore::Core::CpuStateFrame* Frame, int32_t Pid1, int32_t Pid2, int32_t Type, uint32_t Idx1,
                                     uint32_t Idx2) -> uint64_t {
    return WafexGuestKcmp64(Frame, Pid1, Pid2, Type, static_cast<uint64_t>(Idx1), static_cast<uint64_t>(Idx2));
  });
#else
  REGISTER_SYSCALL_IMPL(kcmp, SyscallPassthrough5<SYSCALL_DEF(kcmp)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(sched_setattr, WafexGuestSchedSetattr64);
  REGISTER_SYSCALL_IMPL_X32(sched_setattr, [](FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint32_t Attr, uint32_t Flags) -> uint64_t {
    return WafexGuestSchedSetattr64(Frame, PID, static_cast<uint64_t>(Attr), Flags);
  });
  REGISTER_SYSCALL_IMPL_X64(sched_getattr, WafexGuestSchedGetattr64);
  REGISTER_SYSCALL_IMPL_X32(sched_getattr, [](FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint32_t Attr, uint32_t Size, uint32_t Flags) -> uint64_t {
    return WafexGuestSchedGetattr64(Frame, PID, static_cast<uint64_t>(Attr), Size, Flags);
  });
#else
  REGISTER_SYSCALL_IMPL(sched_setattr, SyscallPassthrough3<SYSCALL_DEF(sched_setattr)>);
  REGISTER_SYSCALL_IMPL(sched_getattr, SyscallPassthrough4<SYSCALL_DEF(sched_getattr)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(getrandom, WafexGuestGetrandom);
#else
  REGISTER_SYSCALL_IMPL(getrandom, SyscallPassthrough3<SYSCALL_DEF(getrandom)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(memfd_create, WafexGuestMemfdCreate64);
  REGISTER_SYSCALL_IMPL_X32(memfd_create, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t Name, uint32_t Flags) -> uint64_t {
    return WafexGuestMemfdCreate64(Frame, static_cast<uint64_t>(Name), Flags);
  });
#else
  REGISTER_SYSCALL_IMPL(memfd_create, SyscallPassthrough2<SYSCALL_DEF(memfd_create)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(membarrier, WafexGuestMembarrier64);
#else
  REGISTER_SYSCALL_IMPL(membarrier, SyscallPassthrough2<SYSCALL_DEF(membarrier)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(mlock2, WafexGuestMlock264);
  REGISTER_SYSCALL_IMPL_X32(mlock2, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t Addr, uint32_t Len, uint32_t Flags) -> uint64_t {
    return WafexGuestMlock264(Frame, static_cast<uint64_t>(Addr), static_cast<uint64_t>(Len), Flags);
  });
#else
  REGISTER_SYSCALL_IMPL(mlock2, SyscallPassthrough3<SYSCALL_DEF(mlock2)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(copy_file_range, WafexGuestCopyFileRange64);
  REGISTER_SYSCALL_IMPL_X32(copy_file_range, WafexGuestCopyFileRange32);
#else
  REGISTER_SYSCALL_IMPL(copy_file_range, SyscallPassthrough6<SYSCALL_DEF(copy_file_range)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(pkey_mprotect, WafexGuestPkeyMprotect64);
  REGISTER_SYSCALL_IMPL_X32(pkey_mprotect, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t Addr, uint32_t Len, int32_t Prot,
                                              int32_t Pkey) -> uint64_t {
    return WafexGuestPkeyMprotect64(Frame, static_cast<uint64_t>(Addr), static_cast<uint64_t>(Len), Prot, Pkey);
  });
#else
  REGISTER_SYSCALL_IMPL(pkey_mprotect, SyscallPassthrough4<SYSCALL_DEF(pkey_mprotect)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL(pkey_alloc, WafexGuestPkeyAlloc64);
  REGISTER_SYSCALL_IMPL(pkey_free, WafexGuestPkeyFree64);
#else
  REGISTER_SYSCALL_IMPL(pkey_alloc, SyscallPassthrough2<SYSCALL_DEF(pkey_alloc)>);
  REGISTER_SYSCALL_IMPL(pkey_free, SyscallPassthrough1<SYSCALL_DEF(pkey_free)>);
#endif
  // io_uring can't be emulated as it can pass `epoll_event` objects around.
  // These are 12-byte packed structs on x86/x86-64, but on other architectures are 16-byte.
  // This means the `data` member is at offset 4 on x86, but offset 8 on other architectures, corrupting the data.
  // The queue data is entirely user-controlled, so we can't rewrite data in any sane fashion.
  // This is visible with `node.js` as a hang.
  REGISTER_SYSCALL_IMPL(io_uring_setup, UnimplementedSyscallSafe);
  REGISTER_SYSCALL_IMPL(io_uring_enter, UnimplementedSyscallSafe);
  REGISTER_SYSCALL_IMPL(io_uring_register, UnimplementedSyscallSafe);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(open_tree, WafexGuestOpenTree64);
  REGISTER_SYSCALL_IMPL_X32(open_tree, [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirectoryFD, std::uint32_t Path,
                                          std::uint32_t Flags) -> std::uint64_t {
    return WafexGuestOpenTree64(Frame, DirectoryFD, static_cast<std::uint64_t>(Path), Flags);
  });
#else
  REGISTER_SYSCALL_IMPL(open_tree, SyscallPassthrough3<SYSCALL_DEF(open_tree)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(move_mount, WafexGuestMoveMount64);
  REGISTER_SYSCALL_IMPL_X32(move_mount, [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t FromDirectoryFD, std::uint32_t FromPath,
                                           std::int32_t ToDirectoryFD, std::uint32_t ToPath, std::uint32_t Flags) -> std::uint64_t {
    return WafexGuestMoveMount64(Frame, FromDirectoryFD, static_cast<std::uint64_t>(FromPath), ToDirectoryFD,
                                   static_cast<std::uint64_t>(ToPath), Flags);
  });
#else
  REGISTER_SYSCALL_IMPL(move_mount, SyscallPassthrough5<SYSCALL_DEF(move_mount)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(fsopen, WafexGuestFsopen64);
  REGISTER_SYSCALL_IMPL_X32(fsopen, [](FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FilesystemName,
                                       std::uint32_t Flags) -> std::uint64_t {
    return WafexGuestFsopen64(Frame, static_cast<std::uint64_t>(FilesystemName), Flags);
  });
#else
  REGISTER_SYSCALL_IMPL(fsopen, SyscallPassthrough3<SYSCALL_DEF(fsopen)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(fsconfig, WafexGuestFsconfig64);
  REGISTER_SYSCALL_IMPL_X32(fsconfig, [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                                         std::uint32_t Key, std::uint32_t Value, std::int32_t Auxiliary) -> std::uint64_t {
    return WafexGuestFsconfig64(Frame, FD, Command, static_cast<std::uint64_t>(Key), static_cast<std::uint64_t>(Value), Auxiliary);
  });
#else
  REGISTER_SYSCALL_IMPL(fsconfig, SyscallPassthrough5<SYSCALL_DEF(fsconfig)>);
#endif
  REGISTER_SYSCALL_IMPL(fsmount, SyscallPassthrough3<SYSCALL_DEF(fsmount)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(fspick, WafexGuestFspick64);
  REGISTER_SYSCALL_IMPL_X32(fspick, [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirectoryFD, std::uint32_t Path,
                                       std::uint32_t Flags) -> std::uint64_t {
    return WafexGuestFspick64(Frame, DirectoryFD, static_cast<std::uint64_t>(Path), Flags);
  });
#else
  REGISTER_SYSCALL_IMPL(fspick, SyscallPassthrough3<SYSCALL_DEF(fspick)>);
#endif
  REGISTER_SYSCALL_IMPL(pidfd_open, SyscallPassthrough2<SYSCALL_DEF(pidfd_open)>);
  REGISTER_SYSCALL_IMPL(pidfd_getfd, SyscallPassthrough3<SYSCALL_DEF(pidfd_getfd)>);
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(mount_setattr, WafexGuestMountSetattr64);
  REGISTER_SYSCALL_IMPL_X32(mount_setattr, [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirectoryFD, std::uint32_t Path,
                                              std::uint32_t Flags, std::uint32_t Attribute,
                                              std::uint32_t AttributeSize) -> std::uint64_t {
    return WafexGuestMountSetattr64(Frame, DirectoryFD, static_cast<std::uint64_t>(Path), Flags,
                                      static_cast<std::uint64_t>(Attribute), static_cast<std::uint64_t>(AttributeSize));
  });
#else
  REGISTER_SYSCALL_IMPL(mount_setattr, SyscallPassthrough5<SYSCALL_DEF(mount_setattr)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(quotactl_fd, WafexGuestQuotactlFD64);
  REGISTER_SYSCALL_IMPL_X32(
    quotactl_fd, [](FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD, std::uint32_t Command, std::uint32_t ID,
                    std::uint32_t GuestArgument) -> std::uint64_t {
      return WafexGuestQuotactlFD32(Frame, FD, Command, ID, GuestArgument);
    });
#else
  REGISTER_SYSCALL_IMPL(quotactl_fd, SyscallPassthrough4<SYSCALL_DEF(quotactl_fd)>);
#endif
#if ARCHITECTURE_wasm64
  REGISTER_SYSCALL_IMPL_X64(landlock_create_ruleset, WafexGuestLandlockCreateRuleset64);
  REGISTER_SYSCALL_IMPL_X32(landlock_create_ruleset,
                            [](FEXCore::Core::CpuStateFrame* Frame, std::uint32_t GuestAttr, std::uint32_t Size,
                               std::uint32_t Flags) -> std::uint64_t {
                              return WafexGuestLandlockCreateRuleset64(Frame, GuestAttr, Size, Flags);
                            });
  REGISTER_SYSCALL_IMPL_X64(landlock_add_rule, WafexGuestLandlockAddRule64);
  REGISTER_SYSCALL_IMPL_X32(landlock_add_rule,
                            [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t RulesetFD, std::uint32_t RuleType,
                               std::uint32_t GuestRuleAttr, std::uint32_t Flags) -> std::uint64_t {
                              return WafexGuestLandlockAddRule64(Frame, RulesetFD, RuleType, GuestRuleAttr, Flags);
                            });
#else
  REGISTER_SYSCALL_IMPL(landlock_create_ruleset, SyscallPassthrough3<SYSCALL_DEF(landlock_create_ruleset)>);
  REGISTER_SYSCALL_IMPL(landlock_add_rule, SyscallPassthrough4<SYSCALL_DEF(landlock_add_rule)>);
#endif
  REGISTER_SYSCALL_IMPL(landlock_restrict_self, SyscallPassthrough2<SYSCALL_DEF(landlock_restrict_self)>);
#if !ARCHITECTURE_wasm64 || defined(__NR_memfd_secret)
  REGISTER_SYSCALL_IMPL(memfd_secret, SyscallPassthrough1<SYSCALL_DEF(memfd_secret)>);
#endif
  REGISTER_SYSCALL_IMPL(process_mrelease, SyscallPassthrough2<SYSCALL_DEF(process_mrelease)>);
  if (Handler->IsHostKernelVersionAtLeast(5, 16, 0)) {
#if defined(ARCHITECTURE_wasm64) && WAFEX_SOFTWARE_MAPPINGS
    REGISTER_SYSCALL_IMPL_X64(futex_waitv, WafexGuestFutexWaitv64);
    REGISTER_SYSCALL_IMPL_X32(
      futex_waitv, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestWaiters, uint32_t Count, uint32_t Flags, uint32_t GuestTimeout,
                      int32_t ClockID) -> uint64_t {
        return WafexGuestFutexWaitv64(Frame, static_cast<uint64_t>(GuestWaiters), Count, Flags, static_cast<uint64_t>(GuestTimeout), ClockID);
      });
#else
    REGISTER_SYSCALL_IMPL(futex_waitv, SyscallPassthrough5<SYSCALL_DEF(futex_waitv)>);
#endif
  } else {
    REGISTER_SYSCALL_IMPL(futex_waitv, UnimplementedSyscallSafe);
  }
  if (Handler->IsHostKernelVersionAtLeast(5, 17, 0)) {
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(set_mempolicy_home_node, WafexGuestSetMempolicyHomeNode64);
    REGISTER_SYSCALL_IMPL_X32(set_mempolicy_home_node,
                              [](FEXCore::Core::CpuStateFrame* Frame, uint32_t Start, uint32_t Len, uint32_t HomeNode,
                                 uint32_t Flags) -> uint64_t {
                                return WafexGuestSetMempolicyHomeNode64(Frame, static_cast<uint64_t>(Start), static_cast<uint64_t>(Len),
                                                                         static_cast<uint64_t>(HomeNode), static_cast<uint64_t>(Flags));
                              });
#else
    REGISTER_SYSCALL_IMPL(set_mempolicy_home_node, SyscallPassthrough4<SYSCALL_DEF(set_mempolicy_home_node)>);
#endif
  } else {
    REGISTER_SYSCALL_IMPL(set_mempolicy_home_node, UnimplementedSyscallSafe);
  }

  if (Handler->IsHostKernelVersionAtLeast(6, 8, 0)) {
#if defined(ARCHITECTURE_wasm64) && WAFEX_SOFTWARE_MAPPINGS
    REGISTER_SYSCALL_IMPL_X64(futex_wake, WafexGuestFutex2Wake64);
    REGISTER_SYSCALL_IMPL_X64(futex_wait, WafexGuestFutex2Wait64);
    REGISTER_SYSCALL_IMPL_X64(futex_requeue, WafexGuestFutex2Requeue64);
    REGISTER_SYSCALL_IMPL_X32(
      futex_wake, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestAddress, uint32_t Mask, int32_t WakeCount,
                     uint32_t Flags) -> uint64_t {
        return WafexGuestFutex2Wake64(Frame, GuestAddress, Mask, WakeCount, Flags);
      });
    REGISTER_SYSCALL_IMPL_X32(
      futex_wait, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestAddress, uint32_t Value, uint32_t Mask, uint32_t Flags,
                     uint32_t GuestTimeout, int32_t ClockID) -> uint64_t {
        return WafexGuestFutex2Wait64(Frame, GuestAddress, Value, Mask, Flags, GuestTimeout, ClockID);
      });
    REGISTER_SYSCALL_IMPL_X32(
      futex_requeue, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestWaiters, uint32_t Flags, int32_t WakeCount,
                        int32_t RequeueCount) -> uint64_t {
        return WafexGuestFutex2Requeue64(Frame, GuestWaiters, Flags, WakeCount, RequeueCount);
      });
#else
    REGISTER_SYSCALL_IMPL(futex_wake, SyscallPassthrough4<SYSCALL_DEF(futex_wake)>);
    REGISTER_SYSCALL_IMPL(futex_wait, SyscallPassthrough6<SYSCALL_DEF(futex_wait)>);
    REGISTER_SYSCALL_IMPL(futex_requeue, SyscallPassthrough4<SYSCALL_DEF(futex_requeue)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(statmount, WafexGuestStatmount64);
    REGISTER_SYSCALL_IMPL_X32(statmount, [](FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Request, std::uint32_t Buffer,
                                             std::uint32_t BufferSize, std::uint32_t Flags) -> std::uint64_t {
      return WafexGuestStatmount64(Frame, Request, Buffer, BufferSize, Flags);
    });
    REGISTER_SYSCALL_IMPL_X64(listmount, WafexGuestListmount64);
    REGISTER_SYSCALL_IMPL_X32(listmount, [](FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Request, std::uint32_t MountIDs,
                                            std::uint32_t Count, std::uint32_t Flags) -> std::uint64_t {
      return WafexGuestListmount64(Frame, Request, MountIDs, Count, Flags);
    });
#else
    REGISTER_SYSCALL_IMPL(statmount, SyscallPassthrough4<SYSCALL_DEF(statmount)>);
    REGISTER_SYSCALL_IMPL(listmount, SyscallPassthrough4<SYSCALL_DEF(listmount)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(lsm_get_self_attr, WafexGuestLSMGetSelfAttr64);
    REGISTER_SYSCALL_IMPL_X32(
      lsm_get_self_attr, [](FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Attr, std::uint32_t GuestContext,
                            std::uint32_t GuestSize, std::uint32_t Flags) -> std::uint64_t {
        return WafexGuestLSMGetSelfAttr64(Frame, Attr, static_cast<std::uint64_t>(GuestContext),
                                            static_cast<std::uint64_t>(GuestSize), Flags);
      });
    REGISTER_SYSCALL_IMPL_X64(lsm_set_self_attr, WafexGuestLSMSetSelfAttr64);
    REGISTER_SYSCALL_IMPL_X32(
      lsm_set_self_attr, [](FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Attr, std::uint32_t GuestContext,
                            std::uint32_t Size, std::uint32_t Flags) -> std::uint64_t {
        return WafexGuestLSMSetSelfAttr64(Frame, Attr, static_cast<std::uint64_t>(GuestContext), Size, Flags);
      });
    REGISTER_SYSCALL_IMPL_X64(lsm_list_modules, WafexGuestLSMListModules64);
    REGISTER_SYSCALL_IMPL_X32(
      lsm_list_modules, [](FEXCore::Core::CpuStateFrame* Frame, std::uint32_t GuestIDs, std::uint32_t GuestSize,
                           std::uint32_t Flags) -> std::uint64_t {
        return WafexGuestLSMListModules64(Frame, static_cast<std::uint64_t>(GuestIDs), static_cast<std::uint64_t>(GuestSize), Flags);
      });
#else
    REGISTER_SYSCALL_IMPL(lsm_get_self_attr, SyscallPassthrough4<SYSCALL_DEF(lsm_get_self_attr)>);
    REGISTER_SYSCALL_IMPL(lsm_set_self_attr, SyscallPassthrough4<SYSCALL_DEF(lsm_set_self_attr)>);
    REGISTER_SYSCALL_IMPL(lsm_list_modules, SyscallPassthrough3<SYSCALL_DEF(lsm_list_modules)>);
#endif
  } else {
    REGISTER_SYSCALL_IMPL(futex_wake, UnimplementedSyscallSafe);
    REGISTER_SYSCALL_IMPL(futex_wait, UnimplementedSyscallSafe);
    REGISTER_SYSCALL_IMPL(futex_requeue, UnimplementedSyscallSafe);
    REGISTER_SYSCALL_IMPL(statmount, UnimplementedSyscallSafe);
    REGISTER_SYSCALL_IMPL(listmount, UnimplementedSyscallSafe);
    REGISTER_SYSCALL_IMPL(lsm_get_self_attr, UnimplementedSyscallSafe);
    REGISTER_SYSCALL_IMPL(lsm_set_self_attr, UnimplementedSyscallSafe);
    REGISTER_SYSCALL_IMPL(lsm_list_modules, UnimplementedSyscallSafe);
  }
  if (Handler->IsHostKernelVersionAtLeast(6, 10, 0)) {
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(mseal, WafexGuestMseal64);
    REGISTER_SYSCALL_IMPL_X32(mseal, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t Addr, uint32_t Len, uint32_t Flags) -> uint64_t {
      return WafexGuestMseal64(Frame, static_cast<uint64_t>(Addr), static_cast<uint64_t>(Len), static_cast<uint64_t>(Flags));
    });
#else
    REGISTER_SYSCALL_IMPL(mseal, SyscallPassthrough3<SYSCALL_DEF(mseal)>);
#endif
  } else {
    REGISTER_SYSCALL_IMPL(mseal, UnimplementedSyscallSafe);
  }
}

namespace x64 {
  void RegisterPassthrough(FEX::HLE::SyscallHandler* Handler) {
    RegisterCommon(Handler);
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(ftruncate, [](FEXCore::Core::CpuStateFrame* Frame, int32_t FD, int64_t Length) -> uint64_t {
      return FEX::HLE::WafexFtruncate(Frame, FEX::HLE::_SyscallHandler, FD, Length);
    });
#else
    REGISTER_SYSCALL_IMPL_X64(ftruncate, SyscallPassthrough2<SYSCALL_DEF(ftruncate)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(ioctl, [](FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint32_t Command, uint64_t GuestArgument) -> uint64_t {
      switch (Command) {
      case 0x8906:     // x86-64 SIOCGSTAMP_OLD.
      case 0x8907:     // x86-64 SIOCGSTAMPNS_OLD.
      case 0x80108906: // x86-64 SIOCGSTAMP_NEW.
      case 0x80108907: // x86-64 SIOCGSTAMPNS_NEW.
        return WafexGuestSocketTimestampIoctl64(Frame, FD, Command, GuestArgument);
      case 0x1: // FIBMAP.
      case 0x2: // FIGETBSZ.
        return WafexGuestFileBlockInfo64(Frame, static_cast<uint32_t>(FD), Command, GuestArgument);
      case SIOCOUTQ:
      case SIOCATMARK:
      case SIOCOUTQNSD:
      case 0x8901: // FIOSETOWN
      case 0x8902: // SIOCSPGRP
      case 0x8903: // FIOGETOWN
      case 0x8904: // SIOCGPGRP
        return WafexGuestSocketIoctl64(Frame, FD, Command, GuestArgument);
      case FIONREAD:
      case FIONBIO:
      case FIOASYNC:
      case FIOQSIZE:
      case 0x5760: // IOC_WATCH_QUEUE_SET_SIZE.
      case 0x5761: // IOC_WATCH_QUEUE_SET_FILTER.
      case 0xc0046686: // FS_IOC_MEASURE_VERITY.
      case 0x8008b705: // NS_GET_MNTNS_ID.
      case TIOCGWINSZ:
      case TIOCSWINSZ:
      case FIOCLEX:
      case FIONCLEX: return WafexGuestIoctl(Frame, FD, Command, GuestArgument);
      case TCGETS:
      case TCSETS:
      case TCSETSW:
      case 0x5405: // TCGETA
      case 0x5406: // TCSETA
      case 0x5407: // TCSETAW
      case 0x5408: // TCSETAF
      case TCSETSF: return WafexGuestIoctl(Frame, FD, Command, GuestArgument);
      // x86-64 Linux termios2 and PTY request numbers. GuestIoctl validates
      // each encoding against the corresponding Linux UAPI value.
      case 0x802C542A: // TCGETS2
      case 0x402C542B: // TCSETS2
      case 0x402C542C: // TCSETSW2
      case 0x402C542D: // TCSETSF2
      case 0x80045430: // TIOCGPTN
      case 0x40045431: // TIOCSPTLCK
      case 0x80045439: // TIOCGPTLCK
      case 0x00005441: // TIOCGPTPEER (scalar open flags)
        return WafexGuestIoctl(Frame, FD, Command, GuestArgument);
      // x86-64 Linux block ioctl request numbers, kept numeric here to avoid
      // pulling linux/fs.h into this shared syscall-registration unit.
      case 0x80081272: // BLKGETSIZE64
      case 0x80081270: // BLKBSZGET
      case 0x1260:     // BLKGETSIZE
      case 0x1263:     // BLKRAGET
      case 0x1265:     // BLKFRAGET
      case 0x1268:     // BLKSSZGET
      case 0x127B:     // BLKPBSZGET
      case 0x1278:     // BLKIOMIN
      case 0x1279:     // BLKIOOPT
      case 0x127A:     // BLKALIGNOFF
      case 0x125E:     // BLKROGET
      case 0x125D:     // BLKROSET
      case 0x1277:     // BLKDISCARD
      case 0x127C:     // BLKDISCARDZEROES
      case 0x127E:     // BLKROTATIONAL
      case 0x127F:     // BLKZEROOUT
      case 0x80081280: // BLKGETDISKSEQ
      case 0x4C00:     // LOOP_SET_FD
      case 0x4C01:     // LOOP_CLR_FD
      case 0x4C04:     // LOOP_SET_STATUS64
      case 0x4C05:     // LOOP_GET_STATUS64
      case 0x4C06:     // LOOP_CHANGE_FD
      case 0x4C07:     // LOOP_SET_CAPACITY
      case 0x4C08:     // LOOP_SET_DIRECT_IO
      case 0x4C09:     // LOOP_SET_BLOCK_SIZE
      case 0x4C0A:     // LOOP_CONFIGURE
      case 0x4C80:     // LOOP_CTL_ADD
      case 0x4C81:     // LOOP_CTL_REMOVE
      case 0x4C82:     // LOOP_CTL_GET_FREE
        return WafexGuestBlockIoctl(Frame, FD, Command, GuestArgument);
      case TIOCGPGRP:
      case TIOCSPGRP:
      case TIOCGSID:
      case TIOCGETD:
      case TIOCSETD:
      case TIOCSCTTY:
      case TIOCNOTTY:
      case TIOCEXCL:
      case TIOCNXCL:
      case TIOCPKT:
      case 0x5409:     // TCSBRK
      case 0x540A:     // TCXONC
      case 0x540B:     // TCFLSH
      case 0x5425:     // TCSBRKP
      case 0x80045438: // TIOCGPKT
      case 0x80045432: // TIOCGDEV
      case 0x5419:     // TIOCGSOFTCAR
      case 0x541A:     // TIOCSSOFTCAR
      case TIOCGEXCL: return WafexGuestTerminalControl64(Frame, FD, Command, GuestArgument);
      case 0xC020660B: // x86-64 UAPI FS_IOC_FIEMAP; GuestFileExtents checks this encoding against linux/fs.h.
        return WafexGuestFiemap64(Frame, static_cast<uint32_t>(FD), Command, GuestArgument);
      case 0x80086601: // FS_IOC_GETFLAGS; kernel payload is u32.
      case 0x40086602: // FS_IOC_SETFLAGS.
      case 0x80087601: // FS_IOC_GETVERSION.
      case 0x40087602: // FS_IOC_SETVERSION.
        return WafexGuestFileFlags64(Frame, static_cast<uint32_t>(FD), Command, GuestArgument);
      case 0x801C581F: // FS_IOC_FSGETXATTR.
      case 0x401C5820: // FS_IOC_FSSETXATTR.
        return WafexGuestFileFlags64(Frame, static_cast<uint32_t>(FD), Command, GuestArgument);
      case 0x81009431: // x86-64 FS_IOC_GETFSLABEL.
      case 0x41009432: // x86-64 FS_IOC_SETFSLABEL.
        return WafexGuestFileFlags64(Frame, static_cast<uint32_t>(FD), Command, GuestArgument);
      case 0x400454CAU: // TUNSETIFF
      case 0x400454CBU: // TUNSETPERSIST
      case 0x400454CCU: // TUNSETOWNER
      case 0x400454CEU: // TUNSETGROUP
      case 0x800454D2U: // TUNGETIFF
      case 0x800454CFU: // TUNGETFEATURES
      case 0x800454D3U: // TUNGETSNDBUF
      case 0x400454D4U: // TUNSETSNDBUF
      case 0x800454D7U: // TUNGETVNETHDRSZ
      case 0x400454D8U: // TUNSETVNETHDRSZ
      case 0x400454D9U: // TUNSETQUEUE
      case SIOCGIFNAME:
      case SIOCGIFINDEX:
      case SIOCGIFFLAGS:
      case SIOCGIFMTU:
      case SIOCGIFMETRIC:
      case SIOCGIFTXQLEN:
      case SIOCGIFHWADDR:
      case SIOCGIFADDR:
      case SIOCGIFDSTADDR:
      case SIOCGIFBRDADDR:
      case SIOCGIFNETMASK:
      case SIOCSIFFLAGS:
      case SIOCSIFMTU:
      case SIOCSIFMETRIC:
      case SIOCSIFTXQLEN:
      case SIOCSIFHWADDR:
      case SIOCSIFADDR:
      case SIOCSIFDSTADDR:
      case SIOCSIFBRDADDR:
      case SIOCSIFNETMASK:
      case SIOCETHTOOL: return WafexGuestNetworkIoctl64(Frame, FD, Command, GuestArgument);
      case 0x4020940dU: // x86-64 FICLONERANGE, checked by GuestFileClone.
      case 0xc0189436U: // x86-64 FIDEDUPERANGE, checked by GuestFileClone.
        return WafexGuestFileCloneIoctl64(Frame, FD, Command, GuestArgument);
      case SIOCGIFCONF: return WafexGuestInterfaceList64(Frame, FD, GuestArgument);
      default: return WafexGuestUnhandledIoctl(Frame, FD, Command, GuestArgument);
      }
    });
#else
    REGISTER_SYSCALL_IMPL_X64(ioctl, SyscallPassthrough3<SYSCALL_DEF(ioctl)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(pread_64, WafexGuestPread);
    REGISTER_SYSCALL_IMPL_X64(pwrite_64, WafexGuestPwrite);
#else
    REGISTER_SYSCALL_IMPL_X64(pread_64, SyscallPassthrough4<SYSCALL_DEF(pread_64)>);
    REGISTER_SYSCALL_IMPL_X64(pwrite_64, SyscallPassthrough4<SYSCALL_DEF(pwrite_64)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(readv, [](FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t GuestIov, uint64_t Count) -> uint64_t {
      if (Count > 1024) {
        return static_cast<uint64_t>(-EINVAL);
      }
      return WafexGuestReadv(Frame, FD, GuestIov, static_cast<uint32_t>(Count), 64);
    });
    REGISTER_SYSCALL_IMPL_X64(writev, [](FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t GuestIov, uint64_t Count) -> uint64_t {
      if (Count > 1024) {
        return static_cast<uint64_t>(-EINVAL);
      }
      return WafexGuestWritev(Frame, FD, GuestIov, static_cast<uint32_t>(Count), 64);
    });
#else
    REGISTER_SYSCALL_IMPL_X64(readv, SyscallPassthrough3<SYSCALL_DEF(readv)>);
    REGISTER_SYSCALL_IMPL_X64(writev, SyscallPassthrough3<SYSCALL_DEF(writev)>);
#endif
    REGISTER_SYSCALL_IMPL_X64(dup, SyscallPassthrough1<SYSCALL_DEF(dup)>);
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(nanosleep, WafexGuestNanosleep);
#else
    REGISTER_SYSCALL_IMPL_X64(nanosleep, SyscallPassthrough2<SYSCALL_DEF(nanosleep)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(getitimer, [](FEXCore::Core::CpuStateFrame* Frame, int32_t Which, void* GuestCurrentValue) -> uint64_t {
      return WafexGuestGetitimer(Frame, Which, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(GuestCurrentValue)));
    });
    REGISTER_SYSCALL_IMPL_X64(
      setitimer, [](FEXCore::Core::CpuStateFrame* Frame, int32_t Which, const void* GuestNewValue, void* GuestOldValue) -> uint64_t {
        return WafexGuestSetitimer(Frame, Which, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(GuestNewValue)),
                                     static_cast<uint64_t>(reinterpret_cast<uintptr_t>(GuestOldValue)));
      });
#else
    REGISTER_SYSCALL_IMPL_X64(getitimer, SyscallPassthrough2<SYSCALL_DEF(getitimer)>);
    REGISTER_SYSCALL_IMPL_X64(setitimer, SyscallPassthrough3<SYSCALL_DEF(setitimer)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(sendfile, WafexGuestSendfile64);
#else
    REGISTER_SYSCALL_IMPL_X64(sendfile, SyscallPassthrough4<SYSCALL_DEF(sendfile)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(accept, [](FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Address, uint64_t Length) -> uint64_t {
      return WafexGuestAccept4(Frame, FD, Address, Length, 0);
    });
#else
    REGISTER_SYSCALL_IMPL_X64(accept, SyscallPassthrough3<SYSCALL_DEF(accept)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(sendmsg, [](FEXCore::Core::CpuStateFrame* Frame, int32_t FD, void* GuestMessage, int32_t Flags) -> uint64_t {
      return WafexGuestSendMsg(Frame, FD, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(GuestMessage)), Flags);
    });
#else
    REGISTER_SYSCALL_IMPL_X64(sendmsg, SyscallPassthrough3<SYSCALL_DEF(sendmsg)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(recvmsg, WafexGuestRecvMsg);
#else
    REGISTER_SYSCALL_IMPL_X64(recvmsg, SyscallPassthrough3<SYSCALL_DEF(recvmsg)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(
      setsockopt,
      [](FEXCore::Core::CpuStateFrame* Frame, int32_t FD, int32_t Level, int32_t Option, const void* GuestOptval, uint32_t GuestOptlen) -> uint64_t {
        return WafexGuestSetSockOpt(Frame, FD, Level, Option, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(GuestOptval)), GuestOptlen);
      });
    REGISTER_SYSCALL_IMPL_X64(
      getsockopt,
      [](FEXCore::Core::CpuStateFrame* Frame, int32_t FD, int32_t Level, int32_t Option, void* GuestOptval, uint32_t* GuestOptlen) -> uint64_t {
        return WafexGuestGetSockOpt(Frame, FD, Level, Option, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(GuestOptval)),
                                      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(GuestOptlen)));
      });
#else
    REGISTER_SYSCALL_IMPL_X64(setsockopt, SyscallPassthrough5<SYSCALL_DEF(setsockopt)>);
    REGISTER_SYSCALL_IMPL_X64(getsockopt, SyscallPassthrough5<SYSCALL_DEF(getsockopt)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(wait4, WafexGuestWait4);
#else
    REGISTER_SYSCALL_IMPL_X64(wait4, SyscallPassthrough4<SYSCALL_DEF(wait4)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(semop, WafexGuestSemop64);
#else
    REGISTER_SYSCALL_IMPL_X64(semop, SyscallPassthrough3<SYSCALL_DEF(semop)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(getrlimit, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t Resource, void* GuestRlimit) -> uint64_t {
      return WafexGuestGetrlimit(Frame, Resource, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(GuestRlimit)));
    });
    REGISTER_SYSCALL_IMPL_X64(getrusage, [](FEXCore::Core::CpuStateFrame* Frame, int32_t Who, void* GuestOutput) -> uint64_t {
      return WafexGuestGetrusage(Frame, Who, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(GuestOutput)));
    });
#else
    REGISTER_SYSCALL_IMPL_X64(getrlimit, SyscallPassthrough2<SYSCALL_DEF(getrlimit)>);
    REGISTER_SYSCALL_IMPL_X64(getrusage, SyscallPassthrough2<SYSCALL_DEF(getrusage)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(sysinfo, WafexGuestSysinfo);
    REGISTER_SYSCALL_IMPL_X64(times, WafexGuestTimes);
#else
    REGISTER_SYSCALL_IMPL_X64(sysinfo, SyscallPassthrough1<SYSCALL_DEF(sysinfo)>);
    REGISTER_SYSCALL_IMPL_X64(times, SyscallPassthrough1<SYSCALL_DEF(times)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(rt_sigqueueinfo, WafexGuestSigqueueinfo64);
#else
    REGISTER_SYSCALL_IMPL_X64(rt_sigqueueinfo, SyscallPassthrough3<SYSCALL_DEF(rt_sigqueueinfo)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(fstatfs, WafexGuestFstatFS);
#else
    REGISTER_SYSCALL_IMPL_X64(fstatfs, SyscallPassthrough2<SYSCALL_DEF(fstatfs)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(sched_rr_get_interval, WafexGuestSchedRRGetInterval);
#else
    REGISTER_SYSCALL_IMPL_X64(sched_rr_get_interval, SyscallPassthrough2<SYSCALL_DEF(sched_rr_get_interval)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(mlockall, WafexGuestMlockall64);
    REGISTER_SYSCALL_IMPL_X64(munlockall, WafexGuestMunlockall64);
#else
    REGISTER_SYSCALL_IMPL_X64(mlockall, SyscallPassthrough1<SYSCALL_DEF(mlockall)>);
    REGISTER_SYSCALL_IMPL_X64(munlockall, SyscallPassthrough0<SYSCALL_DEF(munlockall)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(adjtimex, WafexGuestAdjtimex64);
#else
    REGISTER_SYSCALL_IMPL_X64(adjtimex, SyscallPassthrough1<SYSCALL_DEF(adjtimex)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(setrlimit, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t Resource, const void* GuestRlimit) -> uint64_t {
      return WafexGuestSetrlimit(Frame, Resource, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(GuestRlimit)));
    });
#else
    REGISTER_SYSCALL_IMPL_X64(setrlimit, SyscallPassthrough2<SYSCALL_DEF(setrlimit)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(settimeofday, WafexGuestSettimeofday64);
#else
    REGISTER_SYSCALL_IMPL_X64(settimeofday, SyscallPassthrough2<SYSCALL_DEF(settimeofday)>);
#endif
    REGISTER_SYSCALL_IMPL_X64(readahead, SyscallPassthrough3<SYSCALL_DEF(readahead)>);
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(futex, WafexGuestFutex);
#else
    REGISTER_SYSCALL_IMPL_X64(futex, SyscallPassthrough6<SYSCALL_DEF(futex)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(
      io_getevents, [](FEXCore::Core::CpuStateFrame* Frame, uint64_t ctx, int64_t min_nr, int64_t nr, uint64_t events, uint64_t timeout) -> uint64_t {
        return WafexGuestIoGetevents(Frame, ctx, min_nr, nr, events, timeout, true);
      });
#else
    REGISTER_SYSCALL_IMPL_X64(io_getevents, SyscallPassthrough5<SYSCALL_DEF(io_getevents)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(semtimedop, WafexGuestSemtimedop64);
#else
    REGISTER_SYSCALL_IMPL_X64(semtimedop, SyscallPassthrough4<SYSCALL_DEF(semtimedop)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(timer_create, WafexGuestTimerCreate);
    REGISTER_SYSCALL_IMPL_X64(timer_settime, WafexGuestTimerSettime);
    REGISTER_SYSCALL_IMPL_X64(timer_gettime, WafexGuestTimerGettime);
#else
    REGISTER_SYSCALL_IMPL_X64(timer_create, SyscallPassthrough3<SYSCALL_DEF(timer_create)>);
    REGISTER_SYSCALL_IMPL_X64(timer_settime, SyscallPassthrough4<SYSCALL_DEF(timer_settime)>);
    REGISTER_SYSCALL_IMPL_X64(timer_gettime, SyscallPassthrough2<SYSCALL_DEF(timer_gettime)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(clock_settime, WafexGuestClockSettime64);
#else
    REGISTER_SYSCALL_IMPL_X64(clock_settime, SyscallPassthrough2<SYSCALL_DEF(clock_settime)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(clock_gettime, WafexGuestClockGettime);
    REGISTER_SYSCALL_IMPL_X64(clock_getres, WafexGuestClockGetres);
#else
    REGISTER_SYSCALL_IMPL_X64(clock_gettime, SyscallPassthrough2<SYSCALL_DEF(clock_gettime)>);
    REGISTER_SYSCALL_IMPL_X64(clock_getres, SyscallPassthrough2<SYSCALL_DEF(clock_getres)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(clock_nanosleep, WafexGuestClockNanosleep);
#else
    REGISTER_SYSCALL_IMPL_X64(clock_nanosleep, SyscallPassthrough4<SYSCALL_DEF(clock_nanosleep)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(mq_open, WafexGuestMqOpen64);
    REGISTER_SYSCALL_IMPL_X64(mq_timedsend, WafexGuestMqTimedsend64);
    REGISTER_SYSCALL_IMPL_X64(mq_timedreceive, WafexGuestMqTimedreceive64);
#else
    REGISTER_SYSCALL_IMPL_X64(mq_open, SyscallPassthrough4<SYSCALL_DEF(mq_open)>);
    REGISTER_SYSCALL_IMPL_X64(mq_timedsend, SyscallPassthrough5<SYSCALL_DEF(mq_timedsend)>);
    REGISTER_SYSCALL_IMPL_X64(mq_timedreceive, SyscallPassthrough5<SYSCALL_DEF(mq_timedreceive)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(mq_notify, WafexGuestMqNotify64);
#else
    REGISTER_SYSCALL_IMPL_X64(mq_notify, SyscallPassthrough2<SYSCALL_DEF(mq_notify)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(mq_getsetattr, WafexGuestMqGetsetattr64);
#else
    REGISTER_SYSCALL_IMPL_X64(mq_getsetattr, SyscallPassthrough3<SYSCALL_DEF(mq_getsetattr)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(waitid, WafexGuestWaitID64);
#else
    REGISTER_SYSCALL_IMPL_X64(waitid, SyscallPassthrough5<SYSCALL_DEF(waitid)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(pselect6, WafexGuestPselect);
#else
    REGISTER_SYSCALL_IMPL_X64(pselect6, SyscallPassthrough6<SYSCALL_DEF(pselect6)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(ppoll, WafexGuestPpoll64);
#else
    REGISTER_SYSCALL_IMPL_X64(ppoll, SyscallPassthrough5<SYSCALL_DEF(ppoll)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(set_robust_list, WafexGuestSetRobustList64);
    REGISTER_SYSCALL_IMPL_X64(get_robust_list, WafexGuestGetRobustList64);
#else
    REGISTER_SYSCALL_IMPL_X64(set_robust_list, SyscallPassthrough2<SYSCALL_DEF(set_robust_list)>);
    REGISTER_SYSCALL_IMPL_X64(get_robust_list, SyscallPassthrough3<SYSCALL_DEF(get_robust_list)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(sync_file_range, WafexGuestSyncFileRange);
    REGISTER_SYSCALL_IMPL_X64(vmsplice, WafexGuestVMSplice64);
#else
    REGISTER_SYSCALL_IMPL_X64(sync_file_range, SyscallPassthrough4<SYSCALL_DEF(sync_file_range)>);
    REGISTER_SYSCALL_IMPL_X64(vmsplice, SyscallPassthrough4<SYSCALL_DEF(vmsplice)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(utimensat, WafexGuestUtimensat);
#else
    REGISTER_SYSCALL_IMPL_X64(utimensat, SyscallPassthrough4<SYSCALL_DEF(utimensat)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(fallocate, WafexGuestFallocate64);
    REGISTER_SYSCALL_IMPL_X64(timerfd_settime, WafexGuestTimerfdSettime);
    REGISTER_SYSCALL_IMPL_X64(timerfd_gettime, WafexGuestTimerfdGettime);
#else
    REGISTER_SYSCALL_IMPL_X64(fallocate, SyscallPassthrough4<SYSCALL_DEF(fallocate)>);
    REGISTER_SYSCALL_IMPL_X64(timerfd_settime, SyscallPassthrough4<SYSCALL_DEF(timerfd_settime)>);
    REGISTER_SYSCALL_IMPL_X64(timerfd_gettime, SyscallPassthrough2<SYSCALL_DEF(timerfd_gettime)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(
      preadv, [](FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t IOV, uint64_t Count, uint64_t PositionLow, uint64_t PositionHigh) -> uint64_t {
        if (Count > 1024) {
          return static_cast<uint64_t>(-EINVAL);
        }
        int64_t Position {};
        WafexGuestVectorOffsetFromRaw(PositionLow, PositionHigh, 64, &Position);
        return WafexGuestPreadv(Frame, FD, IOV, static_cast<uint32_t>(Count), Position, 64);
      });
    REGISTER_SYSCALL_IMPL_X64(pwritev,
                              [](FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t IOV, uint64_t Count, uint64_t PositionLow,
                                 uint64_t PositionHigh) -> uint64_t {
                                if (Count > 1024) {
                                  return static_cast<uint64_t>(-EINVAL);
                                }
                                int64_t Position {};
                                WafexGuestVectorOffsetFromRaw(PositionLow, PositionHigh, 64, &Position);
                                return WafexGuestPwritev(Frame, FD, IOV, static_cast<uint32_t>(Count), Position, 64);
                              });
#else
    REGISTER_SYSCALL_IMPL_X64(preadv, SyscallPassthrough5<SYSCALL_DEF(preadv)>);
    REGISTER_SYSCALL_IMPL_X64(pwritev, SyscallPassthrough5<SYSCALL_DEF(pwritev)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(rt_tgsigqueueinfo, WafexGuestTgsigqueueinfo64);
#else
    REGISTER_SYSCALL_IMPL_X64(rt_tgsigqueueinfo, SyscallPassthrough4<SYSCALL_DEF(rt_tgsigqueueinfo)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(recvmmsg, WafexGuestRecvMMsg64);
    REGISTER_SYSCALL_IMPL_X64(clock_adjtime, WafexGuestClockAdjtime64);
#else
    REGISTER_SYSCALL_IMPL_X64(recvmmsg, SyscallPassthrough5<SYSCALL_DEF(recvmmsg)>);
    REGISTER_SYSCALL_IMPL_X64(clock_adjtime, SyscallPassthrough2<SYSCALL_DEF(clock_adjtime)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(sendmmsg, WafexGuestSendMMsg64);
#else
    REGISTER_SYSCALL_IMPL_X64(sendmmsg, SyscallPassthrough4<SYSCALL_DEF(sendmmsg)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(process_vm_readv, WafexGuestProcessVMReadv);
    REGISTER_SYSCALL_IMPL_X64(process_vm_writev, WafexGuestProcessVMWritev);
#else
    REGISTER_SYSCALL_IMPL_X64(process_vm_readv, SyscallPassthrough6<SYSCALL_DEF(process_vm_readv)>);
    REGISTER_SYSCALL_IMPL_X64(process_vm_writev, SyscallPassthrough6<SYSCALL_DEF(process_vm_writev)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(preadv2,
                              [](FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t GuestIOV, uint32_t Count, uint64_t PositionLow,
                                 uint64_t PositionHigh, uint32_t Flags) -> uint64_t {
                                int64_t Offset {};
                                const int OffsetError = WafexGuestVectorOffsetFromRaw(PositionLow, PositionHigh, 64, &Offset);
                                if (OffsetError != 0) {
                                  return static_cast<uint64_t>(OffsetError);
                                }
                                return WafexGuestPreadv2(Frame, FD, GuestIOV, Count, Offset, Flags, 64);
                              });
    REGISTER_SYSCALL_IMPL_X64(pwritev2,
                              [](FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t GuestIOV, uint32_t Count, uint64_t PositionLow,
                                 uint64_t PositionHigh, uint32_t Flags) -> uint64_t {
                                int64_t Offset {};
                                const int OffsetError = WafexGuestVectorOffsetFromRaw(PositionLow, PositionHigh, 64, &Offset);
                                if (OffsetError != 0) {
                                  return static_cast<uint64_t>(OffsetError);
                                }
                                return WafexGuestPwritev2(Frame, FD, GuestIOV, Count, Offset, Flags, 64);
                              });
#else
    REGISTER_SYSCALL_IMPL_X64(preadv2, SyscallPassthrough6<SYSCALL_DEF(preadv2)>);
    REGISTER_SYSCALL_IMPL_X64(pwritev2, SyscallPassthrough6<SYSCALL_DEF(pwritev2)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(
      io_pgetevents, [](FEXCore::Core::CpuStateFrame* Frame, uint64_t ctx, int64_t min_nr, int64_t nr, uint64_t events,
                        uint64_t timeout, uint64_t usig) -> uint64_t {
        return WafexGuestIoPgetevents(Frame, ctx, min_nr, nr, events, timeout, usig, true, false);
      });
#else
    REGISTER_SYSCALL_IMPL_X64(io_pgetevents, SyscallPassthrough6<SYSCALL_DEF(io_pgetevents)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(pidfd_send_signal, WafexGuestPidfdSendSignal64);
#else
    REGISTER_SYSCALL_IMPL_X64(pidfd_send_signal, SyscallPassthrough4<SYSCALL_DEF(pidfd_send_signal)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X64(process_madvise, WafexGuestProcessMadvise64);
#else
    REGISTER_SYSCALL_IMPL_X64(process_madvise, SyscallPassthrough5<SYSCALL_DEF(process_madvise)>);
#endif
    REGISTER_SYSCALL_IMPL_X64(fadvise64, SyscallPassthrough4<SYSCALL_DEF(fadvise64)>);
    if (Handler->IsHostKernelVersionAtLeast(6, 5, 0)) {
#if ARCHITECTURE_wasm64
      REGISTER_SYSCALL_IMPL_X64(cachestat, WafexGuestCachestat64);
#else
      REGISTER_SYSCALL_IMPL_X64(cachestat, SyscallPassthrough4<SYSCALL_DEF(cachestat)>);
#endif
    } else {
      REGISTER_SYSCALL_IMPL_X64(cachestat, UnimplementedSyscallSafe);
    }
    if (Handler->IsHostKernelVersionAtLeast(6, 6, 0)) {
#if ARCHITECTURE_wasm64
      REGISTER_SYSCALL_IMPL_X64(fchmodat2, WafexGuestFchmodat2_64);
#else
      REGISTER_SYSCALL_IMPL_X64(fchmodat2, SyscallPassthrough4<SYSCALL_DEF(fchmodat2)>);
#endif
    } else {
      REGISTER_SYSCALL_IMPL_X64(fchmodat2, UnimplementedSyscallSafe);
    }
  }
} // namespace x64

namespace x32 {
  void RegisterPassthrough(FEX::HLE::SyscallHandler* Handler) {
    RegisterCommon(Handler);
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(
      pidfd_send_signal, [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t PidFD, std::int32_t Signal,
                            std::uint32_t GuestInfo, std::uint32_t Flags) -> std::uint64_t {
        return WafexGuestPidfdSendSignal32(Frame, PidFD, Signal, static_cast<std::uint64_t>(GuestInfo), Flags);
      });
    if (Handler->IsHostKernelVersionAtLeast(6, 5, 0)) {
      REGISTER_SYSCALL_IMPL_X32(
        cachestat, [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t GuestRange,
                      std::uint32_t GuestStats, std::uint32_t Flags) -> std::uint64_t {
          return WafexGuestCachestat32(Frame, FD, GuestRange, GuestStats, Flags);
        });
    } else {
      REGISTER_SYSCALL_IMPL_X32(cachestat, UnimplementedSyscallSafe);
    }
#endif
    REGISTER_SYSCALL_IMPL_X32(getuid32, SyscallPassthrough0<SYSCALL_DEF(getuid)>);
    REGISTER_SYSCALL_IMPL_X32(getgid32, SyscallPassthrough0<SYSCALL_DEF(getgid)>);
    REGISTER_SYSCALL_IMPL_X32(geteuid32, SyscallPassthrough0<SYSCALL_DEF(geteuid)>);
    REGISTER_SYSCALL_IMPL_X32(getegid32, SyscallPassthrough0<SYSCALL_DEF(getegid)>);
    REGISTER_SYSCALL_IMPL_X32(setreuid32, SyscallPassthrough2<SYSCALL_DEF(setreuid)>);
    REGISTER_SYSCALL_IMPL_X32(setregid32, SyscallPassthrough2<SYSCALL_DEF(setregid)>);
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(getgroups32, [](FEXCore::Core::CpuStateFrame* Frame, int32_t Count, uint32_t GuestGroups) -> uint64_t {
      return WafexGuestGetgroups64(Frame, Count, GuestGroups);
    });
    REGISTER_SYSCALL_IMPL_X32(setgroups32, [](FEXCore::Core::CpuStateFrame* Frame, int32_t Count, uint32_t GuestGroups) -> uint64_t {
      return WafexGuestSetgroups64(Frame, static_cast<uint32_t>(Count), GuestGroups);
    });
#else
    REGISTER_SYSCALL_IMPL_X32(getgroups32, SyscallPassthrough2<SYSCALL_DEF(getgroups)>);
    REGISTER_SYSCALL_IMPL_X32(setgroups32, SyscallPassthrough2<SYSCALL_DEF(setgroups)>);
#endif
    REGISTER_SYSCALL_IMPL_X32(fchown32, SyscallPassthrough3<SYSCALL_DEF(fchown)>);
    REGISTER_SYSCALL_IMPL_X32(setresuid32, SyscallPassthrough3<SYSCALL_DEF(setresuid)>);
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(
      getresuid32, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t RealUID, uint32_t EffectiveUID, uint32_t SavedUID) -> uint64_t {
        return WafexGuestGetresuid64(Frame, RealUID, EffectiveUID, SavedUID);
      });
#else
    REGISTER_SYSCALL_IMPL_X32(getresuid32, SyscallPassthrough3<SYSCALL_DEF(getresuid)>);
#endif
    REGISTER_SYSCALL_IMPL_X32(setresgid32, SyscallPassthrough3<SYSCALL_DEF(setresgid)>);
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(
      getresgid32, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t RealGID, uint32_t EffectiveGID, uint32_t SavedGID) -> uint64_t {
        return WafexGuestGetresgid64(Frame, RealGID, EffectiveGID, SavedGID);
      });
#else
    REGISTER_SYSCALL_IMPL_X32(getresgid32, SyscallPassthrough3<SYSCALL_DEF(getresgid)>);
#endif
    REGISTER_SYSCALL_IMPL_X32(setuid32, SyscallPassthrough1<SYSCALL_DEF(setuid)>);
    REGISTER_SYSCALL_IMPL_X32(setgid32, SyscallPassthrough1<SYSCALL_DEF(setgid)>);
    REGISTER_SYSCALL_IMPL_X32(setfsuid32, SyscallPassthrough1<SYSCALL_DEF(setfsuid)>);
    REGISTER_SYSCALL_IMPL_X32(setfsgid32, SyscallPassthrough1<SYSCALL_DEF(setfsgid)>);
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(sendfile64, WafexGuestSendfile64X32);
#else
    REGISTER_SYSCALL_IMPL_X32(sendfile64, SyscallPassthrough4<SYSCALL_DEF(sendfile)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(clock_gettime64, WafexGuestClockGettime);
    REGISTER_SYSCALL_IMPL_X32(clock_getres_time64, WafexGuestClockGetres);
#else
    REGISTER_SYSCALL_IMPL_X32(clock_gettime64, SyscallPassthrough2<SYSCALL_DEF(clock_gettime)>);
    REGISTER_SYSCALL_IMPL_X32(clock_getres_time64, SyscallPassthrough2<SYSCALL_DEF(clock_getres)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(clock_settime64, WafexGuestClockSettime64);
#else
    REGISTER_SYSCALL_IMPL_X32(clock_settime64, SyscallPassthrough2<SYSCALL_DEF(clock_settime)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(clock_adjtime64, WafexGuestClockAdjtime64);
#else
    REGISTER_SYSCALL_IMPL_X32(clock_adjtime64, SyscallPassthrough2<SYSCALL_DEF(clock_adjtime)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(clock_nanosleep_time64, WafexGuestClockNanosleep);
#else
    REGISTER_SYSCALL_IMPL_X32(clock_nanosleep_time64, SyscallPassthrough4<SYSCALL_DEF(clock_nanosleep)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(timer_gettime64, [](FEXCore::Core::CpuStateFrame* Frame, int32_t TimerID, uint32_t GuestCurrentValue) -> uint64_t {
      return WafexGuestTimerGettime(Frame, TimerID, GuestCurrentValue);
    });
    REGISTER_SYSCALL_IMPL_X32(
      timer_settime64,
      [](FEXCore::Core::CpuStateFrame* Frame, int32_t TimerID, int32_t Flags, uint32_t GuestNewValue, uint32_t GuestOldValue) -> uint64_t {
        return WafexGuestTimerSettime(Frame, TimerID, Flags, GuestNewValue, GuestOldValue);
      });
    REGISTER_SYSCALL_IMPL_X32(timerfd_gettime64, [](FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint32_t GuestCurrentValue) -> uint64_t {
      return WafexGuestTimerfdGettime(Frame, FD, GuestCurrentValue);
    });
    REGISTER_SYSCALL_IMPL_X32(
      timerfd_settime64, [](FEXCore::Core::CpuStateFrame* Frame, int32_t FD, int32_t Flags, uint32_t GuestNewValue, uint32_t GuestOldValue) -> uint64_t {
        return WafexGuestTimerfdSettime(Frame, FD, Flags, GuestNewValue, GuestOldValue);
      });
#else
    REGISTER_SYSCALL_IMPL_X32(timer_gettime64, SyscallPassthrough2<SYSCALL_DEF(timer_gettime)>);
    REGISTER_SYSCALL_IMPL_X32(timer_settime64, SyscallPassthrough4<SYSCALL_DEF(timer_settime)>);
    REGISTER_SYSCALL_IMPL_X32(timerfd_gettime64, SyscallPassthrough2<SYSCALL_DEF(timerfd_gettime)>);
    REGISTER_SYSCALL_IMPL_X32(timerfd_settime64, SyscallPassthrough4<SYSCALL_DEF(timerfd_settime)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(
      utimensat_time64, [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint32_t GuestPath,
                           std::uint32_t GuestTimes, std::int32_t Flags) -> std::uint64_t {
        return WafexGuestUtimensat(Frame, DirFD, GuestPath, GuestTimes, Flags);
      });
#else
    REGISTER_SYSCALL_IMPL_X32(utimensat_time64, SyscallPassthrough4<SYSCALL_DEF(utimensat)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(
      ppoll_time64, [](FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Fds, std::uint32_t Nfds, std::uint32_t Timeout,
                       std::uint32_t SignalMask, std::uint32_t SignalSetSize) -> std::uint64_t {
        return WafexGuestPpoll64(Frame, Fds, Nfds, Timeout, SignalMask, SignalSetSize);
      });
#else
    REGISTER_SYSCALL_IMPL_X32(ppoll_time64, SyscallPassthrough5<SYSCALL_DEF(ppoll)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(
      io_pgetevents_time64, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t ctx, int32_t min_nr, int32_t nr, uint32_t events,
                               uint32_t timeout, uint32_t usig) -> uint64_t {
        return WafexGuestIoPgetevents(Frame, ctx, min_nr, nr, events, timeout, usig, true, true);
      });
#else
    REGISTER_SYSCALL_IMPL_X32(io_pgetevents_time64, SyscallPassthrough6<SYSCALL_DEF(io_pgetevents)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(process_madvise,
                              [](FEXCore::Core::CpuStateFrame* Frame, int32_t PidFD, uint32_t GuestIOV, uint32_t VLen, int32_t Advice,
                                 uint32_t Flags) -> uint64_t {
                                return WafexGuestProcessMadvise32(Frame, PidFD, GuestIOV, VLen, Advice, Flags);
                              });
#else
    REGISTER_SYSCALL_IMPL_X32(process_madvise, SyscallPassthrough5<SYSCALL_DEF(process_madvise)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(
      mq_timedsend_time64, [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t GuestMessage,
                              std::uint32_t MessageLength, std::uint32_t Priority, std::uint32_t GuestTimeout) -> std::uint64_t {
        return WafexGuestMqTimedsend64(Frame, FD, GuestMessage, MessageLength, Priority, GuestTimeout);
      });
    REGISTER_SYSCALL_IMPL_X32(
      mq_timedreceive_time64, [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t GuestMessage,
                                 std::uint32_t MessageCapacity, std::uint32_t GuestPriority,
                                 std::uint32_t GuestTimeout) -> std::uint64_t {
        return WafexGuestMqTimedreceive64(Frame, FD, GuestMessage, MessageCapacity, GuestPriority, GuestTimeout);
      });
#else
    REGISTER_SYSCALL_IMPL_X32(mq_timedsend_time64, SyscallPassthrough5<SYSCALL_DEF(mq_timedsend)>);
    REGISTER_SYSCALL_IMPL_X32(mq_timedreceive_time64, SyscallPassthrough5<SYSCALL_DEF(mq_timedreceive)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(semtimedop_time64, WafexGuestSemtimedop64);
#else
    REGISTER_SYSCALL_IMPL_X32(semtimedop_time64, SyscallPassthrough4<SYSCALL_DEF(semtimedop)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(futex_time64, WafexGuestFutex);
#else
    REGISTER_SYSCALL_IMPL_X32(futex_time64, SyscallPassthrough6<SYSCALL_DEF(futex)>);
#endif
#if ARCHITECTURE_wasm64
    REGISTER_SYSCALL_IMPL_X32(sched_rr_get_interval_time64, [](FEXCore::Core::CpuStateFrame* Frame, pid_t Pid,
                                                                std::uint32_t GuestInterval) -> std::uint64_t {
      return WafexGuestSchedRRGetInterval(Frame, Pid, GuestInterval);
    });
#else
    REGISTER_SYSCALL_IMPL_X32(sched_rr_get_interval_time64, SyscallPassthrough2<SYSCALL_DEF(sched_rr_get_interval)>);
#endif
#if ARCHITECTURE_wasm64
    if (Handler->IsHostKernelVersionAtLeast(6, 6, 0)) {
      REGISTER_SYSCALL_IMPL_X32(
        fchmodat2, [](FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint32_t GuestPath,
                      std::uint32_t Mode, std::int32_t Flags) -> std::uint64_t {
          return WafexGuestFchmodat2_64(Frame, DirFD, static_cast<std::uint64_t>(GuestPath), Mode, Flags);
        });
    } else {
      REGISTER_SYSCALL_IMPL_X32(fchmodat2, UnimplementedSyscallSafe);
    }
#endif
  }
} // namespace x32
} // namespace FEX::HLE
