// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestMappingSync.h"
#include "GuestMappingRefresh.h"

#include "Tools/LinuxEmulation/AuxiliaryFileMappingScope.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestAuxiliaryReadBacking.h"
#include "Interface/Core/Runtime/GuestBacking.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/SharedFileLeaseClient.h"
#include "Interface/Core/Runtime/SharedFileBacking.h"

#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include <vector>

#if defined(__wasm__) && __SIZEOF_POINTER__ == 8
extern "C" std::int64_t WafexKernelVfsWriteSeq()
  __attribute__((import_module("linux_vfs_seq"), import_name("read")));
extern "C" std::int64_t WafexKernelVfsInoDirty(std::int64_t Ino, std::int64_t SinceSeq)
  __attribute__((import_module("linux_vfs_seq"), import_name("ino_dirty")));
#endif

namespace {
inline std::uint64_t ReadKernelVfsWriteSeq() noexcept {
#if defined(__wasm__) && __SIZEOF_POINTER__ == 8
  const std::int64_t Raw = ::WafexKernelVfsWriteSeq();
  return Raw > 0 ? static_cast<std::uint64_t>(Raw) : 0ULL;
#else
  return 0ULL;
#endif
}

// Returns 0 if unchanged since SinceSeq, packed (page_count << 32) | page_start
// if all mutations since SinceSeq fit in one 4 KiB page span, or -1 if full
// refresh is required (or unavailable on older kernels / host builds).
inline std::int64_t ReadKernelVfsInoDirty(std::uint64_t Ino, std::uint64_t SinceSeq) noexcept {
#if defined(__wasm__) && __SIZEOF_POINTER__ == 8
  if (SinceSeq == 0 || Ino == 0) {
    return -1;
  }
  return ::WafexKernelVfsInoDirty(static_cast<std::int64_t>(Ino), static_cast<std::int64_t>(SinceSeq));
#else
  (void)Ino;
  (void)SinceSeq;
  return -1;
#endif
}

std::mutex SharedRefreshDedupMutex {};
std::atomic<std::uint64_t> LastRefreshedVfsWriteSeq {0};
std::atomic<std::uint64_t> LastSmallRefreshedVfsWriteSeq {0};
std::atomic<std::uint64_t> LastRefreshedMapIdentity {0};
std::atomic<std::uint64_t> LastRefreshedSnapshotSeq {0};
constinit thread_local FEX::HLE::Detail::SharedMappingRefreshCompletedTuple LastCompletedRefresh {};
constexpr std::uint64_t GuestPageSize = 4096;
constexpr std::uint64_t GuestPageMask = GuestPageSize - 1;
constexpr std::uint32_t ValidFlags = MS_ASYNC | MS_INVALIDATE | MS_SYNC;
constexpr std::uint32_t ValidSyncRangeFlags = SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER;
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

struct SharedMappingStatKey {
  std::uint64_t Device {};
  std::uint64_t Inode {};

  bool operator==(const SharedMappingStatKey&) const noexcept = default;
};

using FEX::HLE::Detail::SharedMappingObservation;

// Last complete, sorted shared-map snapshot. Protected along with the
// published identity and snapshot by SharedRefreshDedupMutex.
std::vector<SharedMappingObservation> CompletedMappings;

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

struct FileSyncRequest {
  long Number;
  std::int64_t Offset {};
  std::int64_t Length {};
  std::uint32_t Flags {};

