// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestFileFlags.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <limits>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>

namespace {
static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(unsigned long) == sizeof(std::uint64_t));
static_assert(sizeof(long) == sizeof(std::uint64_t));
static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(std::uint32_t) == 4);

// The x86-64 ioctl numbers encode an eight-byte long even though the kernel
// handlers consume/produce only the low 32 bits at the argument address.
static_assert(FS_IOC_GETFLAGS == 0x80086601);
static_assert(FS_IOC_SETFLAGS == 0x40086602);
static_assert(FS_IOC_GETVERSION == 0x80087601);
static_assert(FS_IOC_SETVERSION == 0x40087602);
static_assert(_IOC(_IOC_READ, 'f', 1, 4) == 0x80046601);
static_assert(_IOC(_IOC_WRITE, 'f', 2, 4) == 0x40046602);
static_assert(_IOC(_IOC_READ, 'v', 1, 4) == 0x80047601);
static_assert(_IOC(_IOC_WRITE, 'v', 2, 4) == 0x40047602);
static_assert(FS_IOC_FSGETXATTR == 0x801C581F);
static_assert(FS_IOC_FSSETXATTR == 0x401C5820);
static_assert(FSLABEL_MAX == 256);
static_assert(FS_IOC_GETFSLABEL == 0x81009431);
static_assert(FS_IOC_SETFSLABEL == 0x41009432);
static_assert(sizeof(struct fsxattr) == 28);
static_assert(offsetof(struct fsxattr, fsx_xflags) == 0);
static_assert(offsetof(struct fsxattr, fsx_extsize) == 4);
static_assert(offsetof(struct fsxattr, fsx_nextents) == 8);
static_assert(offsetof(struct fsxattr, fsx_projid) == 12);
static_assert(offsetof(struct fsxattr, fsx_cowextsize) == 16);
static_assert(offsetof(struct fsxattr, fsx_pad) == 20);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t HostIoctlError() noexcept {
  const int Error = errno;
  return ErrorResult(Error != 0 ? Error : EIO);
}

const void* GuestPointer(std::uint64_t Address) noexcept {
  return reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address));
}

std::uint64_t HostPointer(const void* Pointer) noexcept {
  return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(Pointer));
}

bool IsValidGuestRange(std::uint64_t Address, std::size_t Size) noexcept {
  return Size == 0 || (Address != 0 && Address <= UINTPTR_MAX - Size);
}

bool CopyFromGuest(void* HostBuffer, std::uint64_t GuestAddress, std::size_t Size) noexcept {
  return IsValidGuestRange(GuestAddress, Size) && Wasm64CopyFromUser(HostBuffer, GuestPointer(GuestAddress), Size) == 0;
}

bool CopyToGuest(std::uint64_t GuestAddress, const void* HostBuffer, std::size_t Size) noexcept {
  return IsValidGuestRange(GuestAddress, Size) &&
         Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), HostBuffer, Size) == 0;
}

std::uint64_t RunIoctl(std::uint32_t FD, std::uint32_t Command, const void* Argument) noexcept {
  errno = 0;
  const long Result =
    Wafex::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command), static_cast<long>(HostPointer(Argument)));
  return Result == -1 ? HostIoctlError() : static_cast<std::uint64_t>(Result);
}

std::uint64_t Input32(std::uint32_t FD, std::uint32_t Command, std::uint64_t GuestArgument) noexcept {
  std::uint32_t Value {};
  const bool CopyFailed = !CopyFromGuest(&Value, GuestArgument, sizeof(Value));

  // ioctl checks the file descriptor and security policy before the command
  // handler reads its u32. Let the kernel preserve that ordering for a bad
  // guest pointer by supplying an invalid host pointer at the original read.
  const void* HostArgument = CopyFailed
                               ? reinterpret_cast<const void*>(std::numeric_limits<std::uintptr_t>::max())
                               : &Value;
  return RunIoctl(FD, Command, HostArgument);
}

std::uint64_t Output32(std::uint32_t FD, std::uint32_t Command, std::uint64_t GuestArgument) noexcept {
  std::uint32_t Value {};
  const std::uint64_t Result = RunIoctl(FD, Command, &Value);
  if (static_cast<std::int64_t>(Result) < 0) {
    return Result;
  }
  if (!CopyToGuest(GuestArgument, &Value, sizeof(Value))) {
    return ErrorResult(EFAULT);
  }
  return Result;
}

