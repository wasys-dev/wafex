// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestMappingSync.h"

#include "FEXWasm/GuestAddressSpace.h"
#include "FEXWasm/GuestBacking.h"
#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/HostSyscall.h"
#include "FEXWasm/SharedFileBacking.h"

#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#include <vector>

namespace {
constexpr std::uint64_t GuestPageSize = 4096;
constexpr std::uint64_t GuestPageMask = GuestPageSize - 1;
constexpr std::uint32_t ValidFlags = MS_ASYNC | MS_INVALIDATE | MS_SYNC;
#ifndef RWF_NOAPPEND
constexpr int RWF_NOAPPEND = 0x00000020;
#endif

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t HostErrorResult() noexcept {
  const int Error = errno;
  return ErrorResult(Error != 0 ? Error : EIO);
}

class ScopedSyncFD final {
public:
  explicit ScopedSyncFD(int FD) noexcept
    : FD {FD} {}
  ~ScopedSyncFD() {
    const int SavedErrno = errno;
    (void)::close(FD);
    errno = SavedErrno;
  }
  ScopedSyncFD(const ScopedSyncFD&) = delete;
  ScopedSyncFD& operator=(const ScopedSyncFD&) = delete;

private:
  int FD;
};

std::uint64_t CallHostSyncFile(int FD, bool DataOnly) noexcept {
  errno = 0;
  const long Result = FEXWasm::HostSyscall(DataOnly ? SYS_fdatasync : SYS_fsync, static_cast<long>(FD));
  return Result < 0 ? HostErrorResult() : static_cast<std::uint64_t>(Result);
}

std::uint64_t WriteBackSharedMappingRange(const FEXCore::CPU::WasmGuestAddressSpace::Mapping& Mapping, std::uint64_t GuestStart,
                                          std::uint64_t FileOffset, std::uint64_t Length, bool Durable) noexcept {
  if (Length == 0 || Mapping.BusError) {
    return 0;
  }
  if (!Mapping.SharedFileChunk || !Mapping.BackingBase) {
    return ErrorResult(EIO);
  }

  const auto& Chunk = Mapping.SharedFileChunk;

  std::shared_ptr<const FEXCore::CPU::WasmGuestFileSource> FlushSource;
  std::uint64_t Completed {};
  while (Completed < Length) {
    if (GuestStart < Mapping.Base || GuestStart > std::numeric_limits<std::uint64_t>::max() - Completed ||
        FileOffset > std::numeric_limits<std::uint64_t>::max() - Completed ||
        GuestStart - Mapping.Base > std::numeric_limits<std::uint64_t>::max() - Completed) {
      return ErrorResult(EIO);
    }
    const std::uint64_t CurrentFileOffset = FileOffset + Completed;
    const std::uint64_t PageRemaining = GuestPageSize - (CurrentFileOffset & GuestPageMask);
    const std::uint64_t RangeRemaining = Length - Completed;
    const std::uint64_t PageFileOffset = CurrentFileOffset & ~GuestPageMask;
    const std::uint64_t PageLength = std::min(PageRemaining, RangeRemaining);
    auto WriteSource = Chunk->GetWritableFileSource(PageFileOffset);
    if (!WriteSource) {
      Completed += PageLength;
      continue;
    }

    struct stat FileStatus {};
    if (::fstat(WriteSource->GetFileDescriptor(), &FileStatus) != 0) {
      return HostErrorResult();
    }
    if (FileStatus.st_size < 0) {
      return ErrorResult(EIO);
    }
    const std::uint64_t FileSize = static_cast<std::uint64_t>(FileStatus.st_size);
    if (CurrentFileOffset >= FileSize) {
      Completed += PageLength;
      continue;
    }
    FlushSource = WriteSource;
    const std::uint64_t BytesToWrite = std::min(PageLength, FileSize - CurrentFileOffset);
    if (BytesToWrite > std::numeric_limits<std::uint64_t>::max() - CurrentFileOffset ||
        CurrentFileOffset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
      return ErrorResult(EOVERFLOW);
    }

    FEXCore::CPU::WasmGuestSharedFileChunk::DirtyPageSnapshot Snapshot {};
    const std::uint64_t PageByteOffset = CurrentFileOffset - PageFileOffset;
    if (PageByteOffset > GuestPageSize || BytesToWrite > GuestPageSize - PageByteOffset) {
      return ErrorResult(EIO);
    }
    {
      FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
      if (!Chunk->SnapshotDirtyRange(PageFileOffset, PageByteOffset, BytesToWrite, Snapshot)) {
        Completed += PageLength;
        continue;
      }
    }

    const std::uint64_t RangeBegin = PageByteOffset;
    const std::uint64_t RangeEnd = PageByteOffset + BytesToWrite;
    std::uint64_t Scan = RangeBegin;
    while (Scan < RangeEnd) {
      const auto IsDirty = [&](std::uint64_t Index) {
        return (Snapshot.DirtyBytes[static_cast<std::size_t>(Index / 64)] & (std::uint64_t {1} << (Index % 64))) != 0;
      };
      while (Scan < RangeEnd && !IsDirty(Scan)) {
        ++Scan;
      }
      if (Scan == RangeEnd) {
        break;
      }
      const std::uint64_t RunBegin = Scan;
      while (Scan < RangeEnd && IsDirty(Scan)) {
        ++Scan;
      }
      const std::uint64_t RunEnd = Scan;
      std::uint64_t Written {};
      while (Written < RunEnd - RunBegin) {
        const std::uint64_t AbsoluteOffset = PageFileOffset + RunBegin + Written;
        if (AbsoluteOffset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
          return ErrorResult(EOVERFLOW);
        }
        struct iovec Vector {
          .iov_base = Snapshot.Bytes.data() + RunBegin + Written,
          .iov_len = static_cast<std::size_t>(RunEnd - RunBegin - Written),
        };
        errno = 0;
        const ssize_t Result = ::pwritev2(WriteSource->GetFileDescriptor(), &Vector, 1, static_cast<off_t>(AbsoluteOffset),
                                          RWF_NOAPPEND);
        if (Result < 0) {
          if (errno == EINTR) {
            continue;
          }
          return HostErrorResult();
        }
        if (Result == 0) {
          return ErrorResult(EIO);
        }
        {
          FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
          Chunk->CompleteDirtyWriteback(PageFileOffset, Snapshot, RunBegin + Written, static_cast<std::uint64_t>(Result));
        }
        Written += static_cast<std::uint64_t>(Result);
      }
    }
    Completed += PageLength;
  }

  if (Durable && FlushSource) {
    errno = 0;
    if (::fsync(FlushSource->GetFileDescriptor()) != 0) {
      return HostErrorResult();
    }
  }
  return 0;
}
} // namespace

