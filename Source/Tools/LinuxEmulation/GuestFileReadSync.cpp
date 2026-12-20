// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestFileReadSync.h"
#include "Tools/LinuxEmulation/GuestFDKindCache.h"

#include "Tools/LinuxEmulation/AuxiliaryFileMappingScope.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "wafex/GuestIOBounce.h"
#include "Tools/LinuxEmulation/GuestMappingSync.h"
#include "Tools/LinuxEmulation/PrivateFileMapping.h"
#include "Tools/LinuxEmulation/SharedFileLeaseClient.h"

#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

namespace FEX::HLE {
namespace {
std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

int HostError() noexcept {
  return errno != 0 ? errno : EIO;
}

class ScopedFileDescriptor final {
public:
  explicit ScopedFileDescriptor(int FD) noexcept
    : FD {FD} {}

  ~ScopedFileDescriptor() noexcept {
    const int SavedErrno = errno;
    if (FD >= 0) {
      (void)::close(FD);
    }
    errno = SavedErrno;
  }

  ScopedFileDescriptor(const ScopedFileDescriptor&) = delete;
  ScopedFileDescriptor& operator=(const ScopedFileDescriptor&) = delete;

  [[nodiscard]] int Get() const noexcept {
    return FD;
  }

  [[nodiscard]] int Release() noexcept {
    const int Result = FD;
    FD = -1;
    return Result;
  }

private:
  int FD;
};

long RawSendfile64(std::int32_t OutFD, std::int32_t InFD, std::int64_t* Offset, std::uint64_t Count) noexcept {
  static_assert(sizeof(long) == sizeof(std::uint64_t));
  errno = 0;
  return ::syscall(static_cast<long>(SYS_sendfile64), static_cast<long>(OutFD), static_cast<long>(InFD),
                   static_cast<long>(reinterpret_cast<std::uintptr_t>(Offset)), static_cast<long>(Count), 0L, 0L);
}

int ErrorFromLinuxResult(std::uint64_t Result) noexcept {
  const auto SignedResult = static_cast<std::int64_t>(Result);
  if (SignedResult >= 0 || SignedResult == std::numeric_limits<std::int64_t>::min()) {
    return EIO;
  }
  const auto Error = -SignedResult;
  return Error <= std::numeric_limits<int>::max() ? static_cast<int>(Error) : EIO;
}

const WasmAuxiliaryFileMappingSession* MatchingWritableManagedFileSession(const struct stat& FileStatus) noexcept {
  const auto* Session = WasmAuxiliaryFileMappingScope::Current();
  if (Session == nullptr || !Session->Writable || !Session->Client || !Session->ManagedFileIdentity) {
    return nullptr;
  }

  const auto [Device, Inode] = *Session->ManagedFileIdentity;
  if (Device != static_cast<std::uint64_t>(FileStatus.st_dev) || Inode != static_cast<std::uint64_t>(FileStatus.st_ino)) {
    return nullptr;
  }
  return Session;
}

enum class BorrowedReadFDStatus : std::uint8_t {
  Valid,
  DelegateToHost,
  Stale,
};

BorrowedReadFDStatus CheckBorrowedReadFD(int FD) noexcept {
  const int SavedErrno = errno;
  BorrowedReadFDStatus Status = BorrowedReadFDStatus::DelegateToHost;
  errno = 0;
  const int FileFlags = ::fcntl(FD, F_GETFL);
  if (FileFlags >= 0) {
#ifdef O_PATH
    const bool IsPathOnly = (FileFlags & O_PATH) != 0;
#else
    constexpr bool IsPathOnly = false;
#endif
    if (!IsPathOnly && (FileFlags & O_ACCMODE) != O_WRONLY) {
      Status = WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(FD) ? BorrowedReadFDStatus::Valid
                                                                       : BorrowedReadFDStatus::Stale;
    }
  }
  errno = SavedErrno;
  return Status;
}

std::uint64_t FlushManagedFileSession(const WasmAuxiliaryFileMappingSession& Session, int StableFD) noexcept {
  const int FlushResult = Session.Client->FlushFile(StableFD);
  if (FlushResult == 0) {
    return 0;
  }
  const int Error = FlushResult < 0 ? ErrorFromLinuxResult(static_cast<std::uint64_t>(static_cast<std::int64_t>(FlushResult))) : EIO;
  return ErrorResult(Error);
}

std::uint64_t PrepareRegularFileReadInputSync(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t FD,
                                              bool WholeFile, std::int64_t Offset, std::uint64_t Count, int& StableFD,
                                              bool& Borrowed, GuestReadFileClassification* Classification,
                                              const struct stat* PreStatus = nullptr) noexcept {
  StableFD = -1;
  Borrowed = false;
  if (Classification != nullptr) {
    *Classification = {};
  }
  if (Count == 0 || (!WholeFile && Offset < 0) || Frame == nullptr || Handler == nullptr || Frame->Thread == nullptr ||
      Frame->WasmAddressSpace == nullptr) {
    return 0;
  }

  const bool PermissionsEnabled = Frame->WasmAddressSpace->PermissionsEnabledFast();
  const bool HasSharedFileMappings = PermissionsEnabled && Frame->WasmAddressSpace->HasSharedFileMappingsFast();
  if (!PermissionsEnabled) {
    return 0;
  }

  const bool BorrowOriginalFD = WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(FD);
  const auto* CurrentSession = WasmAuxiliaryFileMappingScope::Current();
  const bool HasWritableSession = CurrentSession != nullptr && CurrentSession->Writable;
  if (!BorrowOriginalFD && !HasSharedFileMappings && !HasWritableSession) {
    return 0;
  }
  if (!BorrowOriginalFD) {
    // Fast-path: pipes, sockets, character devices, FIFOs, and regular files
    // whose (st_dev, st_ino) do not match any shared file mapping or writable
    // managed session never need F_DUPFD_CLOEXEC / F_GETFL / CaptureMappings.
    if (WholeFile && PreStatus == nullptr &&
        FEX::HLE::WafexGetCachedGuestFDKind(FD) == FEX::HLE::GuestFDKind::NonRegular) {
      if (Classification != nullptr) {
        Classification->HasDirectIO = true;
        Classification->IsDirectIO = false;
      }
      return 0;
    }
    struct stat LocalStatus {};
    const struct stat* StatusPtr = PreStatus;
    if (StatusPtr == nullptr && ::fstat(FD, &LocalStatus) == 0) {
      StatusPtr = &LocalStatus;
    }
    if (StatusPtr != nullptr) {
      const bool IsReg = S_ISREG(StatusPtr->st_mode);
      if (PreStatus == nullptr) {
        FEX::HLE::WafexSetCachedGuestFDKind(FD, IsReg ? FEX::HLE::GuestFDKind::Regular : FEX::HLE::GuestFDKind::NonRegular);
      }
      bool SkipSync = !IsReg;
      if (!SkipSync) {
        bool HasMatchingInode {};
        {
          FEXCore::CPU::WasmGuestMemoryReadGuard MemoryGuard;
          HasMatchingInode = Frame->WasmAddressSpace->HasSharedFileMappingForInodeLocked(
            static_cast<std::uint64_t>(StatusPtr->st_dev), static_cast<std::uint64_t>(StatusPtr->st_ino), MemoryGuard);
        }
        SkipSync = !HasMatchingInode && MatchingWritableManagedFileSession(*StatusPtr) == nullptr;
      }
      if (SkipSync) {
        if (Classification != nullptr) {
          Classification->HasMode = true;
          Classification->Mode = StatusPtr->st_mode;
          if (!FEX::HLE::ShouldProbeDirectIOForMode(StatusPtr->st_mode)) {
            Classification->HasDirectIO = true;
            Classification->IsDirectIO = false;
          }
        }
        return 0;
      }
    }
  }
  int DuplicatedFD = -1;
  int ReadFD = FD;
  if (!BorrowOriginalFD) {
    // Pin only descriptors that can be classified as readable regular files.
    // Resource pressure or classification failure must leave the real read
    // responsible for its ordinary descriptor errors.
    errno = 0;
    DuplicatedFD = ::fcntl(FD, F_DUPFD_CLOEXEC, 0);
    if (DuplicatedFD < 0) {
      return 0;
    }
    ReadFD = DuplicatedFD;
  }
  ScopedFileDescriptor StableSource {DuplicatedFD};

  errno = 0;
  const int FileFlags = ::fcntl(ReadFD, F_GETFL);
  if (FileFlags < 0) {
    return 0;
  }
#ifdef O_PATH
  if ((FileFlags & O_PATH) != 0) {
    return 0;
  }
#endif
  if ((FileFlags & O_ACCMODE) == O_WRONLY) {
    return 0;
  }

  struct stat InitialFileStatus {};
  if (::fstat(ReadFD, &InitialFileStatus) != 0) {
    return 0;
  }
  if (Classification != nullptr) {
    Classification->HasMode = true;
    Classification->Mode = InitialFileStatus.st_mode;
    if (FEX::HLE::ShouldProbeDirectIOForMode(InitialFileStatus.st_mode)) {
      Classification->HasDirectIO = true;
#ifdef O_DIRECT
      Classification->IsDirectIO = (FileFlags & O_DIRECT) != 0;
#else
      Classification->IsDirectIO = false;
#endif
    } else {
      Classification->HasDirectIO = true;
      Classification->IsDirectIO = false;
    }
  }
  if (!S_ISREG(InitialFileStatus.st_mode) || InitialFileStatus.st_size < 0) {
    if (BorrowOriginalFD) {
      return ErrorResult(ESTALE);
    }
    return 0;
  }
  if (BorrowOriginalFD && MatchingWritableManagedFileSession(InitialFileStatus) == nullptr) {
    return ErrorResult(ESTALE);
  }

  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings;
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Frame->Thread);
    const int CaptureResult = Frame->WasmAddressSpace->CaptureSharedFileMappings(Mappings);
    if (CaptureResult != 0) {
      const int Error = CaptureResult == std::numeric_limits<int>::min() ? EIO : -CaptureResult;
      return ErrorResult(Error > 0 ? Error : EIO);
    }