  std::uint64_t Call(int FD) const noexcept {
    errno = 0;
    const long Result = Wafex::HostSyscall(Number, static_cast<long>(FD), static_cast<long>(Offset),
                                            static_cast<long>(Length), static_cast<long>(Flags));
    return Result < 0 ? HostErrorResult() : static_cast<std::uint64_t>(Result);
  }
};

std::uint64_t WriteBackSharedMappingRange(const FEXCore::CPU::WasmGuestAddressSpace::Mapping& Mapping, std::uint64_t GuestStart,
                                          std::uint64_t FileOffset, std::uint64_t Length, bool Durable,
                                          FEXCore::CPU::WasmGuestAddressSpace* AddressSpace = nullptr,
                                          bool* SawDirtyPages = nullptr) noexcept {
  if (Length == 0 || Mapping.BusError) {
    return 0;
  }
  if (!Mapping.SharedFileChunk || !Mapping.BackingBase) {
    return ErrorResult(EIO);
  }

  const auto& Chunk = Mapping.SharedFileChunk;
  if (!Chunk->HasDirtyPages()) {
    return 0;
  }
  if (SawDirtyPages != nullptr) {
    *SawDirtyPages = true;
  }

  std::shared_ptr<const FEXCore::CPU::WasmGuestFileSource> FlushSource;
  int CachedStatFD = -1;
  std::uint64_t CachedFileSize = 0;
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

    const int WriteFD = WriteSource->GetFileDescriptor();
    if (WriteFD != CachedStatFD) {
      struct stat FileStatus {};
      errno = 0;
      if (::fstat(WriteFD, &FileStatus) != 0) {
        return HostErrorResult();
      }
      if (FileStatus.st_size < 0) {
        return ErrorResult(EIO);
      }
      CachedStatFD = WriteFD;
      CachedFileSize = static_cast<std::uint64_t>(FileStatus.st_size);
    }
    const std::uint64_t FileSize = CachedFileSize;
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
          const bool WasDirty = Chunk->HasDirtyPages();
          Chunk->CompleteDirtyWriteback(PageFileOffset, Snapshot, RunBegin + Written, static_cast<std::uint64_t>(Result));
          if (WasDirty && !Chunk->HasDirtyPages() && AddressSpace != nullptr) {
            AddressSpace->DecrementDirtySharedFileChunkCountLocked(MemoryGuard);
          } else if (!WasDirty && Chunk->HasDirtyPages() && AddressSpace != nullptr) {
            AddressSpace->ResetDirtySharedFileChunkCountLocked(MemoryGuard);
          }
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

std::uint64_t FEX::HLE::WafexWriteBackSharedFileRange(
  const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Mappings, std::uint64_t Device, std::uint64_t Inode,
  std::uint64_t FileOffset, std::uint64_t Length, bool Durable, bool IncludeWritableAuxiliary) noexcept {
  if (Length == 0 || Length > std::numeric_limits<std::uint64_t>::max() - FileOffset) {
    return Length == 0 ? 0 : ErrorResult(EOVERFLOW);
  }
  const std::uint64_t End = FileOffset + Length;
  for (const auto& Mapping : Mappings) {
    const bool HasWritableAuxiliary = IncludeWritableAuxiliary && Mapping.AuxiliaryReadBacking &&
                                       Mapping.AuxiliaryReadBacking->IsWritable();
    if (!Mapping.Shared || Mapping.BusError || !Mapping.FileSource || (!Mapping.SharedFileChunk && !HasWritableAuxiliary) ||
        Mapping.FileSource->GetDevice() != Device || Mapping.FileSource->GetInode() != Inode ||
        Mapping.Length > std::numeric_limits<std::uint64_t>::max() - Mapping.FileOffset) {
      continue;
    }
    const std::uint64_t MappingEnd = Mapping.FileOffset + Mapping.Length;
    const std::uint64_t Begin = std::max(FileOffset, Mapping.FileOffset);
    const std::uint64_t RangeEnd = std::min(End, MappingEnd);
    if (Begin >= RangeEnd) {
      continue;
    }
    if (Mapping.SharedFileChunk) {
      if (Begin - Mapping.FileOffset > std::numeric_limits<std::uint64_t>::max() - Mapping.Base) {
        continue;
      }
      const std::uint64_t GuestStart = Mapping.Base + (Begin - Mapping.FileOffset);
      const std::uint64_t Result = WriteBackSharedMappingRange(Mapping, GuestStart, Begin, RangeEnd - Begin, Durable);
      if (Result != 0) {
        return Result;
      }
    }
    if (HasWritableAuxiliary) {
      // Each typed lease represents one 4 KiB page. Flush that whole lease;
      // the broker performs fdatasync before replying.
      const int FlushResult = Mapping.AuxiliaryReadBacking->Flush();
      if (FlushResult != 0) {
        if (FlushResult < 0) {
          return static_cast<std::uint64_t>(static_cast<std::int64_t>(FlushResult));
        }
        return ErrorResult(EIO);
      }
    }
  }
  return 0;
}

namespace {
std::uint64_t SyncMappedFile(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, const FileSyncRequest& Request) {
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  auto* Handler = FEX::HLE::_SyscallHandler;
  if (Frame == nullptr || Frame->Thread == nullptr || Frame->WasmAddressSpace == nullptr || Handler == nullptr) {
    return Request.Call(FD);
  }

  auto& AddressSpace = *Frame->WasmAddressSpace;
  bool PermissionsEnabled;
  {
    FEXCore::CPU::WasmGuestMemoryGuard Guard;
    PermissionsEnabled = AddressSpace.PermissionsEnabledLocked(Guard);
  }
  if (!PermissionsEnabled) {
    return Request.Call(FD);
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
    return Request.Call(FD);
  }
  const ScopedSyncFD Pin {StableFD};

  errno = 0;
  const int Flags = ::fcntl(StableFD, F_GETFL);
  if (Flags < 0) {
    return HostErrorResult();
  }
  if ((Flags & O_PATH) != 0) {
    return Request.Call(StableFD);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  auto MappingLock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Frame->Thread);
  struct stat Status {};
  errno = 0;
  if (::fstat(StableFD, &Status) != 0) {
    return HostErrorResult();
  }
  if (!S_ISREG(Status.st_mode) || Status.st_size <= 0) {
    return Request.Call(StableFD);
  }

  const auto FileSize = static_cast<std::uint64_t>(Status.st_size);
  const auto* Auxiliary = FEX::HLE::WasmAuxiliaryFileMappingScope::Current();
  const bool IsWholeFileSync = Request.Number == SYS_fsync || Request.Number == SYS_fdatasync;
  const bool FlushManagedFileThroughBroker =
    IsWholeFileSync && Auxiliary != nullptr && Auxiliary->Writable && Auxiliary->Client != nullptr &&
    Auxiliary->ManagedFileIdentity.has_value() &&
    Auxiliary->ManagedFileIdentity->first == static_cast<std::uint64_t>(Status.st_dev) &&
    Auxiliary->ManagedFileIdentity->second == static_cast<std::uint64_t>(Status.st_ino);
  const auto Offset = static_cast<std::uint64_t>(Request.Offset);
  const auto Length = static_cast<std::uint64_t>(Request.Length);
  const std::uint64_t Begin = Offset & ~GuestPageMask;
  // sync_file_range uses the pages intersecting its byte range. Clip the
  // staging to EOF even when the last intersecting page extends past it.
  const std::uint64_t End = Length == 0 ? FileSize : std::min(FileSize, (Offset + Length + GuestPageMask) & ~GuestPageMask);
  if (Begin >= End) {
    return Request.Call(StableFD);
  }

  if ((Request.Flags & SYNC_FILE_RANGE_WAIT_BEFORE) != 0) {
    // Let a prior writeback error stop the request before we stage new data.
    // The final kernel call still receives the original flag combination.
    auto Wait = Request;
    Wait.Flags = SYNC_FILE_RANGE_WAIT_BEFORE;
    if (const auto WaitResult = Wait.Call(StableFD); WaitResult != 0) {
      return WaitResult;
    }
  }

  if (!FlushManagedFileThroughBroker) {
    bool HasSharedFileMapping = false;
    {
      FEXCore::CPU::WasmGuestMemoryGuard Guard;
      HasSharedFileMapping = AddressSpace.HasSharedFileMappingForInodeLocked(
        static_cast<std::uint64_t>(Status.st_dev), static_cast<std::uint64_t>(Status.st_ino), Guard);
    }
    if (!HasSharedFileMapping) {
      return Request.Call(StableFD);
    }
  }

  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings;
  const int CaptureResult = AddressSpace.CaptureSharedFileMappings(Mappings);
  if (CaptureResult != 0) {
    return ErrorResult(CaptureResult == -ENOMEM ? ENOMEM : EIO);
  }
  const auto WritebackResult = FEX::HLE::WafexWriteBackSharedFileRange(
    Mappings, static_cast<std::uint64_t>(Status.st_dev), static_cast<std::uint64_t>(Status.st_ino), Begin, End - Begin, false,
    !FlushManagedFileThroughBroker);
  if (WritebackResult != 0) {
    return WritebackResult;
  }
  if (FlushManagedFileThroughBroker) {
    const int FlushResult = Auxiliary->Client->FlushFile(StableFD);
    if (FlushResult != 0) {
      if (FlushResult < 0) {
        return static_cast<std::uint64_t>(static_cast<std::int64_t>(FlushResult));
      }
      return ErrorResult(EIO);
    }
  }
  return Request.Call(StableFD);
}
} // namespace

std::uint64_t WafexGuestSyncFile(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, bool DataOnly) {
  return SyncMappedFile(Frame, FD, {DataOnly ? SYS_fdatasync : SYS_fsync});
}

std::uint64_t WafexGuestSyncFileRange(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::int64_t Offset,
                                        std::int64_t Length, std::uint32_t Flags) {
  const FileSyncRequest Request {SYS_sync_file_range, Offset, Length, Flags};
  if ((Flags & SYNC_FILE_RANGE_WRITE) == 0 || (Flags & ~ValidSyncRangeFlags) != 0 || Offset < 0 || Length < 0 ||
      Length > std::numeric_limits<std::int64_t>::max() - Offset) {
    // The raw path preserves the kernel's FD-before-argument error ordering.
    return Request.Call(FD);
  }
  return SyncMappedFile(Frame, FD, Request);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestMsync64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, std::uint64_t Length, std::uint32_t Flags) {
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
      if (Mapping.AuxiliaryReadBacking && Mapping.AuxiliaryReadBacking->IsWritable()) {
        // Writable broker leases have their own durable flush operation. The
        // captured mapping copy retains the lease, and this socket operation
        // runs outside WasmGuestMemoryGuard.
        const int FlushResult = Mapping.AuxiliaryReadBacking->Flush();
        if (FlushResult != 0) {
          if (FlushResult < 0) {
            return static_cast<std::uint64_t>(static_cast<std::int64_t>(FlushResult));
          }
          return ErrorResult(EIO);
        }
      } else if (Mapping.SharedFileChunk) {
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

void WafexSyncSharedMappingsForIpcSend(FEXCore::Core::CpuStateFrame* Frame) noexcept {
  const int SavedErrno = errno;
  struct ErrnoRestoreGuard {
    int Saved;
    ~ErrnoRestoreGuard() noexcept {
      errno = Saved;
    }
  } RestoreErrno {SavedErrno};
  auto* Handler = FEX::HLE::_SyscallHandler;
  if (Frame == nullptr || Frame->Thread == nullptr || Frame->WasmAddressSpace == nullptr || Handler == nullptr) {
    return;
  }

  auto& AddressSpace = *Frame->WasmAddressSpace;
  if (!AddressSpace.PermissionsEnabledFast() || !AddressSpace.HasSharedFileMappingsFast()) {
    return;
  }
  if (!AddressSpace.HasDirtySharedFileChunksFast() && !AddressSpace.HasWritableAuxiliaryBackingsFast()) {
    return;
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  auto MappingLock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Frame->Thread);
  const auto Mappings = AddressSpace.AcquireSharedFileMappings();
  if (!Mappings) {
    return;
  }

  bool SawDirtyChunk = false;
  for (const auto& Mapping : *Mappings) {
    if (!Mapping.Shared || Mapping.BusError || !Mapping.FileSource ||
        (Mapping.Protection & FEXCore::CPU::WasmGuestAddressSpace::Write) == 0) {
      continue;
    }
    if (Mapping.SharedFileChunk) {
      (void)WriteBackSharedMappingRange(Mapping, Mapping.Base, Mapping.FileOffset, Mapping.Length, false, &AddressSpace, &SawDirtyChunk);
    }
    if (Mapping.AuxiliaryReadBacking && Mapping.AuxiliaryReadBacking->IsWritable()) {
      (void)Mapping.AuxiliaryReadBacking->Flush();
    }
  }
  if (!SawDirtyChunk && AddressSpace.HasDirtySharedFileChunksFast()) {
    FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
    AddressSpace.ResetDirtySharedFileChunkCountLocked(MemoryGuard);
  }
}

void RefreshSharedFileMappings(FEXCore::Core::CpuStateFrame* Frame, bool SmallOrUnlinkedOnly) noexcept {
  const int SavedErrno = errno;
  struct ErrnoRestoreGuard {
    int Saved;
    ~ErrnoRestoreGuard() noexcept {
      errno = Saved;
    }
  } RestoreErrno {SavedErrno};
  auto* Handler = FEX::HLE::_SyscallHandler;
  if (Frame == nullptr || Frame->Thread == nullptr || Frame->WasmAddressSpace == nullptr || Handler == nullptr) {
    return;
  }

  auto& AddressSpace = *Frame->WasmAddressSpace;
  if (!AddressSpace.PermissionsEnabledFast() || !AddressSpace.HasSharedFileMappingsFast()) {
    return;
  }

  const std::uint64_t CurrentVfsSeq = ReadKernelVfsWriteSeq();
  const std::uint64_t CurrentIdentity = AddressSpace.GetIdentity();
  std::uint64_t CurrentSnapSeq = AddressSpace.GetSnapshotSeq();
  if (LastCompletedRefresh.Matches(CurrentIdentity, CurrentSnapSeq, CurrentVfsSeq, SmallOrUnlinkedOnly)) {
    return;
  }
  auto IsAlreadyRefreshed = [&](std::uint64_t VfsSeq) noexcept -> bool {
    if (VfsSeq == 0 ||
        LastRefreshedMapIdentity.load(std::memory_order_acquire) != CurrentIdentity ||
        LastRefreshedSnapshotSeq.load(std::memory_order_acquire) != CurrentSnapSeq) {
      return false;
    }
    if (LastRefreshedVfsWriteSeq.load(std::memory_order_acquire) == VfsSeq) {
      return true;
    }
    return SmallOrUnlinkedOnly && LastSmallRefreshedVfsWriteSeq.load(std::memory_order_acquire) == VfsSeq;
  };
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  // Serialize nonzero-sequence checks and publication together. Reading the
  // map/snapshot/sequence atomics before this lock can observe a mixed tuple
  // while another address space or refresh scope is publishing.
  std::uint64_t EffectiveVfsSeq = CurrentVfsSeq;
  // Keep the list alive through publication and drop it after the dedup lock.
  std::shared_ptr<const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>> SharedFiles;
  std::unique_lock<std::mutex> RefreshDedupLock;
  if (CurrentVfsSeq != 0) {
    RefreshDedupLock = std::unique_lock<std::mutex>(SharedRefreshDedupMutex);
    EffectiveVfsSeq = ReadKernelVfsWriteSeq();
    CurrentSnapSeq = AddressSpace.GetSnapshotSeq();
    if (IsAlreadyRefreshed(EffectiveVfsSeq)) {
      const bool FullRefreshCompleted =
        LastRefreshedVfsWriteSeq.load(std::memory_order_relaxed) == EffectiveVfsSeq;
      LastCompletedRefresh.Record(CurrentIdentity, CurrentSnapSeq, EffectiveVfsSeq, FullRefreshCompleted);
      return;
    }
  }
  SharedFiles = AddressSpace.AcquireSharedFileMappings();
  if (!SharedFiles) {
    return;
  }
  const auto& Mappings = *SharedFiles;
  if (AddressSpace.GetSnapshotSeq() != CurrentSnapSeq) {
    return;
  }

  thread_local std::vector<std::byte> ReadBuffer;
  thread_local std::vector<std::shared_ptr<FEXCore::CPU::WasmGuestSharedFileChunk>> FileChunks;
  thread_local std::vector<std::size_t> Observed;
  Observed.clear();
  bool RefreshIncomplete = false;

  // Anonymous mmap/mprotect and unrelated file mappings also advance the
  // address-space snapshot. Reconcile the two sorted lists once on a change.
  // The zero-sequence fallback holds no dedup lock and uses no shared cache.
  const bool SameSpace = EffectiveVfsSeq != 0 && LastRefreshedMapIdentity.load(std::memory_order_relaxed) == CurrentIdentity;
  const bool SameSnapshot = SameSpace && LastRefreshedSnapshotSeq.load(std::memory_order_relaxed) == CurrentSnapSeq &&
                            CompletedMappings.size() == Mappings.size();
  std::vector<SharedMappingObservation> Rebased;
  if (EffectiveVfsSeq != 0 && !SameSnapshot) {
    Rebased.reserve(Mappings.size());
    std::size_t Old = 0;
    for (const auto& Map : Mappings) {
      auto& Next = Rebased.emplace_back(Map);
      if (!SameSpace) {
        continue;
      }
      while (Old < CompletedMappings.size() && CompletedMappings[Old].Base < Map.Base) {
        ++Old;
      }
      if (Old < CompletedMappings.size() && CompletedMappings[Old].Matches(Map)) {
        Next.LastVfsSeq = CompletedMappings[Old].LastVfsSeq;
        Next.LastSmallVfsSeq = CompletedMappings[Old].LastSmallVfsSeq;
      }
    }
  }
  auto& Entries = SameSnapshot ? CompletedMappings : Rebased;
  SharedMappingStatKey LastQuery {};
  std::uint64_t LastQuerySeq {};
  std::int64_t LastSpan {};
  const FEXCore::CPU::WasmGuestFileSource* LinkedExecutable = nullptr;
  constexpr std::uint64_t SmallShmRefreshThreshold = 65536;
  constexpr std::size_t LargeReadBufferBytes = 512 * 1024;
  bool AllowBatch = !SmallOrUnlinkedOnly && EffectiveVfsSeq != 0;
  for (std::size_t Index = 0; Index < Mappings.size(); ++Index) {
    const auto& Mapping = Mappings[Index];
    const bool IsExecutable = (Mapping.Protection & FEXCore::CPU::WasmGuestAddressSpace::Execute) != 0;
    if (!Mapping.Shared || Mapping.BusError || !Mapping.FileSource || !Mapping.SharedFileChunk ||
        (IsExecutable && Mapping.Length > SmallShmRefreshThreshold) ||
        Mapping.Length == 0 || Mapping.Length > std::numeric_limits<std::uint64_t>::max() - Mapping.FileOffset) {
      continue;
    }
    const SharedMappingStatKey FileKey {
      Mapping.FileSource->GetDevice(),
      Mapping.FileSource->GetInode(),
    };
    bool HasDirtySpan = false;
    std::uint64_t DirtySpanStart = 0;
    std::uint64_t DirtySpanEnd = std::numeric_limits<std::uint64_t>::max();
    if (EffectiveVfsSeq != 0 && FileKey.Inode != 0) {
      const auto& Entry = Entries[Index];
      const std::uint64_t PrevInoSeq = SmallOrUnlinkedOnly ? Entry.LastSmallVfsSeq : Entry.LastVfsSeq;
      if (PrevInoSeq != 0 && PrevInoSeq <= EffectiveVfsSeq) {
        // Adjacent chunks often cover one file. Reuse the dirty query only
        // for the same starting sequence, never the previous range's result.
        if (LastQuery != FileKey || LastQuerySeq != PrevInoSeq) {
          LastQuery = FileKey;
          LastQuerySeq = PrevInoSeq;
          LastSpan = ReadKernelVfsInoDirty(FileKey.Inode, PrevInoSeq);
        }
        const std::int64_t Span = LastSpan;
        if (Span == 0) {
          Observed.push_back(Index);
          continue;
        }
        if (Span > 0) {
          const std::uint64_t RawSpan = static_cast<std::uint64_t>(Span);
          const std::uint64_t StartPage = RawSpan & 0xFFFFFFFFULL;
          const std::uint64_t PageCount = RawSpan >> 32;
          if (PageCount != 0) {
            DirtySpanStart = StartPage << 12;
            const std::uint64_t ByteCount = PageCount << 12;
            DirtySpanEnd = (DirtySpanStart <= std::numeric_limits<std::uint64_t>::max() - ByteCount)
                             ? (DirtySpanStart + ByteCount)
                             : std::numeric_limits<std::uint64_t>::max();
            HasDirtySpan = true;
          }
        }
      }
    }

    // A bounded kernel dirty span, like an unchanged result, can discharge
    // a previously verified range before any descriptor I/O. The offset sum
    // was checked above. Truncations and uncertain records require a full
    // check, as do all intersections (including a possible partial EOF page).
    if (HasDirtySpan && (DirtySpanEnd <= Mapping.FileOffset || Mapping.FileOffset + Mapping.Length <= DirtySpanStart)) {
      Observed.push_back(Index);
      continue;
    }

    // A split executable may have many chunks backed by one owned fd. Use
    // its link classification for this scan only. The captured mappings keep
    // the exact owner alive. Never skip data aliases or remember link counts
    // across IPC boundaries (unlink need not change the VFS data sequence).
    if (IsExecutable && Mapping.FileSource.get() == LinkedExecutable) {
      continue;
    }
    const int SourceFD = Mapping.FileSource->GetFileDescriptor();
    if (SourceFD < 0) {
      RefreshIncomplete = true;
      continue;
    }
    struct stat FileStatus {};
    if (::fstat(SourceFD, &FileStatus) != 0 || FileStatus.st_size <= 0) {
      RefreshIncomplete = true;
      continue;
    }
    if (IsExecutable && FileStatus.st_nlink != 0) {
      LinkedExecutable = Mapping.FileSource.get();
      continue;
    }
    const bool SmallOrUnlinked = Mapping.Length <= SmallShmRefreshThreshold || FileStatus.st_nlink == 0;
    if (SmallOrUnlinkedOnly && !SmallOrUnlinked) {
      continue;
    }
    const SharedMappingStatKey StatKey {
      static_cast<std::uint64_t>(FileStatus.st_dev),
      static_cast<std::uint64_t>(FileStatus.st_ino),
    };
    // FileSource captures this identity from its owned descriptor. If that
    // invariant is broken, its inode-only kernel dirty query cannot authorize
    // a skip and its shared chunks cannot be refreshed safely.
    if (StatKey != FileKey) {
      RefreshIncomplete = true;
      continue;
    }

    const std::uint64_t FileSize = static_cast<std::uint64_t>(FileStatus.st_size);
    if (Mapping.FileOffset >= FileSize) {
      RefreshIncomplete = true;
      continue;
    }

    const std::uint64_t MappingRangeEnd = std::min<std::uint64_t>(FileSize, Mapping.FileOffset + Mapping.Length);
    const std::uint64_t RangeStart = HasDirtySpan ? std::max<std::uint64_t>(Mapping.FileOffset, DirtySpanStart) : Mapping.FileOffset;
    const std::uint64_t RangeEnd = HasDirtySpan ? std::min<std::uint64_t>(MappingRangeEnd, DirtySpanEnd) : MappingRangeEnd;
    if (RangeStart >= RangeEnd) {
      // The kernel has proven that this mutation span does not touch this
      // mapping. Record only this refresh scope's captured watermark.
      Observed.push_back(Index);
      continue;
    }

    // A full refresh can span hundreds of host chunks of a single file.
    // Only join consecutive file offsets on the same owned descriptor with
    // the same dirty-query history. Guest backing addresses need not be adjacent.
    auto Last = Index;
    auto ReadEnd = RangeEnd;
    if (AllowBatch && !HasDirtySpan && !IsExecutable && ReadEnd == Mapping.FileOffset + Mapping.Length) {
      while (Last + 1 < Mappings.size() && ReadEnd - RangeStart < LargeReadBufferBytes) {
        const auto& Next = Mappings[Last + 1];
        if (!Next.Shared || Next.BusError || !Next.SharedFileChunk || Next.FileSource != Mapping.FileSource ||
            (Next.Protection & FEXCore::CPU::WasmGuestAddressSpace::Execute) != 0 ||
            Next.FileOffset != ReadEnd || !Next.Length || Next.Length > FileSize - ReadEnd ||
            Next.Length > LargeReadBufferBytes - (ReadEnd - RangeStart) ||
            Entries[Last + 1].LastVfsSeq != Entries[Index].LastVfsSeq) {
          break;
        }
        ReadEnd += Next.Length;
        ++Last;
      }
    }

    const auto Collect = [&](std::uint64_t End) {
      return AddressSpace.GetSharedFileBacking().CollectFileChunksInRange(
               FileKey.Device, FileKey.Inode, RangeStart, End, FileChunks) == 0 && !FileChunks.empty();
    };
    bool Collected = Collect(ReadEnd);
    if (Last != Index) {
      // A partially populated cache cannot certify the entire run.
      for (auto I = Index; Collected && I <= Last; ++I) {
        Collected = std::find(FileChunks.begin(), FileChunks.end(), Mappings[I].SharedFileChunk) != FileChunks.end();
      }
      if (!Collected) {
        AllowBatch = false;
        Last = Index;
        ReadEnd = RangeEnd;
        Collected = Collect(ReadEnd);
      }
    }
    if (!Collected) {
      RefreshIncomplete = true;
      continue;
    }

    const std::size_t DesiredBufferBytes =
      (ReadEnd - RangeStart) > 65536 ? LargeReadBufferBytes : std::size_t {65536};
    if (ReadBuffer.size() < DesiredBufferBytes) {
      ReadBuffer.resize(DesiredBufferBytes);
    }
    std::uint64_t Cursor = RangeStart;
    bool MappingReadComplete = true;
    while (Cursor < ReadEnd) {
      const std::size_t ChunkBytes = static_cast<std::size_t>(std::min<std::uint64_t>(ReadBuffer.size(), ReadEnd - Cursor));
      std::size_t TotalRead = 0;
      while (TotalRead < ChunkBytes) {
        if (Cursor + TotalRead > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
          break;
        }
        errno = 0;
        const ssize_t ReadResult = ::pread(
          SourceFD, ReadBuffer.data() + TotalRead, ChunkBytes - TotalRead, static_cast<off_t>(Cursor + TotalRead));
        if (ReadResult > 0) {
          TotalRead += static_cast<std::size_t>(ReadResult);
        } else if (ReadResult < 0 && errno == EINTR) {
          continue;
        } else {
          break;
        }
      }
      if (TotalRead < ChunkBytes && Last != Index) {
        // Nothing has been merged yet. Retry each mapping separately on
        // truncation or a short transfer, preserving the ordinary failure path.
        AllowBatch = false;
        Last = Index;
        ReadEnd = RangeEnd;
        continue;
      }
      for (auto I = Index; TotalRead && I <= Last; ++I) {
        const auto& Part = Mappings[I];
        const auto Offset = std::max(Cursor, Part.FileOffset);
        const auto Length = std::min(Cursor + TotalRead, Part.FileOffset + Part.Length) - Offset;
        const auto* Bytes = ReadBuffer.data() + (Offset - Cursor);
        bool Unchanged = false;
        if (Part.BackingBase) {
          const std::uint64_t BackingOffset = Offset - Part.FileOffset;
          if (*Part.BackingBase <= std::numeric_limits<std::uintptr_t>::max() - BackingOffset) {
            const auto* ExistingBytes =
              reinterpret_cast<const std::byte*>(static_cast<std::uintptr_t>(*Part.BackingBase + BackingOffset));
            FEXCore::CPU::WasmGuestMemoryReadGuard ReadGuard;
            Unchanged = FEX::HLE::Detail::SharedMappingBytesEqual(ExistingBytes, Bytes, Length);
          }
        }
        if (!Unchanged) {
          FEXCore::CPU::WasmGuestMemoryGuard Guard;
          AddressSpace.GetSharedFileBacking().MergeInitializedBytesPreservingDirty(
            FileChunks, Offset, std::span<const std::byte>(Bytes, Length));
        }
      }
      if (TotalRead < ChunkBytes) {
        MappingReadComplete = false;
        break;
      }
      Cursor += TotalRead;
    }
    if (!MappingReadComplete) {
      RefreshIncomplete = true;
      continue;
    }
    if (EffectiveVfsSeq != 0) {
      for (auto I = Index; I <= Last; ++I) {
        Observed.push_back(I);
      }
    }
    Index = Last;
  }
  if (AddressSpace.GetSnapshotSeq() != CurrentSnapSeq) {
    RefreshIncomplete = true;
  }
  FileChunks.clear();
  if (!RefreshIncomplete && EffectiveVfsSeq != 0) {
    for (const auto Index : Observed) {
      auto& Entry = Entries[Index];
      Entry.LastSmallVfsSeq = EffectiveVfsSeq;
      if (!SmallOrUnlinkedOnly) {
        Entry.LastVfsSeq = EffectiveVfsSeq;
      }
    }
    if (!SameSnapshot) {
      CompletedMappings.swap(Rebased);
    }
    const std::uint64_t PrevIdentity = LastRefreshedMapIdentity.load(std::memory_order_relaxed);
    const std::uint64_t PrevSnap = LastRefreshedSnapshotSeq.load(std::memory_order_relaxed);
    if (PrevIdentity != CurrentIdentity || PrevSnap != CurrentSnapSeq) {
      LastRefreshedVfsWriteSeq.store(0, std::memory_order_relaxed);
      LastSmallRefreshedVfsWriteSeq.store(0, std::memory_order_relaxed);
      LastRefreshedMapIdentity.store(CurrentIdentity, std::memory_order_release);
      LastRefreshedSnapshotSeq.store(CurrentSnapSeq, std::memory_order_release);
    }
    if (SmallOrUnlinkedOnly) {
      LastSmallRefreshedVfsWriteSeq.store(EffectiveVfsSeq, std::memory_order_release);
    } else {
      LastRefreshedVfsWriteSeq.store(EffectiveVfsSeq, std::memory_order_release);
      LastSmallRefreshedVfsWriteSeq.store(EffectiveVfsSeq, std::memory_order_release);
    }
    LastCompletedRefresh.Record(CurrentIdentity, CurrentSnapSeq, EffectiveVfsSeq, !SmallOrUnlinkedOnly);
  }
}

void WafexRefreshSharedMappingsAfterIpcRecv(FEXCore::Core::CpuStateFrame* Frame) noexcept {
  RefreshSharedFileMappings(Frame, false);
}

void WafexRefreshSmallSharedMappingsIfDueAt(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t MinIntervalNs,
                                             const struct timespec* MonotonicNow) noexcept {
  if (Frame == nullptr || Frame->WasmAddressSpace == nullptr) {
    return;
  }
  if (!Frame->WasmAddressSpace->HasSharedFileMappingsFast()) {
    return;
  }
  if (MinIntervalNs > 0) {
    static std::atomic<std::uint64_t> LastRefreshNs {0};
    timespec Now {};
    const timespec* NowPtr = MonotonicNow;
    if (NowPtr == nullptr) {
      if (::clock_gettime(CLOCK_MONOTONIC, &Now) == 0) {
        NowPtr = &Now;
      }
    }
    if (NowPtr != nullptr && NowPtr->tv_sec >= 0 && NowPtr->tv_nsec >= 0 &&
        static_cast<std::uint64_t>(NowPtr->tv_sec) <=
          (std::numeric_limits<std::uint64_t>::max() - static_cast<std::uint64_t>(NowPtr->tv_nsec)) / 1'000'000'000ULL) {
      const std::uint64_t NowNs =
        static_cast<std::uint64_t>(NowPtr->tv_sec) * 1'000'000'000ULL + static_cast<std::uint64_t>(NowPtr->tv_nsec);
      std::uint64_t PreviousNs = LastRefreshNs.load(std::memory_order_relaxed);
      if (NowNs >= PreviousNs && NowNs - PreviousNs < MinIntervalNs) {
        return;
      }
      if (!LastRefreshNs.compare_exchange_strong(PreviousNs, NowNs, std::memory_order_relaxed)) {
        return;
      }
    }
  }
  RefreshSharedFileMappings(Frame, true);
}

void WafexRefreshSmallSharedMappingsIfDue(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t MinIntervalNs) noexcept {
  WafexRefreshSmallSharedMappingsIfDueAt(Frame, MinIntervalNs, nullptr);
}
