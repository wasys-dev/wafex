// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestLegacyMount.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "LinuxSyscalls/FileManagement.h"
#include "LinuxSyscalls/WasmSyscallNumbers.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <linux/limits.h>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace FEX::HLE {
namespace {
constexpr std::size_t GuestPathCapacity = PATH_MAX;
constexpr std::size_t GuestMountDataCapacity = 4096;
static_assert(GuestPathCapacity == 4096);
static_assert(sizeof(std::uintptr_t) == sizeof(std::uint64_t));

using GuestPathBuffer = std::array<char, GuestPathCapacity>;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t HostErrorResult() noexcept {
  const int Error = errno;
  return ErrorResult(Error != 0 ? Error : EIO);
}

int CopyGuestPath(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress, GuestPathBuffer& Path) noexcept {
  return WafexCopyGuestPath(Frame, GuestAddress, Path.data(), Path.size());
}

int RewritePath(FileManager* Manager, const char* GuestPath, fextl::string& HostPath) noexcept {
  if (Manager == nullptr || GuestPath == nullptr) {
    return EFAULT;
  }
  try {
    // Preserve FileManager's special handling of "/": an empty result means
    // that its existing path policy wants the original string passed through.
    HostPath = Manager->GetEmulatedPath(GuestPath, false);
    return 0;
  } catch (const std::bad_alloc&) {
    return ENOMEM;
  } catch (const std::length_error&) {
    return ENOMEM;
  }
}

const char* RewrittenPath(const GuestPathBuffer& GuestPath, const fextl::string& HostPath) noexcept {
  return HostPath.empty() ? GuestPath.data() : HostPath.c_str();
}

int HostPageBufferSize(std::size_t& BufferSize) noexcept {
  errno = 0;
  static const long CachedPageSize = []() noexcept -> long {
    const long Value = ::sysconf(_SC_PAGESIZE);
    return Value > 0 ? Value : 0;
  }();
  const long PageSize = CachedPageSize > 0 ? CachedPageSize : ::sysconf(_SC_PAGESIZE);
  if (PageSize <= 0) {
    return errno != 0 ? errno : EIO;
  }

  const auto UnsignedPageSize = static_cast<std::uint64_t>(PageSize);
  if (UnsignedPageSize > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()) ||
      UnsignedPageSize > static_cast<std::uint64_t>(std::numeric_limits<std::ptrdiff_t>::max())) {
    return ENOMEM;
  }
  BufferSize = std::max(GuestMountDataCapacity, static_cast<std::size_t>(UnsignedPageSize));
  return 0;
}

int CopyGuestMountData(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestData, std::byte* HostBuffer,
                       std::size_t HostBufferSize) noexcept {
  if (Frame == nullptr || GuestData == 0 || HostBuffer == nullptr || HostBufferSize < GuestMountDataCapacity) {
    return EFAULT;
  }

  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
  std::size_t Copied {};
  for (; Copied < GuestMountDataCapacity; ++Copied) {
    if (Copied > std::numeric_limits<std::uint64_t>::max() - GuestData) {
      break;
    }
    const std::uint64_t GuestAddress = GuestData + Copied;
    if (GuestAddress > std::numeric_limits<std::uintptr_t>::max()) {
      break;
    }

    std::byte Value {};
    if (Wasm64CopyFromUser(&Value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), sizeof(Value)) != 0) {
      break;
    }
    HostBuffer[Copied] = Value;
  }

  // The kernel's copy_mount_options accepts a partially readable non-NULL
  // page after zero-filling the uncopied tail, but rejects a first-byte fault.
  return Copied == 0 ? EFAULT : 0;
}

std::uint64_t RawPivotRoot(const char* NewRoot, const char* PutOld) noexcept {
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_pivot_root, reinterpret_cast<long>(NewRoot), reinterpret_cast<long>(PutOld));
  return Result == -1 ? HostErrorResult() : static_cast<std::uint64_t>(Result);
}

const char* FaultingPathPointer() noexcept {
  return reinterpret_cast<const char*>(std::numeric_limits<std::uintptr_t>::max());
}

void FillTooLongPath(GuestPathBuffer& Path) noexcept {
  Path.fill('\1');
}

const char* PathPointerForError(int Error, const GuestPathBuffer& Path, GuestPathBuffer& TooLongPath) noexcept {
  if (Error == 0) {
    return Path.data();
  }
  if (Error == ENAMETOOLONG) {
    FillTooLongPath(TooLongPath);
    return TooLongPath.data();
  }
  return FaultingPathPointer();
}
} // namespace

