// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestFileAllocation.h"

#include "Tools/LinuxEmulation/AuxiliaryFileMappingScope.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestFileMutation.h"
#include "Interface/Core/Runtime/HostSyscall.h"

#include "LinuxSyscalls/Syscalls.h"

#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <linux/falloc.h>
#include <linux/magic.h>
#include <limits>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/vfs.h>
#include <unistd.h>

namespace FEX::HLE {
namespace {
  constexpr std::uint64_t PunchHoleKeepSize = FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE;
  constexpr std::uint64_t ZeroRangeKeepSize = FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE;
  constexpr std::uint64_t CollapseRange = FALLOC_FL_COLLAPSE_RANGE;
  constexpr std::uint64_t InsertRange = FALLOC_FL_INSERT_RANGE;

  std::uint64_t ErrorResult(int Error) noexcept {
    return static_cast<std::uint64_t>(-Error);
  }

  std::uint64_t HostErrorResult() noexcept {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }

  class ScopedHostFD final {
  public:
    explicit ScopedHostFD(int FD) noexcept
      : FD {FD} {}

    ~ScopedHostFD() noexcept {
      const int SavedErrno = errno;
      if (FD >= 0) {
        (void)::close(FD);
      }
      errno = SavedErrno;
    }

    ScopedHostFD(const ScopedHostFD&) = delete;
    ScopedHostFD& operator=(const ScopedHostFD&) = delete;

    [[nodiscard]] int Get() const noexcept {
      return FD;
    }

  private:
    int FD;
  };

  std::uint64_t CallHostFallocate(int FD, int Mode, std::int64_t Offset, std::int64_t Length) noexcept {
    static_assert(sizeof(off_t) == sizeof(std::int64_t));
    errno = 0;
    const long Result = Wafex::HostSyscall(SYS_fallocate, static_cast<long>(FD), static_cast<long>(Mode),
                                            static_cast<off_t>(Offset), static_cast<off_t>(Length));
    if (Result < 0) {
      return HostErrorResult();
    }
    return static_cast<std::uint64_t>(Result);
  }

  int DuplicateHostFD(int FD, int& DuplicatedFD) noexcept {
    DuplicatedFD = -1;
    for (;;) {
      errno = 0;
      const int Result = ::fcntl(FD, F_DUPFD_CLOEXEC, 0);
      if (Result >= 0) {
        DuplicatedFD = Result;
        return 0;
      }
      if (errno == EINTR) {
        continue;
      }
      const int Error = errno;
      return -(Error != 0 ? Error : EIO);
    }
  }

  bool RoundUp(std::uint64_t Value, std::uint64_t Alignment, std::uint64_t& Result) noexcept {
    if (Alignment == 0 || Value > std::numeric_limits<std::uint64_t>::max() - (Alignment - 1)) {
      return false;
    }
    Result = ((Value + Alignment - 1) / Alignment) * Alignment;
    return true;
  }

  int PunchCacheUpdateEnd(std::uint64_t FileSize, const struct statfs& FilesystemStatus, std::uint64_t Offset,
                          std::uint64_t RequestedEnd, std::uint64_t& UpdateEnd) noexcept {
    UpdateEnd = RequestedEnd;
    if (static_cast<unsigned long>(FilesystemStatus.f_type) == static_cast<unsigned long>(EXT4_SUPER_MAGIC)) {
      // ext4_punch_hole() is a no-op when the request starts at or beyond
      // i_size, and rounds an EOF-crossing request to the containing
      // filesystem block.
      if (Offset >= FileSize) {
        UpdateEnd = Offset;
        return 0;
      }
      if (RequestedEnd < FileSize) {
        return 0;
      }
      if (FilesystemStatus.f_bsize <= 0) {
        return -EIO;
      }
      // ext4 clamps an EOF-crossing punch to round_up(i_size, s_blocksize).
      // Keep the filesystem block size distinct from the guest's 4 KiB page.
      if (!RoundUp(FileSize, static_cast<std::uint64_t>(FilesystemStatus.f_bsize), UpdateEnd)) {
        return -EOVERFLOW;
      }
      return 0;
    }

    const auto FilesystemType = static_cast<unsigned long>(FilesystemStatus.f_type);
    if (FilesystemType == static_cast<unsigned long>(TMPFS_MAGIC)) {
      // shmem passes the exact inclusive byte range to shmem_truncate_range(),
      // which zeroes only the requested part of a partial folio. Unlike ext4,
      // it can also punch cached bytes at or beyond i_size.
      return 0;
    }

    // Other filesystems retain the request byte range unless their EOF
    // behavior is separately verified. Do not assume an unknown filesystem
    // behaves like ext4 or widen its cache update.
    return 0;
  }