    struct stat FileStatus {};
    errno = 0;
    if (::fstat(ReadFD, &FileStatus) != 0) {
      if (BorrowOriginalFD) {
        return 0;
      }
      // Preserve the real read path if the stable descriptor cannot be
      // classified after acquiring the mapping transaction.
      StableFD = StableSource.Release();
      return 0;
    }
    if (!S_ISREG(FileStatus.st_mode) || FileStatus.st_size < 0) {
      if (BorrowOriginalFD) {
        return ErrorResult(ESTALE);
      }
      // Preserve the real read path if the stable descriptor cannot be
      // classified after acquiring the mapping transaction.
      StableFD = StableSource.Release();
      return 0;
    }

    const auto* ManagedSession = MatchingWritableManagedFileSession(FileStatus);
    if (BorrowOriginalFD && ManagedSession == nullptr) {
      return ErrorResult(ESTALE);
    }

    const std::uint64_t FileSize = static_cast<std::uint64_t>(FileStatus.st_size);
    const std::uint64_t FileOffset = WholeFile ? 0 : static_cast<std::uint64_t>(Offset);
    std::uint64_t SyncLength {};
    if (WholeFile) {
      SyncLength = FileSize;
    } else if (FileOffset < FileSize) {
      SyncLength = std::min(Count, FileSize - FileOffset);
    }
    if (SyncLength != 0) {
      if (ManagedSession != nullptr) {
        const std::uint64_t FlushResult = FlushManagedFileSession(*ManagedSession, ReadFD);
        if (FlushResult != 0) {
          return FlushResult;
        }
      }
      const std::uint64_t SyncResult = WafexWriteBackSharedFileRange(
        Mappings, static_cast<std::uint64_t>(FileStatus.st_dev), static_cast<std::uint64_t>(FileStatus.st_ino), FileOffset,
        SyncLength, false, ManagedSession == nullptr);
      if (SyncResult != 0) {
        return ErrorResult(ErrorFromLinuxResult(SyncResult));
      }
    }
  }