std::uint64_t FEX::HLE::FEXWasmWriteBackSharedFileRange(
  const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Mappings, std::uint64_t Device, std::uint64_t Inode,
  std::uint64_t FileOffset, std::uint64_t Length, bool Durable) noexcept {
  if (Length == 0 || Length > std::numeric_limits<std::uint64_t>::max() - FileOffset) {
    return Length == 0 ? 0 : ErrorResult(EOVERFLOW);
  }
  const std::uint64_t End = FileOffset + Length;
  for (const auto& Mapping : Mappings) {
    if (!Mapping.Shared || Mapping.BusError || !Mapping.FileSource || !Mapping.SharedFileChunk ||
        Mapping.FileSource->GetDevice() != Device || Mapping.FileSource->GetInode() != Inode ||
        Mapping.Length > std::numeric_limits<std::uint64_t>::max() - Mapping.FileOffset) {
      continue;
    }
    const std::uint64_t MappingEnd = Mapping.FileOffset + Mapping.Length;
    const std::uint64_t Begin = std::max(FileOffset, Mapping.FileOffset);
    const std::uint64_t RangeEnd = std::min(End, MappingEnd);
    if (Begin >= RangeEnd || Begin - Mapping.FileOffset > std::numeric_limits<std::uint64_t>::max() - Mapping.Base) {
      continue;
    }
    const std::uint64_t GuestStart = Mapping.Base + (Begin - Mapping.FileOffset);
    const std::uint64_t Result = WriteBackSharedMappingRange(Mapping, GuestStart, Begin, RangeEnd - Begin, Durable);
    if (Result != 0) {
      return Result;
    }
  }
  return 0;
}