  struct FallocateOperationContext {
    int Mode;
    std::int64_t Offset;
    std::int64_t Length;
    bool BorrowOriginalFD;
  };

  std::uint64_t RunFallocateOperation(int StableFD, void* Opaque) noexcept {
    const auto* Context = static_cast<const FallocateOperationContext*>(Opaque);
    if (Context->BorrowOriginalFD && !WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(StableFD)) {
      return ErrorResult(ESTALE);
    }
    return CallHostFallocate(StableFD, Context->Mode, Context->Offset, Context->Length);
  }

  int ResolveFallocateCacheRange(int StableFD, std::uint64_t CurrentFileSize, void* Opaque, std::uint64_t& ZeroBegin,
                                 std::uint64_t& ZeroEnd) noexcept {
    const auto* Context = static_cast<const FallocateOperationContext*>(Opaque);
    if (static_cast<std::uint32_t>(Context->Mode) != PunchHoleKeepSize) {
      return 0;
    }

    struct statfs FilesystemStatus {};
    errno = 0;
    if (::fstatfs(StableFD, &FilesystemStatus) != 0) {
      const int Error = errno;
      return -(Error != 0 ? Error : EIO);
    }
    const std::uint64_t RequestBegin = static_cast<std::uint64_t>(Context->Offset);
    const std::uint64_t RequestEnd = RequestBegin + static_cast<std::uint64_t>(Context->Length);
    ZeroBegin = RequestBegin;
    return PunchCacheUpdateEnd(CurrentFileSize, FilesystemStatus, RequestBegin, RequestEnd, ZeroEnd);
  }
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFallocate64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::int32_t Mode, std::int64_t Offset, std::int64_t Length) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope ExecutionScope {Frame};

  const bool IsAllocation = Mode == 0;
  const bool IsPunchHole = static_cast<std::uint32_t>(Mode) == PunchHoleKeepSize;
  const bool IsZeroRange = static_cast<std::uint32_t>(Mode) == FALLOC_FL_ZERO_RANGE;
  const bool IsZeroRangeKeepSize = static_cast<std::uint32_t>(Mode) == ZeroRangeKeepSize;
  const bool IsCollapseRange = static_cast<std::uint32_t>(Mode) == CollapseRange;
  const bool IsInsertRange = static_cast<std::uint32_t>(Mode) == InsertRange;
  const bool IsCacheSynchronizedMode = IsAllocation || IsPunchHole || IsZeroRange || IsZeroRangeKeepSize || IsCollapseRange ||
                                      IsInsertRange;

  // Other fallocate modes keep their host behavior. Their effects on already
  // populated shared aliases are not synchronized by this helper.
  if (!IsCacheSynchronizedMode || Offset < 0 || Length <= 0 || Offset > std::numeric_limits<std::int64_t>::max() - Length) {
    return CallHostFallocate(FD, Mode, Offset, Length);
  }

  auto* Handler = FEX::HLE::_SyscallHandler;
  auto* AddressSpace = Frame->WasmAddressSpace;
  if (Handler == nullptr || Frame->Thread == nullptr || AddressSpace == nullptr) {
    return CallHostFallocate(FD, Mode, Offset, Length);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }

  const bool BorrowOriginalFD = (IsAllocation || IsCollapseRange || IsInsertRange) &&
                                WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(FD);
  int DuplicateFD {-1};
  int StableDescriptor = FD;
  if (!BorrowOriginalFD) {
    const int DuplicateResult = DuplicateHostFD(FD, DuplicateFD);
    if (DuplicateResult != 0) {
      return ErrorResult(-DuplicateResult);
    }
    StableDescriptor = DuplicateFD;
  }
  ScopedHostFD StableFD {DuplicateFD};

  struct stat FileStatus {};
  errno = 0;
  if (::fstat(StableDescriptor, &FileStatus) != 0) {
    if (BorrowOriginalFD) {
      return ErrorResult(ESTALE);
    }
    return HostErrorResult();
  }
  if (BorrowOriginalFD && !WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(FD)) {
    return ErrorResult(ESTALE);
  }
  if (!S_ISREG(FileStatus.st_mode)) {
    if (BorrowOriginalFD) {
      return ErrorResult(ESTALE);
    }
    return CallHostFallocate(StableDescriptor, Mode, Offset, Length);
  }

  if (IsZeroRange || IsZeroRangeKeepSize) {
    struct statfs FilesystemStatus {};
    errno = 0;
    if (::fstatfs(StableDescriptor, &FilesystemStatus) == 0) {
      const auto FilesystemType = static_cast<unsigned long>(FilesystemStatus.f_type);
      // The pinned shmem implementation accepts only KEEP_SIZE and
      // PUNCH_HOLE. The NOMMU ramfs file operations have no fallocate method.
      // Let the host return their native error without cache-preparation
      // failures changing that result.
      if (FilesystemType == static_cast<unsigned long>(TMPFS_MAGIC) ||
          FilesystemType == static_cast<unsigned long>(RAMFS_MAGIC)) {
        return CallHostFallocate(StableDescriptor, Mode, Offset, Length);
      }
    }
  }

  const std::uint64_t RequestedBegin = static_cast<std::uint64_t>(Offset);
  const std::uint64_t RequestedEnd = RequestedBegin + static_cast<std::uint64_t>(Length);
  FallocateOperationContext OperationContext {Mode, Offset, Length, BorrowOriginalFD};
  if (IsCollapseRange || IsInsertRange) {
    return WafexShiftFileRangeStable(Frame, Handler, StableDescriptor, RequestedBegin,
                                       static_cast<std::uint64_t>(Length), IsCollapseRange, BorrowOriginalFD,
                                       RunFallocateOperation, &OperationContext);
  }
  if (IsAllocation) {
    // Plain allocation can expose pages past the current EOF. Existing
    // bytes in the requested range, including dirty aliases, stay intact.
    return WafexMutateStableFile(Frame, Handler, StableDescriptor, RequestedEnd, GuestFileSizePolicy::GrowAtLeast,
                                   0, 0, RunFallocateOperation, &OperationContext);
  }
  if (IsZeroRange) {
    return WafexMutateStableFile(Frame, Handler, StableDescriptor, RequestedEnd, GuestFileSizePolicy::GrowAtLeast,
                                   RequestedBegin, RequestedEnd, RunFallocateOperation, &OperationContext);
  }
  if (IsPunchHole) {
    return WafexMutateStableFile(Frame, Handler, StableDescriptor, 0, GuestFileSizePolicy::PreserveCurrent, RequestedBegin,
                                   RequestedEnd, RunFallocateOperation, &OperationContext, ResolveFallocateCacheRange);
  }
  return WafexMutateStableFile(Frame, Handler, StableDescriptor, 0, GuestFileSizePolicy::PreserveCurrent, RequestedBegin,
                                 RequestedEnd, RunFallocateOperation, &OperationContext);
}
} // namespace FEX::HLE