  if (BorrowOriginalFD) {
    StableFD = FD;
    Borrowed = true;
  } else {
    StableFD = StableSource.Release();
  }
  return 0;
}
} // namespace

bool WafexBorrowedReadFDIsStale(int FD) noexcept {
  return CheckBorrowedReadFD(FD) == BorrowedReadFDStatus::Stale;
}

std::uint64_t WafexPrepareRegularFileReadSync(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t FD,
                                               std::uint64_t Count, int& StableFD, bool& Borrowed,
                                               GuestReadFileClassification* Classification) noexcept {
  return PrepareRegularFileReadInputSync(Frame, Handler, FD, true, 0, Count, StableFD, Borrowed, Classification);
}

std::uint64_t WafexPreparePreadInputSync(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t FD,
                                           std::int64_t Offset, std::uint64_t Count, int& StableFD, bool& Borrowed,
                                           GuestReadFileClassification* Classification, const struct stat* PreStatus) noexcept {
  return PrepareRegularFileReadInputSync(Frame, Handler, FD, false, Offset, Count, StableFD, Borrowed, Classification, PreStatus);
}

std::uint64_t WafexPrepareSendfileInputSync(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t OutFD,
                                              std::int32_t InFD, const std::int64_t* InputOffset, std::uint64_t Count,
                                              int& StableInFD, bool& Borrowed) noexcept {
  StableInFD = -1;
  Borrowed = false;
  if (Count == 0 || Frame == nullptr || Handler == nullptr || Frame->Thread == nullptr || Frame->WasmAddressSpace == nullptr) {
    return 0;
  }

  if (!Frame->WasmAddressSpace->PermissionsEnabledFast()) {
    return 0;
  }

  // Keep ordinary sources stable with a duplicate. A managed writable source
  // borrows its original descriptor so closing an internal duplicate cannot
  // release process-owned POSIX locks.
  const bool BorrowOriginalFD = WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(InFD);
  int DuplicatedFD = -1;
  int ReadFD = InFD;
  if (!BorrowOriginalFD) {
    errno = 0;
    DuplicatedFD = ::fcntl(InFD, F_DUPFD_CLOEXEC, 0);
    if (DuplicatedFD < 0) {
      // Descriptor pressure from the internal pin must not replace sendfile's
      // own result. Fall back to its original descriptor path.
      return 0;
    }
    ReadFD = DuplicatedFD;
  }
  ScopedFileDescriptor StableSource {DuplicatedFD};

  // A closed output number can be allocated by the source pin. Drop the pin
  // and let sendfile check the actual descriptors and original byte count.
  if (DuplicatedFD >= 0 && DuplicatedFD == OutFD) {
    return 0;
  }

  // The zero-byte call checks sendfile's basic input, offset, output, and
  // access-mode conditions before dirty bytes are written back. Keep a private
  // offset copy because the real syscall owns the caller's offset update.
  std::int64_t ProbeOffset {};
  std::int64_t* ProbeOffsetPointer {};
  if (InputOffset != nullptr) {
    ProbeOffset = *InputOffset;
    ProbeOffsetPointer = &ProbeOffset;
  }
  const long ProbeResult = RawSendfile64(OutFD, ReadFD, ProbeOffsetPointer, 0);
  if (ProbeResult < 0) {
    return ErrorResult(HostError());
  }
  if (ProbeResult != 0) {
    return ErrorResult(EIO);
  }

  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings;
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Frame->Thread);
    const int CaptureResult = Frame->WasmAddressSpace->CaptureSharedFileMappings(Mappings);
    if (CaptureResult != 0) {
      const int Error = CaptureResult == std::numeric_limits<int>::min() ? EIO : -CaptureResult;
      return ErrorResult(Error > 0 ? Error : EIO);
    }

    struct stat FileStatus {};
    errno = 0;
    if (::fstat(ReadFD, &FileStatus) != 0) {
      // Non-regular files and unusual fstat failures remain on sendfile's real
      // path. The preflight already established the ordinary descriptor checks.
      if (!BorrowOriginalFD) {
        StableInFD = StableSource.Release();
      }
      return 0;
    }
    if (!S_ISREG(FileStatus.st_mode) || FileStatus.st_size < 0) {
      if (BorrowOriginalFD) {
        return ErrorResult(ESTALE);
      }
      StableInFD = StableSource.Release();
      return 0;
    }

    const auto* ManagedSession = MatchingWritableManagedFileSession(FileStatus);
    if (BorrowOriginalFD && ManagedSession == nullptr) {
      return ErrorResult(ESTALE);
    }

    const std::uint64_t FileSize = static_cast<std::uint64_t>(FileStatus.st_size);
    std::uint64_t FileOffset {};
    std::uint64_t SyncLength {};
    if (InputOffset == nullptr) {
      // Input f_pos is shared and must remain owned by the kernel sendfile call.
      // Flush only the existing file range without trying to infer that position.
      SyncLength = FileSize;
    } else if (*InputOffset >= 0) {
      FileOffset = static_cast<std::uint64_t>(*InputOffset);
      if (FileOffset < FileSize) {
        SyncLength = std::min(Count, FileSize - FileOffset);
      }
    }

    if (SyncLength != 0) {
      if (ManagedSession != nullptr) {
        const std::uint64_t FlushResult = FlushManagedFileSession(*ManagedSession, ReadFD);
        if (FlushResult != 0) {
          return FlushResult;
        }
      }
      // Later checks that depend on the requested byte count still belong to
      // the one real sendfile syscall. If one of those checks fails, this
      // buffered source writeback remains visible, as it cannot be rolled back.
      const std::uint64_t SyncResult = WafexWriteBackSharedFileRange(
        Mappings, static_cast<std::uint64_t>(FileStatus.st_dev), static_cast<std::uint64_t>(FileStatus.st_ino), FileOffset,
        SyncLength, false, ManagedSession == nullptr);
      if (SyncResult != 0) {
        return ErrorResult(ErrorFromLinuxResult(SyncResult));
      }
    }
  }

  if (BorrowOriginalFD) {
    StableInFD = InFD;
    Borrowed = true;
  } else {
    StableInFD = StableSource.Release();
  }
  return 0;
}

