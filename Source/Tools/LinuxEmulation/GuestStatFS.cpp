// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestStatFS.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/FileManagement.h"
#include "LinuxSyscalls/Syscalls.h"

#include <cstddef>
#include <cstdint>
#include <bit>
#include <cerrno>
#include <cstring>
#include <limits.h>
#include <sys/statfs.h>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm x86-64 statfs ABI requires 64-bit pointers");

namespace {
// Linux x86-64 struct statfs layout. In particular, fsid is two 32-bit words,
// while the final four 64-bit spare fields are reserved and must be zeroed.
struct LinuxX64StatFS {
  std::int64_t f_type;
  std::int64_t f_bsize;
  std::uint64_t f_blocks;
  std::uint64_t f_bfree;
  std::uint64_t f_bavail;
  std::uint64_t f_files;
  std::uint64_t f_ffree;
  std::int32_t f_fsid[2];
  std::int64_t f_namelen;
  std::int64_t f_frsize;
  std::int64_t f_flags;
  std::int64_t f_spare[4];
};

static_assert(sizeof(LinuxX64StatFS) == 120, "Linux x86-64 statfs ABI must be 120 bytes");
static_assert(offsetof(LinuxX64StatFS, f_fsid) == 56);
static_assert(offsetof(LinuxX64StatFS, f_namelen) == 64);
static_assert(offsetof(LinuxX64StatFS, f_spare) == 88);

// This code is compiled against the wasm64 Linux target libc, whose struct
// statfs is the host-side output of FM.Statfs and ::fstatfs.
static_assert(sizeof(struct statfs) == 120, "wasm64 host libc statfs layout does not match Linux64");
static_assert(offsetof(struct statfs, f_type) == 0);
static_assert(offsetof(struct statfs, f_bsize) == 8);
static_assert(offsetof(struct statfs, f_blocks) == 16);
static_assert(offsetof(struct statfs, f_fsid) == 56);
static_assert(offsetof(struct statfs, f_namelen) == 64);
static_assert(offsetof(struct statfs, f_spare) == 88);
static_assert(sizeof(((struct statfs*)nullptr)->f_fsid) == sizeof(LinuxX64StatFS::f_fsid));

// Linux i386 compat struct statfs. The trailing words are ABI padding and are
// zeroed even though the native x86 kernel layout names them explicitly.
struct LinuxX86StatFS {
  std::int32_t f_type;
  std::int32_t f_bsize;
  std::int32_t f_blocks;
  std::int32_t f_bfree;
  std::int32_t f_bavail;
  std::int32_t f_files;
  std::int32_t f_ffree;
  std::int32_t f_fsid[2];
  std::int32_t f_namelen;
  std::int32_t f_frsize;
  std::int32_t f_flags;
  std::int32_t f_spare[4];
};

// Linux i386 statfs64 uses 64-bit counters but only 32-bit alignment.
struct __attribute__((packed, aligned(4))) LinuxX86StatFS64 {
  std::uint32_t f_type;
  std::uint32_t f_bsize;
  std::uint64_t f_blocks;
  std::uint64_t f_bfree;
  std::uint64_t f_bavail;
  std::uint64_t f_files;
  std::uint64_t f_ffree;
  std::int32_t f_fsid[2];
  std::uint32_t f_namelen;
  std::uint32_t f_frsize;
  std::uint32_t f_flags;
  std::uint32_t f_spare[4];
};

static_assert(sizeof(LinuxX86StatFS) == 64);
static_assert(offsetof(LinuxX86StatFS, f_fsid) == 28);
static_assert(offsetof(LinuxX86StatFS, f_namelen) == 36);
static_assert(offsetof(LinuxX86StatFS, f_spare) == 48);
static_assert(sizeof(LinuxX86StatFS64) == 84);
static_assert(offsetof(LinuxX86StatFS64, f_blocks) == 8);
static_assert(offsetof(LinuxX86StatFS64, f_fsid) == 48);
static_assert(offsetof(LinuxX86StatFS64, f_namelen) == 56);
static_assert(offsetof(LinuxX86StatFS64, f_spare) == 68);
static_assert(sizeof(((struct statfs*)nullptr)->f_fsid) == sizeof(LinuxX86StatFS::f_fsid));

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

LinuxX64StatFS ConvertStatFS(const struct statfs& Host) noexcept {
  LinuxX64StatFS Guest {};
  Guest.f_type = static_cast<std::int64_t>(Host.f_type);
  Guest.f_bsize = static_cast<std::int64_t>(Host.f_bsize);
  Guest.f_blocks = static_cast<std::uint64_t>(Host.f_blocks);
  Guest.f_bfree = static_cast<std::uint64_t>(Host.f_bfree);
  Guest.f_bavail = static_cast<std::uint64_t>(Host.f_bavail);
  Guest.f_files = static_cast<std::uint64_t>(Host.f_files);
  Guest.f_ffree = static_cast<std::uint64_t>(Host.f_ffree);
  std::memcpy(Guest.f_fsid, &Host.f_fsid, sizeof(Guest.f_fsid));
  Guest.f_namelen = static_cast<std::int64_t>(Host.f_namelen);
  Guest.f_frsize = static_cast<std::int64_t>(Host.f_frsize);
  Guest.f_flags = static_cast<std::int64_t>(Host.f_flags);
  // Guest{} leaves all reserved spare words at zero; don't copy host padding
  // or reserved output bytes into the guest ABI structure.
  return Guest;
}

std::uint64_t CopyStatFSToGuest(std::uint64_t GuestOutput, const struct statfs& Host) noexcept {
  if (GuestOutput == 0 || GuestOutput > UINTPTR_MAX - sizeof(LinuxX64StatFS)) {
    return ErrorResult(EFAULT);
  }
  const LinuxX64StatFS Guest = ConvertStatFS(Host);
  const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOutput)), &Guest, sizeof(Guest));
  return CopyError == 0 ? 0 : ErrorResult(CopyError);
}

