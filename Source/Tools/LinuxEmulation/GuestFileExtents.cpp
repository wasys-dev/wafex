// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestFileExtents.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include "Tools/LinuxEmulation/SyscallSoundnessValidation.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <limits>
#include <memory>
#include <new>
#include <sys/ioctl.h>

namespace {
struct FiemapHeaderWire {
  __u64 Start;
  __u64 Length;
  __u32 Flags;
  __u32 MappedExtents;
  __u32 ExtentCount;
  __u32 Reserved;
};

static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(unsigned long) == sizeof(std::uint64_t));
static_assert(std::endian::native == std::endian::little);

static_assert(sizeof(FiemapHeaderWire) == 32);
static_assert(offsetof(FiemapHeaderWire, Start) == 0);
static_assert(offsetof(FiemapHeaderWire, Length) == 8);
static_assert(offsetof(FiemapHeaderWire, Flags) == 16);
static_assert(offsetof(FiemapHeaderWire, MappedExtents) == 20);
static_assert(offsetof(FiemapHeaderWire, ExtentCount) == 24);
static_assert(offsetof(FiemapHeaderWire, Reserved) == 28);
static_assert(sizeof(struct fiemap) == sizeof(FiemapHeaderWire));
static_assert(offsetof(struct fiemap, fm_extents) == sizeof(FiemapHeaderWire));

static_assert(sizeof(struct fiemap_extent) == 56);
static_assert(offsetof(struct fiemap_extent, fe_logical) == 0);
static_assert(offsetof(struct fiemap_extent, fe_physical) == 8);
static_assert(offsetof(struct fiemap_extent, fe_length) == 16);
static_assert(offsetof(struct fiemap_extent, fe_reserved64) == 24);
static_assert(offsetof(struct fiemap_extent, fe_flags) == 40);
static_assert(offsetof(struct fiemap_extent, fe_reserved) == 44);
static_assert(FS_IOC_FIEMAP == 0xC020660B);
static_assert(FIBMAP == 0x00000001);
static_assert(FIGETBSZ == 0x00000002);

constexpr std::size_t FiemapHeaderSize = sizeof(FiemapHeaderWire);
constexpr std::size_t FiemapExtentSize = sizeof(struct fiemap_extent);
constexpr std::size_t StackFiemapBufferSize = 1024;
constexpr std::uint32_t MaxFiemapExtents = std::numeric_limits<std::uint32_t>::max() / FiemapExtentSize;
constexpr std::uint32_t OutputMarker = std::numeric_limits<std::uint32_t>::max();

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t HostIoctlError() noexcept {
  const int Error = errno;
  return ErrorResult(Error != 0 ? Error : EIO);
}

bool IsValidGuestRange(std::uint64_t Address, std::size_t Size) noexcept {
  return Size == 0 || (Address != 0 && Address <= UINTPTR_MAX - Size);
}

bool CopyFromGuest(void* HostBuffer, std::uint64_t GuestAddress, std::size_t Size) noexcept {
  return IsValidGuestRange(GuestAddress, Size) &&
         Wasm64CopyFromUser(HostBuffer, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), Size) == 0;
}

bool CopyToGuest(std::uint64_t GuestAddress, const void* HostBuffer, std::size_t Size) noexcept {
  return IsValidGuestRange(GuestAddress, Size) &&
         Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), HostBuffer, Size) == 0;
}

std::uint64_t RunFileIoctl(std::uint32_t FD, std::uint32_t Command, const void* Buffer) noexcept {
  errno = 0;
  const int Result = ::ioctl(static_cast<int>(FD), static_cast<unsigned long>(Command), Buffer);
  return Result == -1 ? HostIoctlError() : static_cast<std::uint64_t>(Result);
}

