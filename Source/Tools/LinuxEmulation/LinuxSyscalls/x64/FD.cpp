// SPDX-License-Identifier: MIT
/*
$info$
tags: LinuxSyscalls|syscalls-x86-64
$end_info$
*/

#include "LinuxSyscalls/FileManagement.h"
#include "Tools/LinuxEmulation/GuestFDKindCache.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/x64/Syscalls.h"
#include "LinuxSyscalls/x64/Types.h"

#if defined(ARCHITECTURE_wasm64)
#include "Tools/LinuxEmulation/GuestFcntl.h"
#include "Tools/LinuxEmulation/GuestSelect.h"
#include "Tools/LinuxEmulation/GuestStat.h"
#include "Tools/LinuxEmulation/GuestStatFS.h"
#include "Tools/LinuxEmulation/GuestDirectory.h"
#include "Tools/LinuxEmulation/GuestLegacyFileTime.h"
#endif

#include <FEXCore/Utils/CompilerDefs.h>
#include <FEXCore/Utils/MathUtils.h>

#include <fcntl.h>
#include <poll.h>
#include <stddef.h>
#include "Tools/LinuxEmulation/SyscallSoundnessValidation.h"
#include <stdint.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/sendfile.h>
#include <sys/timerfd.h>
#include <syscall.h>
#include <time.h>
#include <unistd.h>

namespace FEX::HLE::x64 {
void RegisterFD(FEX::HLE::SyscallHandler* Handler) {
  REGISTER_SYSCALL_IMPL_X64(
    select, [](FEXCore::Core::CpuStateFrame* Frame, int nfds, fd_set* readfds, fd_set* writefds, fd_set* exceptfds, struct timeval* timeout) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
      return WafexGuestSelect(Frame, nfds, reinterpret_cast<uintptr_t>(readfds), reinterpret_cast<uintptr_t>(writefds),
                                reinterpret_cast<uintptr_t>(exceptfds), reinterpret_cast<uintptr_t>(timeout));
#else
      ///< All FD arrays need to be writable
      if (nfds > 0) {
        const size_t SetBytes = FEX::HLE::SelectFDSetBytes(nfds);
        FaultSafeUserMemAccess::VerifyIsWritableOrNull(readfds, SetBytes);
        FaultSafeUserMemAccess::VerifyIsWritableOrNull(writefds, SetBytes);
        FaultSafeUserMemAccess::VerifyIsWritableOrNull(exceptfds, SetBytes);
      }
      FaultSafeUserMemAccess::VerifyIsReadableOrNull(timeout, sizeof(*timeout));
      ///< timeout doesn't actually need to be writable, this is a quirk of glibc. Kernel just doesn't update timeout if not possible.
      FaultSafeUserMemAccess::VerifyIsWritableOrNull(timeout, sizeof(*timeout));
      uint64_t Result = ::select(nfds, readfds, writefds, exceptfds, timeout);
      SYSCALL_ERRNO();
#endif
    });

  REGISTER_SYSCALL_IMPL_X64(fcntl, [](FEXCore::Core::CpuStateFrame* Frame, int fd, int cmd, uint64_t arg) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
    return WafexGuestFcntl(Frame, fd, cmd, arg);
#else
    uint64_t Result {};
    switch (cmd) {
    case F_GETFL:
      Result = ::fcntl(fd, cmd, arg);
      if (Result != -1) {
        Result = FEX::HLE::RemapToX86Flags(Result);
      }
      break;
    case F_SETFL: Result = ::fcntl(fd, cmd, FEX::HLE::RemapFromX86Flags(arg)); break;
    default: Result = ::fcntl(fd, cmd, arg); break;
    }
    SYSCALL_ERRNO();
#endif
  });

  REGISTER_SYSCALL_IMPL_X64(
    futimesat, [](FEXCore::Core::CpuStateFrame* Frame, int dirfd, const char* pathname, const struct timeval times[2]) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
      return WafexGuestFutimesat(Frame, dirfd, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pathname)),
                                   static_cast<uint64_t>(reinterpret_cast<uintptr_t>(times)));
#else
      return FEX::HLE::futimesat_compat<timeval>(dirfd, pathname, times);
#endif
    });

  REGISTER_SYSCALL_IMPL_X64(stat, [](FEXCore::Core::CpuStateFrame* Frame, const char* pathname, FEX::HLE::x64::guest_stat* buf) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
    return WafexGuestStat(Frame, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pathname)),
                            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(buf)));
#else
    FaultSafeUserMemAccess::VerifyIsStringReadableMaxSize(pathname, PATH_MAX);
    FaultSafeUserMemAccess::VerifyIsWritable(buf, sizeof(*buf));
    struct stat host_stat;
    uint64_t Result = FEX::HLE::_SyscallHandler->FM.Stat(pathname, &host_stat);
    if (Result != -1) {
      *buf = host_stat;
    }
    SYSCALL_ERRNO();