std::uint64_t ConvertStatFS32(const struct statfs& Host, LinuxX86StatFS& Guest) noexcept {
  const std::uint64_t Blocks = static_cast<std::uint64_t>(Host.f_blocks);
  const std::uint64_t BFree = static_cast<std::uint64_t>(Host.f_bfree);
  const std::uint64_t BAvail = static_cast<std::uint64_t>(Host.f_bavail);
  const std::uint64_t BSize = static_cast<std::uint64_t>(Host.f_bsize);
  const std::uint64_t FRSize = static_cast<std::uint64_t>(Host.f_frsize);
  const std::uint64_t Files = static_cast<std::uint64_t>(Host.f_files);
  const std::uint64_t FFree = static_cast<std::uint64_t>(Host.f_ffree);
  constexpr std::uint64_t HighWordMask = 0xFFFFFFFF00000000ULL;

  if (((Blocks | BFree | BAvail | BSize | FRSize) & HighWordMask) != 0) {
    return ErrorResult(EOVERFLOW);
  }
  // Linux permits the all-ones sentinel for these two counters.
  if ((Files != UINT64_MAX && (Files & HighWordMask) != 0) ||
      (FFree != UINT64_MAX && (FFree & HighWordMask) != 0)) {
    return ErrorResult(EOVERFLOW);
  }

  Guest = {};
  Guest.f_type = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Host.f_type));
  Guest.f_bsize = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(BSize));
  Guest.f_blocks = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Blocks));
  Guest.f_bfree = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(BFree));
  Guest.f_bavail = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(BAvail));
  Guest.f_files = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Files));
  Guest.f_ffree = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(FFree));
  std::memcpy(Guest.f_fsid, &Host.f_fsid, sizeof(Guest.f_fsid));
  Guest.f_namelen = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Host.f_namelen));
  Guest.f_frsize = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(FRSize));
  Guest.f_flags = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Host.f_flags));
  return 0;
}

std::uint64_t ConvertStatFS64_32(const struct statfs& Host, LinuxX86StatFS64& Guest) noexcept {
  constexpr std::uint64_t HighWordMask = 0xFFFFFFFF00000000ULL;
  const std::uint64_t BSize = static_cast<std::uint64_t>(Host.f_bsize);
  const std::uint64_t FRSize = static_cast<std::uint64_t>(Host.f_frsize);
  if (((BSize | FRSize) & HighWordMask) != 0) {
    return ErrorResult(EOVERFLOW);
  }

  Guest = {};
  Guest.f_type = static_cast<std::uint32_t>(Host.f_type);
  Guest.f_bsize = static_cast<std::uint32_t>(BSize);
  Guest.f_blocks = static_cast<std::uint64_t>(Host.f_blocks);
  Guest.f_bfree = static_cast<std::uint64_t>(Host.f_bfree);
  Guest.f_bavail = static_cast<std::uint64_t>(Host.f_bavail);
  Guest.f_files = static_cast<std::uint64_t>(Host.f_files);
  Guest.f_ffree = static_cast<std::uint64_t>(Host.f_ffree);
  std::memcpy(Guest.f_fsid, &Host.f_fsid, sizeof(Guest.f_fsid));
  Guest.f_namelen = static_cast<std::uint32_t>(Host.f_namelen);
  Guest.f_frsize = static_cast<std::uint32_t>(FRSize);
  Guest.f_flags = static_cast<std::uint32_t>(Host.f_flags);
  return 0;
}