std::uint64_t FEXWasmGuestSyncFile(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, bool DataOnly) {
  auto* Handler = FEX::HLE::_SyscallHandler;
  if (Frame == nullptr || Frame->Thread == nullptr || Frame->WasmAddressSpace == nullptr || Handler == nullptr) {
    return CallHostSyncFile(FD, DataOnly);
  }

  auto& AddressSpace = *Frame->WasmAddressSpace;
  bool PermissionsEnabled;
  {
    FEXCore::CPU::WasmGuestMemoryGuard Guard;
    PermissionsEnabled = AddressSpace.PermissionsEnabledLocked(Guard);
  }
  if (!PermissionsEnabled) {
    return CallHostSyncFile(FD, DataOnly);
  }

  errno = 0;
  const int StableFD = ::fcntl(FD, F_DUPFD_CLOEXEC, 0);
  if (StableFD < 0) {
    const std::uint64_t PinError = HostErrorResult();
    const int Flags = ::fcntl(FD, F_GETFL);
    struct stat Status {};
    if (Flags >= 0 && (Flags & O_PATH) == 0 && ::fstat(FD, &Status) == 0 && S_ISREG(Status.st_mode)) {
      // A would-be successful host sync alone cannot acknowledge mapped
      // writes when the descriptor could not be pinned for writeback.
      return PinError;
    }
    return CallHostSyncFile(FD, DataOnly);
  }
  const ScopedSyncFD Pin {StableFD};

  errno = 0;
  const int Flags = ::fcntl(StableFD, F_GETFL);
  if (Flags < 0) {
    return HostErrorResult();
  }
  if ((Flags & O_PATH) != 0) {
    return CallHostSyncFile(StableFD, DataOnly);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  auto MappingLock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Frame->Thread);
  struct stat Status {};
  errno = 0;
  if (::fstat(StableFD, &Status) != 0) {
    return HostErrorResult();
  }
  if (S_ISREG(Status.st_mode) && Status.st_size > 0) {
    std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings;
    const int CaptureResult = AddressSpace.CaptureMappings(Mappings);
    if (CaptureResult != 0) {
      return ErrorResult(CaptureResult == -ENOMEM ? ENOMEM : EIO);
    }
    const auto WritebackResult = FEX::HLE::FEXWasmWriteBackSharedFileRange(
      Mappings, static_cast<std::uint64_t>(Status.st_dev), static_cast<std::uint64_t>(Status.st_ino), 0,
      static_cast<std::uint64_t>(Status.st_size), false);
    if (WritebackResult != 0) {
      return WritebackResult;
    }
  }
  return CallHostSyncFile(StableFD, DataOnly);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestMsync64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, std::uint64_t Length, std::uint32_t Flags) {
  if ((Address & GuestPageMask) != 0 || (Flags & ~ValidFlags) != 0 || ((Flags & MS_ASYNC) != 0 && (Flags & MS_SYNC) != 0)) {
    return ErrorResult(EINVAL);
  }
  // Match the guest kernel's unsigned PAGE_ALIGN arithmetic, including its
  // wrap before the subsequent end-address overflow check.
  const std::uint64_t RoundedLength = (Length + GuestPageMask) & ~GuestPageMask;
  const std::uint64_t End = Address + RoundedLength;
  if (End < Address) {
    return ErrorResult(ENOMEM);
  }
  if (End == Address) {
    return 0;
  }
  if (Frame == nullptr || Frame->WasmAddressSpace == nullptr) {
    return ErrorResult(ENOMEM);
  }
  if (FEX::HLE::_SyscallHandler == nullptr) {
    return ErrorResult(EIO);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  // Serialize EOF checks and writeback with file-size and mapping changes.
  // Guest stores may still proceed under their short memory guards, while
  // host I/O runs without holding a guest-memory guard.
  auto MappingLock = FEXCore::GuardSignalDeferringSectionWithFallback(
    FEX::HLE::_SyscallHandler->VMATracking.Mutex, Frame->Thread);
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings;
  const int CaptureResult = Frame->WasmAddressSpace->CaptureMappings(Mappings);
  if (CaptureResult != 0) {
    return ErrorResult(CaptureResult == -ENOMEM ? ENOMEM : EIO);
  }

  std::uint64_t Cursor = Address;
  bool FoundUnmappedGap {};
  std::size_t MappingIndex {};
  while (Cursor < End) {
    while (MappingIndex < Mappings.size()) {
      const auto& Mapping = Mappings[MappingIndex];
      if (Mapping.Length > std::numeric_limits<std::uint64_t>::max() - Mapping.Base) {
        return ErrorResult(EIO);
      }
      if (Mapping.Base + Mapping.Length <= Cursor) {
        ++MappingIndex;
      } else {
        break;
      }
    }

    if (MappingIndex == Mappings.size()) {
      return ErrorResult(ENOMEM);
    }
    const auto& Mapping = Mappings[MappingIndex];
    if (Mapping.Base > Cursor) {
      // Linux's pure MS_ASYNC path has no I/O to perform, so it can report a
      // gap immediately. Other flag combinations preserve the later VMA walk.
      if (Flags == MS_ASYNC) {
        return ErrorResult(ENOMEM);
      }
      FoundUnmappedGap = true;
      Cursor = Mapping.Base;
      if (Cursor >= End) {
        return ErrorResult(ENOMEM);
      }
    }

    const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
    if (MappingEnd <= Cursor) {
      return ErrorResult(EIO);
    }

    // The pinned Linux implementation performs no work for MS_ASYNC and
    // MS_INVALIDATE beyond rejecting VM_LOCKED VMAs. CONFIG_MMU=n removes
    // mlock and VM_LOCKED from this guest kernel, so the software map has no
    // possible locked range to reject here.
    if ((Flags & MS_SYNC) != 0 && Mapping.Shared && Mapping.FileSource && !Mapping.BusError) {
      if (Mapping.SharedFileChunk) {
        const std::uint64_t MappingOffset = Cursor - Mapping.Base;
        if (MappingOffset > std::numeric_limits<std::uint64_t>::max() - Mapping.FileOffset ||
            Cursor > std::numeric_limits<std::uint64_t>::max() - (std::min(End, MappingEnd) - Cursor)) {
          return ErrorResult(EIO);
        }
        const std::uint64_t SyncResult =
          WriteBackSharedMappingRange(Mapping, Cursor, Mapping.FileOffset + MappingOffset, std::min(End, MappingEnd) - Cursor, true);
        if (SyncResult != 0) {
          return SyncResult;
        }
      } else {
        const int StableFD = Mapping.FileSource->GetFileDescriptor();
        if (StableFD < 0) {
          return ErrorResult(EBADF);
        }

        // Preserve the older host-backed shared-file path. It has no typed
        // managed chunk from which bytes can be copied out to the file.
        errno = 0;
        if (::fsync(StableFD) != 0) {
          return HostErrorResult();
        }
      }
    }

    Cursor = std::min(End, MappingEnd);
  }

  return FoundUnmappedGap ? ErrorResult(ENOMEM) : 0;
}
