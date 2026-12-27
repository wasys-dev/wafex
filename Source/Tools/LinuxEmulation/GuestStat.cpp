// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestStat.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestIdentity.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/FileManagement.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/x64/Types.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <limits.h>
#include <limits>
#include <sys/stat.h>
#include <sys/sysmacros.h>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm x86-64 stat ABI requires 64-bit pointers");
static_assert(sizeof(FEX::HLE::x64::guest_stat) == 144, "Wasm x86-64 stat ABI must retain the guest_stat layout");

namespace {
// i386 legacy stat wire structures. Explicit reserved members keep all
// padding initialized rather than exposing bytes from host struct stat.
struct GuestOldStat32 {
  std::uint16_t Device;
  std::uint16_t Inode;
  std::uint16_t Mode;
  std::uint16_t LinkCount;
  std::uint16_t UserID;
  std::uint16_t GroupID;
  std::uint16_t SpecialDevice;
  std::uint16_t Pad0;
  std::uint32_t Size;
  std::uint32_t AccessSeconds;
  std::uint32_t ModifySeconds;
  std::uint32_t ChangeSeconds;
};

static_assert(sizeof(GuestOldStat32) == 32);
static_assert(offsetof(GuestOldStat32, Device) == 0);
static_assert(offsetof(GuestOldStat32, Inode) == 2);
static_assert(offsetof(GuestOldStat32, Mode) == 4);
static_assert(offsetof(GuestOldStat32, LinkCount) == 6);
static_assert(offsetof(GuestOldStat32, UserID) == 8);
static_assert(offsetof(GuestOldStat32, GroupID) == 10);
static_assert(offsetof(GuestOldStat32, SpecialDevice) == 12);
static_assert(offsetof(GuestOldStat32, Pad0) == 14);
static_assert(offsetof(GuestOldStat32, Size) == 16);
static_assert(offsetof(GuestOldStat32, AccessSeconds) == 20);
static_assert(offsetof(GuestOldStat32, ModifySeconds) == 24);
static_assert(offsetof(GuestOldStat32, ChangeSeconds) == 28);

struct GuestStat32 {
  std::uint32_t Device;
  std::uint32_t Inode;
  std::uint16_t Mode;
  std::uint16_t LinkCount;
  std::uint16_t UserID;
  std::uint16_t GroupID;
  std::uint32_t SpecialDevice;
  std::uint32_t Size;
  std::uint32_t BlockSize;
  std::uint32_t Blocks;
  std::uint32_t AccessSeconds;
  std::uint32_t AccessNanoseconds;
  std::uint32_t ModifySeconds;
  std::uint32_t ModifyNanoseconds;
  std::uint32_t ChangeSeconds;
  std::uint32_t ChangeNanoseconds;
  std::uint32_t Unused0;
  std::uint32_t Unused1;
};

static_assert(sizeof(GuestStat32) == 64);
static_assert(offsetof(GuestStat32, Device) == 0);
static_assert(offsetof(GuestStat32, Inode) == 4);
static_assert(offsetof(GuestStat32, Mode) == 8);
static_assert(offsetof(GuestStat32, LinkCount) == 10);
static_assert(offsetof(GuestStat32, UserID) == 12);
static_assert(offsetof(GuestStat32, GroupID) == 14);
static_assert(offsetof(GuestStat32, SpecialDevice) == 16);
static_assert(offsetof(GuestStat32, Size) == 20);
static_assert(offsetof(GuestStat32, BlockSize) == 24);
static_assert(offsetof(GuestStat32, Blocks) == 28);
static_assert(offsetof(GuestStat32, AccessSeconds) == 32);
static_assert(offsetof(GuestStat32, AccessNanoseconds) == 36);
static_assert(offsetof(GuestStat32, ModifySeconds) == 40);
static_assert(offsetof(GuestStat32, ModifyNanoseconds) == 44);
static_assert(offsetof(GuestStat32, ChangeSeconds) == 48);
static_assert(offsetof(GuestStat32, ChangeNanoseconds) == 52);
static_assert(offsetof(GuestStat32, Unused0) == 56);
static_assert(offsetof(GuestStat32, Unused1) == 60);

// Linux i386 struct stat64: preserve its 96-byte packed wire layout rather
// than copying the host's stat representation into guest memory.
struct FEX_PACKED GuestStat64X86 {
  std::uint64_t Device;
  std::uint8_t Pad0[4];
  std::uint32_t InodeLow;
  std::uint32_t Mode;
  std::uint32_t LinkCount;
  std::uint32_t UserID;
  std::uint32_t GroupID;
  std::uint64_t SpecialDevice;
  std::uint8_t Pad3[4];
  std::int64_t Size;
  std::uint32_t BlockSize;
  std::uint64_t Blocks;
  std::uint32_t AccessSeconds;
  std::uint32_t AccessNanoseconds;
  std::uint32_t ModifySeconds;
  std::uint32_t ModifyNanoseconds;
  std::uint32_t ChangeSeconds;
  std::uint32_t ChangeNanoseconds;
  std::uint64_t Inode;
};

static_assert(sizeof(GuestStat64X86) == 96);
static_assert(offsetof(GuestStat64X86, Device) == 0);
static_assert(offsetof(GuestStat64X86, Pad0) == 8);
static_assert(offsetof(GuestStat64X86, InodeLow) == 12);
static_assert(offsetof(GuestStat64X86, Mode) == 16);
static_assert(offsetof(GuestStat64X86, LinkCount) == 20);
static_assert(offsetof(GuestStat64X86, UserID) == 24);
static_assert(offsetof(GuestStat64X86, GroupID) == 28);
static_assert(offsetof(GuestStat64X86, SpecialDevice) == 32);
static_assert(offsetof(GuestStat64X86, Pad3) == 40);
static_assert(offsetof(GuestStat64X86, Size) == 44);
static_assert(offsetof(GuestStat64X86, BlockSize) == 52);
static_assert(offsetof(GuestStat64X86, Blocks) == 56);
static_assert(offsetof(GuestStat64X86, AccessSeconds) == 64);
static_assert(offsetof(GuestStat64X86, AccessNanoseconds) == 68);
static_assert(offsetof(GuestStat64X86, ModifySeconds) == 72);
static_assert(offsetof(GuestStat64X86, ModifyNanoseconds) == 76);
static_assert(offsetof(GuestStat64X86, ChangeSeconds) == 80);
static_assert(offsetof(GuestStat64X86, ChangeNanoseconds) == 84);
static_assert(offsetof(GuestStat64X86, Inode) == 88);
} // namespace