std::uint64_t InputFsxattr(std::uint32_t FD, std::uint32_t Command, std::uint64_t GuestArgument) noexcept {
  struct fsxattr Attributes {};
  const bool CopyFailed = !CopyFromGuest(&Attributes, GuestArgument, sizeof(Attributes));
  const void* HostArgument = CopyFailed
                               ? reinterpret_cast<const void*>(std::numeric_limits<std::uintptr_t>::max())
                               : &Attributes;

  // FSSETXATTR copies the full UAPI struct before checking its xflags, asking
  // for write access, and applying the attributes. Preserve that ordering.
  return RunIoctl(FD, Command, HostArgument);
}

std::uint64_t OutputFsxattr(std::uint32_t FD, std::uint32_t Command, std::uint64_t GuestArgument) noexcept {
  struct fsxattr Attributes {};
  const std::uint64_t Result = RunIoctl(FD, Command, &Attributes);
  if (static_cast<std::int64_t>(Result) < 0) {
    return Result;
  }
  if (!CopyToGuest(GuestArgument, &Attributes, sizeof(Attributes))) {
    return ErrorResult(EFAULT);
  }
  return Result;
}

constexpr std::size_t Ext4LabelBytes = 17;

class ScopedFD {
public:
  explicit ScopedFD(int Descriptor) noexcept
    : Descriptor {Descriptor} {}
  ~ScopedFD() {
    const int SavedErrno = errno;
    if (Descriptor >= 0) {
      ::close(Descriptor);
    }
    errno = SavedErrno;
  }

  ScopedFD(const ScopedFD&) = delete;
  ScopedFD& operator=(const ScopedFD&) = delete;

  int get() const noexcept {
    return Descriptor;
  }

private:
  int Descriptor;
};

std::uint64_t InputFsLabel(std::uint32_t FD, std::uint32_t Command, std::uint64_t GuestArgument,
                           std::size_t BytesToRead) noexcept {
  std::array<char, FSLABEL_MAX> Label {};
  const bool CopyFailed = !CopyFromGuest(Label.data(), GuestArgument, BytesToRead);
  const void* HostArgument = CopyFailed
                               ? reinterpret_cast<const void*>(std::numeric_limits<std::uintptr_t>::max())
                               : Label.data();

  return RunIoctl(FD, Command, HostArgument);
}

std::uint64_t OutputFsLabel(std::uint32_t FD, std::uint32_t Command, std::uint64_t GuestArgument,
                            std::size_t BytesToWrite) noexcept {
  std::array<char, FSLABEL_MAX> Label {};
  const std::uint64_t Result = RunIoctl(FD, Command, Label.data());
  if (static_cast<std::int64_t>(Result) < 0) {
    return Result;
  }
  if (!CopyToGuest(GuestArgument, Label.data(), BytesToWrite)) {
    return ErrorResult(EFAULT);
  }
  return Result;
}

std::uint64_t OutputExfatFsLabel(std::uint32_t FD, std::uint32_t Command, std::uint64_t GuestArgument) noexcept {
  std::array<char, FSLABEL_MAX> Label {};
  const std::uint64_t Result = RunIoctl(FD, Command, Label.data());
  if (static_cast<std::int64_t>(Result) < 0) {
    return Result;
  }

  // exFAT writes the encoded label followed by its NUL byte. The kernel's
  // conversion returns the encoded byte count, which is recovered from the
  // zero-initialized staging buffer without imposing UTF-8 assumptions here.
  std::size_t BytesToWrite = 0;
  while (BytesToWrite < Label.size() && Label[BytesToWrite] != '\0') {
    ++BytesToWrite;
  }
  if (BytesToWrite < Label.size()) {
    ++BytesToWrite;
  }
  if (!CopyToGuest(GuestArgument, Label.data(), BytesToWrite)) {
    return ErrorResult(EFAULT);
  }
  return Result;
}

std::uint64_t OutputBtrfsFsLabel(std::uint32_t FD, std::uint32_t Command, std::uint64_t GuestArgument) noexcept {
  std::array<char, FSLABEL_MAX> Label {};
  const std::uint64_t Result = RunIoctl(FD, Command, Label.data());
  if (static_cast<std::int64_t>(Result) < 0) {
    return Result;
  }

  std::size_t Length = 0;
  while (Length < Label.size() && Label[Length] != '\0') {
    ++Length;
  }
  // btrfs copies strnlen(label, BTRFS_LABEL_SIZE) bytes and backs off one
  // byte when the on-disk label contains no NUL in that fixed-size field.
  if (Length == Label.size()) {
    --Length;
  }
  if (!CopyToGuest(GuestArgument, Label.data(), Length)) {
    return ErrorResult(EFAULT);
  }
  return Result;
}