std::uint64_t GuestFiemap(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD, std::uint32_t Command, std::uint64_t GuestArgument) noexcept {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  FiemapHeaderWire InputHeader {};
  if (!CopyFromGuest(&InputHeader, GuestArgument, sizeof(InputHeader))) {
    // ioctl first checks fd/security and whether the inode implements fiemap;
    // preserve those errors before the header's copy_from_user fault.
    return RunFileIoctl(FD, Command, reinterpret_cast<const void*>(std::numeric_limits<std::uintptr_t>::max()));
  }

  const bool CountTooLarge = InputHeader.ExtentCount > MaxFiemapExtents;
  std::size_t BufferSize = FiemapHeaderSize;
  if (!CountTooLarge) {
    const std::size_t Count = InputHeader.ExtentCount;
    if (Count > (std::numeric_limits<std::size_t>::max() - FiemapHeaderSize) / FiemapExtentSize) {
      return ErrorResult(ENOMEM);
    }
    BufferSize += Count * FiemapExtentSize;
  }

  std::array<std::byte, StackFiemapBufferSize> StackBuffer {};
  std::unique_ptr<std::byte[]> HeapBuffer;
  std::byte* Buffer = nullptr;
  if (BufferSize <= StackBuffer.size()) {
    Buffer = StackBuffer.data();
  } else {
    HeapBuffer.reset(new (std::nothrow) std::byte[BufferSize]);
    if (!HeapBuffer) {
      // Do not run a second FIEMAP with different extent_count just to probe
      // errors: this query can synchronize data and filesystem implementations
      // may treat a count-only request differently.
      return ErrorResult(ENOMEM);
    }
    std::fill_n(HeapBuffer.get(), BufferSize, std::byte {});
    Buffer = HeapBuffer.get();
  }
  InputHeader.MappedExtents = OutputMarker;
  std::memcpy(Buffer, &InputHeader, sizeof(InputHeader));

  const std::uint64_t Result = RunFileIoctl(FD, Command, Buffer);
  FiemapHeaderWire OutputHeader {};
  std::memcpy(&OutputHeader, Buffer, sizeof(OutputHeader));

  // FD/security/i_op failures and ioctl_fiemap's oversized-count check return
  // before copyback. In those cases the guest header and extent array stay
  // untouched just as with the native ioctl.
  if (OutputHeader.MappedExtents == OutputMarker) {
    return Result;
  }

  bool CopyFailed {};
  bool InvalidMappedCount {};
  if (InputHeader.ExtentCount != 0) {
    if (!FEX::HLE::IsValidFiemapMappedCount(InputHeader.ExtentCount, OutputHeader.MappedExtents, MaxFiemapExtents)) {
      InvalidMappedCount = true;
    } else if (OutputHeader.MappedExtents != 0) {
      const std::size_t ExtentBytes = static_cast<std::size_t>(OutputHeader.MappedExtents) * FiemapExtentSize;
      if (GuestArgument > std::numeric_limits<std::uint64_t>::max() - FiemapHeaderSize ||
          !IsValidGuestRange(GuestArgument + FiemapHeaderSize, ExtentBytes)) {
        OutputHeader.MappedExtents = 0;
        CopyFailed = true;
      } else {
        const std::size_t Remaining = Wasm64CopyToUserPartial(
          reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument + FiemapHeaderSize)), Buffer + FiemapHeaderSize, ExtentBytes);
        if (Remaining != 0) {
          const std::size_t CopiedBytes = Remaining < ExtentBytes ? ExtentBytes - Remaining : 0;
          // Linux increments fm_mapped_extents only after an entire 56-byte
          // fiemap_extent has been copied. Preserve that count when the
          // guest faults in the middle of the next record.
          OutputHeader.MappedExtents = static_cast<std::uint32_t>(CopiedBytes / FiemapExtentSize);
          CopyFailed = true;
        }
      }
    }
  }

  // ioctl_fiemap copies the header even after a filesystem callback error.
  if (!CopyToGuest(GuestArgument, &OutputHeader, sizeof(OutputHeader))) {
    CopyFailed = true;
  }

  if (CopyFailed) {
    return ErrorResult(EFAULT);
  }
  if (InvalidMappedCount) {
    return ErrorResult(EIO);
  }
  return Result;
}

std::uint64_t GuestFileBlockInfo(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD, std::uint32_t Command,
                                 std::uint64_t GuestArgument) noexcept {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  if (Command == FIBMAP) {
    std::int32_t Block {};
    const bool InputFault = !CopyFromGuest(&Block, GuestArgument, sizeof(Block));
    const std::int32_t RequestedBlock = Block;
    const void* HostArgument = InputFault
                                 ? reinterpret_cast<const void*>(std::numeric_limits<std::uintptr_t>::max())
                                 : &Block;

    // FIBMAP checks ioctl security and CAP_SYS_RAWIO before reading the block
    // index. Passing a bad host pointer preserves those checks when the guest
    // input could not be copied.
    const std::uint64_t Result = RunFileIoctl(FD, Command, HostArgument);
    if (InputFault || Block < 0) {
      return Result;
    }

    // The kernel writes the mapped block on success, zero on bmap failure,
    // and zero with -ERANGE when the sector number does not fit in int. A
    // changed value identifies the bmap-error copyback even when ioctl fails.
    // For input block zero, also copy on errors that can only follow bmap;
    // the fd, LSM/capability, and unsupported-ioctl errors precede its write.
    const bool BeforeBmapError = Result == ErrorResult(EPERM) || Result == ErrorResult(EACCES) ||
                                 Result == ErrorResult(EBADF) || Result == ErrorResult(ENOTTY);
    const bool HasOutput = static_cast<std::int64_t>(Result) >= 0 || Result == ErrorResult(ERANGE) ||
                           Block != RequestedBlock || (RequestedBlock == 0 && !BeforeBmapError);
    if (HasOutput && !CopyToGuest(GuestArgument, &Block, sizeof(Block))) {
      return ErrorResult(EFAULT);
    }
    return Result;
  }

  if (Command == FIGETBSZ) {
    std::int32_t BlockSize {};
    // FIGETBSZ has no input. Let the kernel perform fd/security/filesystem
    // checks first, then copy the 32-bit output to guest memory.
    const std::uint64_t Result = RunFileIoctl(FD, Command, &BlockSize);
    if (static_cast<std::int64_t>(Result) < 0) {
      return Result;
    }
    if (!CopyToGuest(GuestArgument, &BlockSize, sizeof(BlockSize))) {
      return ErrorResult(EFAULT);
    }
    return Result;
  }

  return ErrorResult(ENOTTY);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFiemap64(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD, std::uint32_t Command, std::uint64_t GuestArgument) {
  return GuestFiemap(Frame, FD, Command, GuestArgument);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFileBlockInfo64(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD,
                            std::uint32_t Command, std::uint64_t GuestArgument) {
  return GuestFileBlockInfo(Frame, FD, Command, GuestArgument);
}