namespace {
std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t CopyStatToGuest(std::uint64_t GuestOutput, const struct stat& HostStat) noexcept {
  if (GuestOutput == 0 || GuestOutput > UINTPTR_MAX - sizeof(FEX::HLE::x64::guest_stat)) {
    return ErrorResult(EFAULT);
  }
  FEX::HLE::x64::guest_stat GuestStat {HostStat};
  // The guest_stat constructor sets ABI padding; zero the explicitly reserved
  // words too so the complete copyout never exposes uninitialized host bytes.
  GuestStat.unused[0] = 0;
  GuestStat.unused[1] = 0;
  GuestStat.unused[2] = 0;

  const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOutput)), &GuestStat, sizeof(GuestStat));
  return CopyError == 0 ? 0 : ErrorResult(CopyError);
}

int CopyGuestPath(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, char* HostPath) noexcept {
  return FEX::HLE::WafexCopyGuestPath(Frame, GuestPath, HostPath, PATH_MAX);
}

GuestStat64X86 ConvertStat64(const struct stat& HostStat) noexcept {
  GuestStat64X86 GuestStat {};
  GuestStat.Device = static_cast<std::uint64_t>(HostStat.st_dev);
  GuestStat.InodeLow = static_cast<std::uint32_t>(HostStat.st_ino);
  GuestStat.Mode = static_cast<std::uint32_t>(HostStat.st_mode);
  GuestStat.LinkCount = static_cast<std::uint32_t>(HostStat.st_nlink);
  GuestStat.UserID = static_cast<std::uint32_t>(HostStat.st_uid);
  GuestStat.GroupID = static_cast<std::uint32_t>(HostStat.st_gid);
  GuestStat.SpecialDevice = static_cast<std::uint64_t>(HostStat.st_rdev);
  GuestStat.Size = static_cast<std::int64_t>(HostStat.st_size);
  GuestStat.BlockSize = static_cast<std::uint32_t>(HostStat.st_blksize);
  GuestStat.Blocks = static_cast<std::uint64_t>(HostStat.st_blocks);
  GuestStat.AccessSeconds = static_cast<std::uint32_t>(HostStat.st_atim.tv_sec);
  GuestStat.AccessNanoseconds = static_cast<std::uint32_t>(HostStat.st_atim.tv_nsec);
  GuestStat.ModifySeconds = static_cast<std::uint32_t>(HostStat.st_mtim.tv_sec);
  GuestStat.ModifyNanoseconds = static_cast<std::uint32_t>(HostStat.st_mtim.tv_nsec);
  GuestStat.ChangeSeconds = static_cast<std::uint32_t>(HostStat.st_ctim.tv_sec);
  GuestStat.ChangeNanoseconds = static_cast<std::uint32_t>(HostStat.st_ctim.tv_nsec);
  GuestStat.Inode = static_cast<std::uint64_t>(HostStat.st_ino);
  return GuestStat;
}