std::uint64_t WafexMount(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, std::uint64_t GuestSource,
                           std::uint64_t GuestTarget, std::uint64_t GuestFilesystem, std::uint64_t Flags,
                           std::uint64_t GuestData) {
  if (Frame == nullptr || Manager == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};

  GuestPathBuffer FilesystemBuffer {};
  GuestPathBuffer SourceBuffer {};
  GuestPathBuffer TargetBuffer {};
  int CopyError {};

  // fs/namespace.c copies type, source, and data before resolving dir_name.
  const char* Filesystem = nullptr;
  if (GuestFilesystem != 0) {
    CopyError = CopyGuestPath(Frame, GuestFilesystem, FilesystemBuffer);
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }
    Filesystem = FilesystemBuffer.data();
  }

  const char* Source = nullptr;
  if (GuestSource != 0) {
    CopyError = CopyGuestPath(Frame, GuestSource, SourceBuffer);
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }
    Source = SourceBuffer.data();
  }

  std::unique_ptr<std::byte[]> MountData;
  std::size_t MountDataSize {};
  const void* HostData = nullptr;
  if (GuestData != 0) {
    // Linux consumes one host PAGE_SIZE buffer. The guest ABI exposes a
    // 4 KiB page, so only that prefix can come from guest memory; any larger
    // host-page tail is zero-filled. Mount data stays opaque and a filesystem
    // format that interprets bytes beyond the guest prefix is outside this
    // adapter's guarantees.
    const int PageSizeError = HostPageBufferSize(MountDataSize);
    if (PageSizeError != 0) {
      return ErrorResult(PageSizeError);
    }
    MountData.reset(new (std::nothrow) std::byte[MountDataSize]);
    if (!MountData) {
      return ErrorResult(ENOMEM);
    }
    std::fill_n(MountData.get(), MountDataSize, std::byte {});
    const int DataError = CopyGuestMountData(Frame, GuestData, MountData.get(), MountDataSize);
    if (DataError != 0) {
      return ErrorResult(DataError);
    }
    HostData = MountData.get();
  }

  CopyError = CopyGuestPath(Frame, GuestTarget, TargetBuffer);
  if (CopyError != 0) {
    return ErrorResult(CopyError);
  }

  fextl::string EmulatedSource;
  fextl::string EmulatedTarget;
  if (Source != nullptr) {
    const int RewriteError = RewritePath(Manager, Source, EmulatedSource);
    if (RewriteError != 0) {
      return ErrorResult(RewriteError);
    }
  }
  const int TargetRewriteError = RewritePath(Manager, TargetBuffer.data(), EmulatedTarget);
  if (TargetRewriteError != 0) {
    return ErrorResult(TargetRewriteError);
  }

  errno = 0;
  const int Result = ::mount(Source != nullptr && !EmulatedSource.empty() ? EmulatedSource.c_str() : Source,
                             RewrittenPath(TargetBuffer, EmulatedTarget), Filesystem,
                             static_cast<unsigned long>(Flags), HostData);
  return Result == -1 ? HostErrorResult() : static_cast<std::uint64_t>(Result);
}

std::uint64_t WafexUmount2(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, std::uint64_t GuestTarget,
                             std::int32_t Flags) {
  if (Frame == nullptr || Manager == nullptr) {
    return ErrorResult(EFAULT);
  }
  constexpr std::uint32_t ValidFlags = MNT_FORCE | MNT_DETACH | MNT_EXPIRE | UMOUNT_NOFOLLOW;
  if ((static_cast<std::uint32_t>(Flags) & ~ValidFlags) != 0) {
    return ErrorResult(EINVAL);
  }

  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
  GuestPathBuffer TargetBuffer {};
  const int CopyError = CopyGuestPath(Frame, GuestTarget, TargetBuffer);
  if (CopyError != 0) {
    return ErrorResult(CopyError);
  }

  fextl::string EmulatedTarget;
  const int RewriteError = RewritePath(Manager, TargetBuffer.data(), EmulatedTarget);
  if (RewriteError != 0) {
    return ErrorResult(RewriteError);
  }

  errno = 0;
  const int Result = ::umount2(RewrittenPath(TargetBuffer, EmulatedTarget), Flags);
  return Result == -1 ? HostErrorResult() : static_cast<std::uint64_t>(Result);
}

std::uint64_t WafexChroot(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, std::uint64_t GuestPath) {
  if (Frame == nullptr || Manager == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
  GuestPathBuffer Path {};
  const int CopyError = CopyGuestPath(Frame, GuestPath, Path);
  if (CopyError != 0) {
    return ErrorResult(CopyError);
  }

  fextl::string EmulatedPath;
  const int RewriteError = RewritePath(Manager, Path.data(), EmulatedPath);
  if (RewriteError != 0) {
    return ErrorResult(RewriteError);
  }

  errno = 0;
  const int Result = ::chroot(RewrittenPath(Path, EmulatedPath));
  return Result == -1 ? HostErrorResult() : static_cast<std::uint64_t>(Result);
}

std::uint64_t WafexPivotRoot(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager,
                               std::uint64_t GuestNewRoot, std::uint64_t GuestPutOld) {
  if (Frame == nullptr || Manager == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};

  GuestPathBuffer NewRootBuffer {};
  GuestPathBuffer PutOldBuffer {};
  GuestPathBuffer NewRootTooLong {};
  GuestPathBuffer PutOldTooLong {};
  const int NewRootError = CopyGuestPath(Frame, GuestNewRoot, NewRootBuffer);
  const int PutOldError = CopyGuestPath(Frame, GuestPutOld, PutOldBuffer);

  fextl::string EmulatedNewRoot;
  fextl::string EmulatedPutOld;
  if (NewRootError == 0) {
    const int RewriteError = RewritePath(Manager, NewRootBuffer.data(), EmulatedNewRoot);
    if (RewriteError != 0) {
      return ErrorResult(RewriteError);
    }
  }
  if (PutOldError == 0) {
    const int RewriteError = RewritePath(Manager, PutOldBuffer.data(), EmulatedPutOld);
    if (RewriteError != 0) {
      return ErrorResult(RewriteError);
    }
  }

  const char* NewRoot = PathPointerForError(NewRootError, NewRootBuffer, NewRootTooLong);
  const char* PutOld = PathPointerForError(PutOldError, PutOldBuffer, PutOldTooLong);
  if (NewRootError == 0 && !EmulatedNewRoot.empty()) {
    NewRoot = EmulatedNewRoot.c_str();
  }
  if (PutOldError == 0 && !EmulatedPutOld.empty()) {
    PutOld = EmulatedPutOld.c_str();
  }
  return RawPivotRoot(NewRoot, PutOld);
}
} // namespace FEX::HLE