std::uint64_t WafexPrepareSpliceInputSync(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t InFD,
                                            std::int32_t OutFD, const std::int64_t* InputOffset, bool OutputOffsetPresent,
                                            std::uint64_t Length, int& StableInFD, bool& Borrowed) noexcept {
  StableInFD = -1;
  Borrowed = false;
  if (Length == 0 || OutputOffsetPresent || (InputOffset != nullptr && *InputOffset < 0) || Frame == nullptr || Handler == nullptr ||
      Frame->Thread == nullptr || Frame->WasmAddressSpace == nullptr) {
    return 0;
  }

  if (!Frame->WasmAddressSpace->PermissionsEnabledFast()) {
    return 0;
  }

  // Pin ordinary sources. Borrow a managed source so an internal close cannot
  // release process-owned POSIX locks.
  const bool BorrowOriginalFD = WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(InFD);
  int DuplicatedFD = -1;
  int ReadFD = InFD;
  if (!BorrowOriginalFD) {
    errno = 0;
    DuplicatedFD = ::fcntl(InFD, F_DUPFD_CLOEXEC, 0);
    if (DuplicatedFD < 0) {
      return 0;
    }
    ReadFD = DuplicatedFD;
  }
  ScopedFileDescriptor StableSource {DuplicatedFD};

  errno = 0;
  const int InputFlags = ::fcntl(ReadFD, F_GETFL);
  if (InputFlags < 0) {
    return 0;
  }
  bool InputPathOnly {};
#ifdef O_PATH
  InputPathOnly = (InputFlags & O_PATH) != 0;
#endif
  if (InputPathOnly || (InputFlags & O_ACCMODE) == O_WRONLY) {
    return 0;
  }

  struct stat InitialInputStatus {};
  if (::fstat(ReadFD, &InitialInputStatus) != 0) {
    return 0;
  }
  if (!S_ISREG(InitialInputStatus.st_mode) || InitialInputStatus.st_size < 0) {
    if (!BorrowOriginalFD) {
      return 0;
    }
    // Defer managed-source identity failure until after destination
    // validation, then confirm it from the locked fstat snapshot below.
  }

  struct stat OutputStatus {};
  if (::fstat(OutFD, &OutputStatus) != 0 || !S_ISFIFO(OutputStatus.st_mode)) {
    return 0;
  }
  errno = 0;
  const int OutputFlags = ::fcntl(OutFD, F_GETFL);
  if (OutputFlags < 0) {
    return 0;
  }
  bool OutputPathOnly {};
#ifdef O_PATH
  OutputPathOnly = (OutputFlags & O_PATH) != 0;
#endif
  if (OutputPathOnly || (OutputFlags & O_ACCMODE) == O_RDONLY) {
    return 0;
  }

  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings;
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Frame->Thread);
    const int CaptureResult = Frame->WasmAddressSpace->CaptureSharedFileMappings(Mappings);
    if (CaptureResult != 0) {
      const int Error = CaptureResult == std::numeric_limits<int>::min() ? EIO : -CaptureResult;
      return ErrorResult(Error > 0 ? Error : EIO);
    }

    struct stat FileStatus {};
    errno = 0;
    if (::fstat(ReadFD, &FileStatus) != 0) {
      // Preserve the real syscall path for unusual fstat failures. An ordinary
      // source retains its duplicate so the later transfer uses the same file.
      if (!BorrowOriginalFD) {
        StableInFD = StableSource.Release();
      }
      return 0;
    }
    if (!S_ISREG(FileStatus.st_mode) || FileStatus.st_size < 0) {
      if (BorrowOriginalFD) {
        return ErrorResult(ESTALE);
      }
      StableInFD = StableSource.Release();
      return 0;
    }

    const auto* ManagedSession = MatchingWritableManagedFileSession(FileStatus);
    if (BorrowOriginalFD && ManagedSession == nullptr) {
      return ErrorResult(ESTALE);
    }

    const std::uint64_t FileSize = static_cast<std::uint64_t>(FileStatus.st_size);
    std::uint64_t FileOffset {};
    std::uint64_t SyncLength {};
    if (InputOffset == nullptr) {
      // splice owns the shared f_pos update. Without an explicit offset, flush
      // the source file's valid range rather than trying to infer f_pos.
      SyncLength = FileSize;
    } else {
      FileOffset = static_cast<std::uint64_t>(*InputOffset);
      if (FileOffset < FileSize) {
        SyncLength = std::min(Length, FileSize - FileOffset);
      }
    }

    if (SyncLength != 0) {
      if (ManagedSession != nullptr) {
        const std::uint64_t FlushResult = FlushManagedFileSession(*ManagedSession, ReadFD);
        if (FlushResult != 0) {
          return FlushResult;
        }
      }
      const std::uint64_t SyncResult = WafexWriteBackSharedFileRange(
        Mappings, static_cast<std::uint64_t>(FileStatus.st_dev), static_cast<std::uint64_t>(FileStatus.st_ino), FileOffset, SyncLength,
        false, ManagedSession == nullptr);
      if (SyncResult != 0) {
        return ErrorResult(ErrorFromLinuxResult(SyncResult));
      }
    }
  }

  if (BorrowOriginalFD) {
    StableInFD = InFD;
    Borrowed = true;
  } else {
    StableInFD = StableSource.Release();
  }
  return 0;
}
} // namespace FEX::HLE