std::uint16_t EncodeOldDevice(dev_t Device) noexcept {
  return static_cast<std::uint16_t>((major(Device) << 8) | minor(Device));
}

std::uint32_t EncodeNewDevice(dev_t Device) noexcept {
  const std::uint32_t Major = static_cast<std::uint32_t>(major(Device));
  const std::uint32_t Minor = static_cast<std::uint32_t>(minor(Device));
  return (Minor & 0xffU) | (Major << 8) | ((Minor & ~0xffU) << 12);
}

int ConvertLegacyIDs(const struct stat& HostStat, std::uint16_t* UserID, std::uint16_t* GroupID) noexcept {
  constexpr std::uint32_t ID16Max = std::numeric_limits<std::uint16_t>::max();
  if (static_cast<std::uint64_t>(HostStat.st_uid) > ID16Max) {
    const int Error = FEX::HLE::ReadOverflowID("/proc/sys/kernel/overflowuid", UserID);
    if (Error != 0) {
      return Error;
    }
  } else {
    *UserID = static_cast<std::uint16_t>(HostStat.st_uid);
  }
  if (static_cast<std::uint64_t>(HostStat.st_gid) > ID16Max) {
    const int Error = FEX::HLE::ReadOverflowID("/proc/sys/kernel/overflowgid", GroupID);
    if (Error != 0) {
      return Error;
    }
  } else {
    *GroupID = static_cast<std::uint16_t>(HostStat.st_gid);
  }
  return 0;
}

int ConvertOldStat32(const struct stat& HostStat, GuestOldStat32* GuestStat) noexcept {
  if (HostStat.st_ino > std::numeric_limits<std::uint16_t>::max() || HostStat.st_nlink > std::numeric_limits<std::uint16_t>::max()) {
    return EOVERFLOW;
  }

  GuestOldStat32 Converted {};
  Converted.Device = EncodeOldDevice(HostStat.st_dev);
  Converted.Inode = static_cast<std::uint16_t>(HostStat.st_ino);
  Converted.Mode = static_cast<std::uint16_t>(HostStat.st_mode);
  Converted.LinkCount = static_cast<std::uint16_t>(HostStat.st_nlink);
  const int IDResult = ConvertLegacyIDs(HostStat, &Converted.UserID, &Converted.GroupID);
  if (IDResult != 0) {
    return IDResult;
  }
  if (HostStat.st_size > INT32_MAX) {
    return EOVERFLOW;
  }
  Converted.SpecialDevice = EncodeOldDevice(HostStat.st_rdev);
  Converted.Size = static_cast<std::uint32_t>(HostStat.st_size);
  Converted.AccessSeconds = static_cast<std::uint32_t>(HostStat.st_atim.tv_sec);
  Converted.ModifySeconds = static_cast<std::uint32_t>(HostStat.st_mtim.tv_sec);
  Converted.ChangeSeconds = static_cast<std::uint32_t>(HostStat.st_ctim.tv_sec);
  *GuestStat = Converted;
  return 0;
}