#endif
  });

  REGISTER_SYSCALL_IMPL_X64(fstat, [](FEXCore::Core::CpuStateFrame* Frame, int fd, FEX::HLE::x64::guest_stat* buf) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
    return WafexGuestFstat(Frame, fd, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(buf)));
#else
    FaultSafeUserMemAccess::VerifyIsWritable(buf, sizeof(*buf));
    struct stat host_stat;
    uint64_t Result = ::fstat(fd, &host_stat);
    if (Result != -1) {
      *buf = host_stat;
    }
    SYSCALL_ERRNO();
#endif
  });

  REGISTER_SYSCALL_IMPL_X64(lstat, [](FEXCore::Core::CpuStateFrame* Frame, const char* path, FEX::HLE::x64::guest_stat* buf) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
    return WafexGuestLstat(Frame, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(path)),
                             static_cast<uint64_t>(reinterpret_cast<uintptr_t>(buf)));
#else
    FaultSafeUserMemAccess::VerifyIsStringReadableMaxSize(path, PATH_MAX);
    FaultSafeUserMemAccess::VerifyIsWritable(buf, sizeof(*buf));
    struct stat host_stat;
    uint64_t Result = FEX::HLE::_SyscallHandler->FM.Lstat(path, &host_stat);
    if (Result != -1) {
      *buf = host_stat;
    }
    SYSCALL_ERRNO();
#endif
  });

  REGISTER_SYSCALL_IMPL_X64(
    newfstatat, [](FEXCore::Core::CpuStateFrame* Frame, int dirfd, const char* pathname, FEX::HLE::x64::guest_stat* buf, int flag) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
      return WafexGuestNewFstatat(Frame, dirfd, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pathname)),
                                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(buf)), flag);
#else
      FaultSafeUserMemAccess::VerifyIsStringReadableMaxSize(pathname, PATH_MAX);
      FaultSafeUserMemAccess::VerifyIsWritable(buf, sizeof(*buf));
      struct stat host_stat;
      uint64_t Result = FEX::HLE::_SyscallHandler->FM.NewFSStatAt(dirfd, pathname, &host_stat, flag);
      if (Result != -1) {
        *buf = host_stat;
      }
      SYSCALL_ERRNO();
#endif
    });

  REGISTER_SYSCALL_IMPL_X64(getdents, [](FEXCore::Core::CpuStateFrame* Frame, int fd, void* dirp, uint32_t count) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
    return WafexGuestGetdents(Frame, fd, reinterpret_cast<uintptr_t>(dirp), count);
#else
    return GetDentsEmulation<false>(fd, reinterpret_cast<FEX::HLE::x64::linux_dirent*>(dirp), count);
#endif
  });

  REGISTER_SYSCALL_IMPL_X64(getdents64, [](FEXCore::Core::CpuStateFrame* Frame, int fd, void* dirp, uint32_t count) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
    return WafexGuestGetdents64(Frame, fd, reinterpret_cast<uintptr_t>(dirp), count);
#else
    uint64_t Result = ::syscall(SYSCALL_DEF(getdents64), static_cast<uint64_t>(fd), dirp, static_cast<uint64_t>(count));
    if (Result != -1) {
      // Check for and hide the RootFS FD
      for (size_t i = 0; i < Result;) {
        linux_dirent_64* Incoming = (linux_dirent_64*)(reinterpret_cast<uint64_t>(dirp) + i);
        const uint16_t RecLen = Incoming->d_reclen;
        if (!FEX::HLE::IsValidDirent64RecLen(RecLen, Result - i, offsetof(linux_dirent_64, d_name))) {
          break;
        }
        if (FEX::HLE::_SyscallHandler->FM.IsProtectedFile(fd, Incoming->d_ino)) {
          Result -= RecLen;
          memmove(Incoming, (linux_dirent_64*)(reinterpret_cast<uint64_t>(Incoming) + RecLen), Result - i);
          continue;
        }
        i += RecLen;
      }
    }
    SYSCALL_ERRNO();
#endif
  });

  REGISTER_SYSCALL_IMPL_X64(dup2, [](FEXCore::Core::CpuStateFrame* Frame, int oldfd, int newfd) -> uint64_t {
    uint64_t Result = ::dup2(oldfd, newfd);
    if (Result != static_cast<uint64_t>(-1)) {
      FEX::HLE::WafexInvalidateGuestFDKind(newfd);
    }
    SYSCALL_ERRNO();
  });

  REGISTER_SYSCALL_IMPL_X64(statfs, [](FEXCore::Core::CpuStateFrame* Frame, const char* path, struct statfs* buf) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
    return WafexGuestStatFS(Frame, reinterpret_cast<uintptr_t>(path), reinterpret_cast<uintptr_t>(buf));
#else
    FaultSafeUserMemAccess::VerifyIsStringReadableMaxSize(path, PATH_MAX);
    FaultSafeUserMemAccess::VerifyIsWritable(buf, sizeof(*buf));
    uint64_t Result = FEX::HLE::_SyscallHandler->FM.Statfs(path, buf);
    SYSCALL_ERRNO();
#endif
  });
}
} // namespace FEX::HLE::x64