std::uint64_t GuestFsLabel(std::uint32_t FD, std::uint32_t Command, std::uint64_t GuestArgument) noexcept {
  if (static_cast<std::int32_t>(FD) < 0) {
    return ErrorResult(EBADF);
  }
  errno = 0;
  const int Duplicate = ::fcntl(static_cast<int>(FD), F_DUPFD_CLOEXEC, 0);
  if (Duplicate == -1) {
    return HostIoctlError();
  }
  const ScopedFD StableFD {Duplicate};

  struct statfs FilesystemStatus {};
  errno = 0;
  if (::fstatfs(StableFD.get(), &FilesystemStatus) != 0) {
    return HostIoctlError();
  }

  switch (static_cast<unsigned long>(FilesystemStatus.f_type)) {
  case EXT4_SUPER_MAGIC:
    if (Command == FS_IOC_GETFSLABEL) {
      return OutputFsLabel(static_cast<std::uint32_t>(StableFD.get()), Command, GuestArgument, Ext4LabelBytes);
    }
    return InputFsLabel(static_cast<std::uint32_t>(StableFD.get()), Command, GuestArgument, Ext4LabelBytes);
  case BTRFS_SUPER_MAGIC:
    if (Command == FS_IOC_GETFSLABEL) {
      return OutputBtrfsFsLabel(static_cast<std::uint32_t>(StableFD.get()), Command, GuestArgument);
    }
    return InputFsLabel(static_cast<std::uint32_t>(StableFD.get()), Command, GuestArgument, FSLABEL_MAX);
  case EXFAT_SUPER_MAGIC:
    if (Command == FS_IOC_GETFSLABEL) {
      return OutputExfatFsLabel(static_cast<std::uint32_t>(StableFD.get()), Command, GuestArgument);
    }
    return InputFsLabel(static_cast<std::uint32_t>(StableFD.get()), Command, GuestArgument, FSLABEL_MAX);
  default:
    if (Command == FS_IOC_GETFSLABEL) {
      // A read-only probe preserves the filesystem's real unsupported or
      // permission error. Do not guess how many guest bytes it may write.
      std::array<char, FSLABEL_MAX> Label {};
      const std::uint64_t Result = RunIoctl(static_cast<std::uint32_t>(StableFD.get()), Command, Label.data());
      return static_cast<std::int64_t>(Result) < 0 ? Result : ErrorResult(EOPNOTSUPP);
    }
    // Unknown filesystem implementations may successfully mutate state after
    // reading a filesystem-specific number of bytes; never probe SET on them.
    return ErrorResult(EOPNOTSUPP);
  }
}

std::uint64_t GuestFileFlags(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD, std::uint32_t Command,
                             std::uint64_t GuestArgument) noexcept {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  switch (Command) {
  case FS_IOC_GETFLAGS:
  case FS_IOC_GETVERSION:
    return Output32(FD, Command, GuestArgument);
  case FS_IOC_SETFLAGS:
  case FS_IOC_SETVERSION:
    return Input32(FD, Command, GuestArgument);
  case FS_IOC_FSGETXATTR:
    return OutputFsxattr(FD, Command, GuestArgument);
  case FS_IOC_FSSETXATTR:
    return InputFsxattr(FD, Command, GuestArgument);
  case FS_IOC_GETFSLABEL:
  case FS_IOC_SETFSLABEL:
    return GuestFsLabel(FD, Command, GuestArgument);
  default:
    return ErrorResult(ENOTTY);
  }
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFileFlags64(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD,
                        std::uint32_t Command, std::uint64_t GuestArgument) {
  return GuestFileFlags(Frame, FD, Command, GuestArgument);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFileFlags32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD,
                        std::uint32_t Command, std::uint32_t GuestArgument) {
  std::uint32_t HostCommand {};
  switch (Command) {
  case 0x80046601: HostCommand = FS_IOC_GETFLAGS; break;
  case 0x40046602: HostCommand = FS_IOC_SETFLAGS; break;
  case 0x80047601: HostCommand = FS_IOC_GETVERSION; break;
  case 0x40047602: HostCommand = FS_IOC_SETVERSION; break;
  case FS_IOC_FSGETXATTR:
  case FS_IOC_FSSETXATTR:
  case FS_IOC_GETFSLABEL:
  case FS_IOC_SETFSLABEL: HostCommand = Command; break;
  default: return ErrorResult(ENOTTY);
  }
  // The compat long commands are translated above. All payload copies remain
  // the existing owned 4-byte, 28-byte, or 256-byte paths.
  return GuestFileFlags(Frame, FD, HostCommand, static_cast<std::uint64_t>(GuestArgument));
}