int ConvertStat32(const struct stat& HostStat, GuestStat32* GuestStat) noexcept {
  // The x86 compat stat wire stores each new_encode_dev value in a full u32.
  if (HostStat.st_size > INT32_MAX) {
    return EOVERFLOW;
  }
  if (HostStat.st_ino > std::numeric_limits<std::uint32_t>::max() || HostStat.st_nlink > std::numeric_limits<std::uint16_t>::max()) {
    return EOVERFLOW;
  }

  GuestStat32 Converted {};
  Converted.Device = EncodeNewDevice(HostStat.st_dev);
  Converted.Inode = static_cast<std::uint32_t>(HostStat.st_ino);
  Converted.Mode = static_cast<std::uint16_t>(HostStat.st_mode);
  Converted.LinkCount = static_cast<std::uint16_t>(HostStat.st_nlink);
  const int IDResult = ConvertLegacyIDs(HostStat, &Converted.UserID, &Converted.GroupID);
  if (IDResult != 0) {
    return IDResult;
  }
  Converted.SpecialDevice = EncodeNewDevice(HostStat.st_rdev);
  Converted.Size = static_cast<std::uint32_t>(HostStat.st_size);
  Converted.BlockSize = static_cast<std::uint32_t>(HostStat.st_blksize);
  Converted.Blocks = static_cast<std::uint32_t>(HostStat.st_blocks);
  Converted.AccessSeconds = static_cast<std::uint32_t>(HostStat.st_atim.tv_sec);
  Converted.AccessNanoseconds = static_cast<std::uint32_t>(HostStat.st_atim.tv_nsec);
  Converted.ModifySeconds = static_cast<std::uint32_t>(HostStat.st_mtim.tv_sec);
  Converted.ModifyNanoseconds = static_cast<std::uint32_t>(HostStat.st_mtim.tv_nsec);
  Converted.ChangeSeconds = static_cast<std::uint32_t>(HostStat.st_ctim.tv_sec);
  Converted.ChangeNanoseconds = static_cast<std::uint32_t>(HostStat.st_ctim.tv_nsec);
  *GuestStat = Converted;
  return 0;
}

enum class LegacyStatOperation : std::uint8_t {
  Stat,
  Lstat,
  Fstat,
};

template<typename GuestWire, typename Convert>
std::uint64_t RunLegacyStat(FEXCore::Core::CpuStateFrame* Frame, LegacyStatOperation Operation, std::int32_t FD, std::uint64_t GuestPath,
                            std::uint64_t GuestOutput, Convert ConvertStat) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  char HostPath[PATH_MAX];
  if (Operation != LegacyStatOperation::Fstat) {
    const int PathError = CopyGuestPath(Frame, GuestPath, HostPath);
    if (PathError != 0) {
      return ErrorResult(PathError);
    }
  }

  if (Operation != LegacyStatOperation::Fstat && FEX::HLE::_SyscallHandler == nullptr) {
    return ErrorResult(EIO);
  }

  struct stat HostStat {};
  std::uint64_t Result {};
  errno = 0;
  switch (Operation) {
  case LegacyStatOperation::Stat: Result = FEX::HLE::_SyscallHandler->FM.Stat(HostPath, &HostStat); break;
  case LegacyStatOperation::Lstat: Result = FEX::HLE::_SyscallHandler->FM.Lstat(HostPath, &HostStat); break;
  case LegacyStatOperation::Fstat: Result = static_cast<std::uint64_t>(::fstat(FD, &HostStat)); break;
  }
  if (Result == static_cast<std::uint64_t>(-1)) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }

  GuestWire GuestStat {};
  const int ConversionError = ConvertStat(HostStat, &GuestStat);
  if (ConversionError != 0) {
    return ErrorResult(ConversionError);
  }
  if (GuestOutput == 0 || GuestOutput > UINTPTR_MAX - sizeof(GuestStat)) {
    return ErrorResult(EFAULT);
  }
  const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOutput)), &GuestStat, sizeof(GuestStat));
  return CopyError == 0 ? 0 : ErrorResult(CopyError);
}