std::uint64_t CopyStatFS32ToGuest(std::uint64_t GuestOutput, const struct statfs& Host) noexcept {
  LinuxX86StatFS Guest {};
  const std::uint64_t ConvertError = ConvertStatFS32(Host, Guest);
  if (ConvertError != 0) {
    return ConvertError;
  }
  if (GuestOutput == 0 || GuestOutput > UINTPTR_MAX - sizeof(Guest)) {
    return ErrorResult(EFAULT);
  }
  const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOutput)), &Guest, sizeof(Guest));
  return CopyError == 0 ? 0 : ErrorResult(CopyError);
}

std::uint64_t CopyStatFS64_32ToGuest(std::uint64_t GuestOutput, const struct statfs& Host) noexcept {
  LinuxX86StatFS64 Guest {};
  const std::uint64_t ConvertError = ConvertStatFS64_32(Host, Guest);
  if (ConvertError != 0) {
    return ConvertError;
  }
  if (GuestOutput == 0 || GuestOutput > UINTPTR_MAX - sizeof(Guest)) {
    return ErrorResult(EFAULT);
  }
  const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOutput)), &Guest, sizeof(Guest));
  return CopyError == 0 ? 0 : ErrorResult(CopyError);
}

int CopyGuestPath(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, char* HostPath) noexcept {
  return FEX::HLE::WafexCopyGuestPath(Frame, GuestPath, HostPath, PATH_MAX);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestStatFS(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  char HostPath[PATH_MAX];
  const int PathError = CopyGuestPath(Frame, GuestPath, HostPath);
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  if (FEX::HLE::_SyscallHandler == nullptr) {
    return ErrorResult(EIO);
  }
  struct statfs HostStat {};
  errno = 0;
  const std::uint64_t Result = FEX::HLE::_SyscallHandler->FM.Statfs(HostPath, &HostStat);
  if (Result == static_cast<std::uint64_t>(-1)) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return CopyStatFSToGuest(GuestOutput, HostStat);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFstatFS(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct statfs HostStat {};
  errno = 0;
  if (::fstatfs(FD, &HostStat) == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return CopyStatFSToGuest(GuestOutput, HostStat);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestStatFS32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  char HostPath[PATH_MAX];
  const int PathError = CopyGuestPath(Frame, GuestPath, HostPath);
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  if (FEX::HLE::_SyscallHandler == nullptr) {
    return ErrorResult(EIO);
  }
  struct statfs HostStat {};
  errno = 0;
  const std::uint64_t Result = FEX::HLE::_SyscallHandler->FM.Statfs(HostPath, &HostStat);
  if (Result == static_cast<std::uint64_t>(-1)) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return CopyStatFS32ToGuest(GuestOutput, HostStat);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFstatFS32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct statfs HostStat {};
  errno = 0;
  if (::fstatfs(FD, &HostStat) == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return CopyStatFS32ToGuest(GuestOutput, HostStat);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestStatFS64_32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t Size,
                        std::uint64_t GuestOutput) {
  if (Size != sizeof(LinuxX86StatFS64)) {
    return ErrorResult(EINVAL);
  }
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  char HostPath[PATH_MAX];
  const int PathError = CopyGuestPath(Frame, GuestPath, HostPath);
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  if (FEX::HLE::_SyscallHandler == nullptr) {
    return ErrorResult(EIO);
  }
  struct statfs HostStat {};
  errno = 0;
  const std::uint64_t Result = FEX::HLE::_SyscallHandler->FM.Statfs(HostPath, &HostStat);
  if (Result == static_cast<std::uint64_t>(-1)) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return CopyStatFS64_32ToGuest(GuestOutput, HostStat);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFstatFS64_32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t Size,
                         std::uint64_t GuestOutput) {
  if (Size != sizeof(LinuxX86StatFS64)) {
    return ErrorResult(EINVAL);
  }
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct statfs HostStat {};
  errno = 0;
  if (::fstatfs(FD, &HostStat) == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return CopyStatFS64_32ToGuest(GuestOutput, HostStat);
}