std::uint64_t CopyStat64ToGuest(std::uint64_t GuestOutput, const struct stat& HostStat) noexcept {
  if (GuestOutput == 0 || GuestOutput > UINTPTR_MAX - sizeof(GuestStat64X86)) {
    return ErrorResult(EFAULT);
  }
  const GuestStat64X86 GuestStat = ConvertStat64(HostStat);
  const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOutput)), &GuestStat, sizeof(GuestStat));
  return CopyError == 0 ? 0 : ErrorResult(CopyError);
}

enum class Stat64Operation : std::uint8_t {
  Stat,
  Lstat,
  Fstat,
  Fstatat,
};

std::uint64_t RunStat64(FEXCore::Core::CpuStateFrame* Frame, Stat64Operation Operation, std::int32_t FD, std::uint64_t GuestPath,
                        std::uint64_t GuestOutput, std::int32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  if (Operation == Stat64Operation::Fstatat && (Flags & AT_EMPTY_PATH) != 0) {
    bool EmptyPath = (GuestPath == 0);
    if (!EmptyPath) {
      char FirstByte = '\0';
      if (Wasm64CopyFromUser(&FirstByte, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestPath)), 1) != 0) {
        return ErrorResult(EFAULT);
      }
      EmptyPath = (FirstByte == '\0');
    }
    if (EmptyPath) {
      struct stat HostStat {};
      errno = 0;
      if (::fstatat(FD, "", &HostStat, Flags) == -1) {
        const int Error = errno;
        return ErrorResult(Error == 0 ? EIO : Error);
      }
      return CopyStat64ToGuest(GuestOutput, HostStat);
    }
  }

  char HostPath[PATH_MAX];
  if (Operation != Stat64Operation::Fstat) {
    if (GuestPath == 0) {
      return ErrorResult(EFAULT);
    }
    const int PathError = CopyGuestPath(Frame, GuestPath, HostPath);
    if (PathError != 0) {
      return ErrorResult(PathError);
    }
  }

  if (Operation != Stat64Operation::Fstat && FEX::HLE::_SyscallHandler == nullptr) {
    return ErrorResult(EIO);
  }

  struct stat HostStat {};
  std::uint64_t Result {};
  errno = 0;
  switch (Operation) {
  case Stat64Operation::Stat: Result = FEX::HLE::_SyscallHandler->FM.Stat(HostPath, &HostStat); break;
  case Stat64Operation::Lstat: Result = FEX::HLE::_SyscallHandler->FM.Lstat(HostPath, &HostStat); break;
  case Stat64Operation::Fstat: Result = static_cast<std::uint64_t>(::fstat(FD, &HostStat)); break;
  case Stat64Operation::Fstatat: Result = FEX::HLE::_SyscallHandler->FM.NewFSStatAt(FD, HostPath, &HostStat, Flags); break;
  }

  if (Result == static_cast<std::uint64_t>(-1)) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return CopyStat64ToGuest(GuestOutput, HostStat);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestStat(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput) {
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
  struct stat HostStat {};
  errno = 0;
  const std::uint64_t Result = FEX::HLE::_SyscallHandler->FM.Stat(HostPath, &HostStat);
  if (Result == static_cast<std::uint64_t>(-1)) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return CopyStatToGuest(GuestOutput, HostStat);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestOldStat(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput) {
  return RunLegacyStat<GuestOldStat32>(Frame, LegacyStatOperation::Stat, 0, GuestPath, GuestOutput, ConvertOldStat32);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestOldFstat(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput) {
  return RunLegacyStat<GuestOldStat32>(Frame, LegacyStatOperation::Fstat, FD, 0, GuestOutput, ConvertOldStat32);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestOldLstat(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput) {
  return RunLegacyStat<GuestOldStat32>(Frame, LegacyStatOperation::Lstat, 0, GuestPath, GuestOutput, ConvertOldStat32);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestStat32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput) {
  return RunLegacyStat<GuestStat32>(Frame, LegacyStatOperation::Stat, 0, GuestPath, GuestOutput, ConvertStat32);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestFstat32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput) {
  return RunLegacyStat<GuestStat32>(Frame, LegacyStatOperation::Fstat, FD, 0, GuestOutput, ConvertStat32);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestLstat32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput) {
  return RunLegacyStat<GuestStat32>(Frame, LegacyStatOperation::Lstat, 0, GuestPath, GuestOutput, ConvertStat32);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestFstat(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct stat HostStat {};
  errno = 0;
  if (::fstat(FD, &HostStat) == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return CopyStatToGuest(GuestOutput, HostStat);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestLstat(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput) {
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
  struct stat HostStat {};
  errno = 0;
  const std::uint64_t Result = FEX::HLE::_SyscallHandler->FM.Lstat(HostPath, &HostStat);
  if (Result == static_cast<std::uint64_t>(-1)) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return CopyStatToGuest(GuestOutput, HostStat);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestNewFstatat(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath, std::uint64_t GuestOutput, std::int32_t Flags) {
  if (Frame == nullptr || (GuestPath == 0 && (Flags & AT_EMPTY_PATH) == 0)) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  if ((Flags & AT_EMPTY_PATH) != 0) {
    bool EmptyPath = (GuestPath == 0);
    if (!EmptyPath) {
      char FirstByte = '\0';
      if (Wasm64CopyFromUser(&FirstByte, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestPath)), 1) != 0) {
        return ErrorResult(EFAULT);
      }
      EmptyPath = (FirstByte == '\0');
    }
    if (EmptyPath) {
      struct stat HostStat {};
      errno = 0;
      if (::fstatat(DirFD, "", &HostStat, Flags) == -1) {
        const int Error = errno;
        return ErrorResult(Error == 0 ? EIO : Error);
      }
      return CopyStatToGuest(GuestOutput, HostStat);
    }
  }

  char HostPath[PATH_MAX];
  const int PathError = CopyGuestPath(Frame, GuestPath, HostPath);
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  if (FEX::HLE::_SyscallHandler == nullptr) {
    return ErrorResult(EIO);
  }
  struct stat HostStat {};
  errno = 0;
  const std::uint64_t Result = FEX::HLE::_SyscallHandler->FM.NewFSStatAt(DirFD, HostPath, &HostStat, Flags);
  if (Result == static_cast<std::uint64_t>(-1)) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return CopyStatToGuest(GuestOutput, HostStat);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestStat64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput) {
  return RunStat64(Frame, Stat64Operation::Stat, 0, GuestPath, GuestOutput, 0);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestLstat64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput) {
  return RunStat64(Frame, Stat64Operation::Lstat, 0, GuestPath, GuestOutput, 0);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestFstat64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput) {
  return RunStat64(Frame, Stat64Operation::Fstat, FD, 0, GuestOutput, 0);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestFstatat64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath, std::uint64_t GuestOutput, std::int32_t Flags) {
  return RunStat64(Frame, Stat64Operation::Fstatat, DirFD, GuestPath, GuestOutput, Flags);
}
