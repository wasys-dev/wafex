// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestOpenAt2.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Tools/LinuxEmulation/GuestProcMaps.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/FileManagement.h"
#include "LinuxSyscalls/Syscalls.h"
#include "Tools/LinuxEmulation/GuestOpenFlags.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <linux/limits.h>

namespace FEX::HLE {
namespace {
constexpr std::size_t OpenHowMinimumSize = 24;
constexpr std::size_t CopyChunkSize = 128;
constexpr std::uint64_t X86GuestPageSize = 4096;

static_assert(sizeof(open_how) == OpenHowMinimumSize);
static_assert(offsetof(open_how, flags) == 0);
static_assert(offsetof(open_how, mode) == 8);
static_assert(offsetof(open_how, resolve) == 16);
static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(long) == sizeof(std::uint64_t));

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

bool AddGuestOffset(std::uint64_t Base, std::size_t Offset, std::uint64_t* Result) noexcept {
  if (Offset > std::numeric_limits<std::uint64_t>::max() - Base) {
    return false;
  }
  *Result = Base + Offset;
  return true;
}

int CheckZeroedExtension(std::uint64_t GuestAddress, std::size_t Size) noexcept {
  if (GuestAddress >= SyscallHandler::TASK_MAX_64BIT || Size > SyscallHandler::TASK_MAX_64BIT - GuestAddress) {
    return EFAULT;
  }

  std::array<std::uint8_t, CopyChunkSize> Buffer {};
  std::size_t Offset {};

  while (Offset < Size) {
    const std::size_t Chunk = std::min(Buffer.size(), Size - Offset);
    std::uint64_t CurrentAddress {};
    if (!AddGuestOffset(GuestAddress, Offset, &CurrentAddress)) {
      return EFAULT;
    }

    if (Wasm64CopyFromUser(Buffer.data(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(CurrentAddress)), Chunk) == 0) {
      const auto FirstNonZero = std::find_if(Buffer.begin(), Buffer.begin() + Chunk, [](std::uint8_t Value) { return Value != 0; });
      if (FirstNonZero != Buffer.begin() + Chunk) {
        return E2BIG;
      }
      Offset += Chunk;
      continue;
    }

    // copy_struct_from_user's tail check stops at the first non-zero byte, even
    // if a later byte in the same buffer is inaccessible. Resolve a failed
    // bulk read byte-by-byte to preserve that E2BIG-versus-EFAULT ordering.
    for (std::size_t Index = 0; Index < Chunk; ++Index) {
      std::uint64_t ByteAddress {};
      if (!AddGuestOffset(CurrentAddress, Index, &ByteAddress)) {
        return EFAULT;
      }
      std::uint8_t Value {};
      if (Wasm64CopyFromUser(&Value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(ByteAddress)), sizeof(Value)) != 0) {
        return EFAULT;
      }
      if (Value != 0) {
        return E2BIG;
      }
    }
    Offset += Chunk;
  }

  return 0;
}
} // namespace

std::uint64_t WafexGuestOpenAt2(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, std::int32_t DirFD,
                                 std::uint64_t GuestPath, std::uint64_t GuestHow, std::uint64_t Size) {
  if (Frame == nullptr || Manager == nullptr) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};

  // Keep the same ordering as the pinned Linux openat2 entry point: validate
  // the ABI size before reading either userspace pointer.
  if (Size < OpenHowMinimumSize) {
    return ErrorResult(EINVAL);
  }
  if (Size > X86GuestPageSize) {
    return ErrorResult(E2BIG);
  }

  open_how HostHow {};
  if (Size > sizeof(HostHow)) {
    std::uint64_t ExtensionAddress {};
    if (!AddGuestOffset(GuestHow, sizeof(HostHow), &ExtensionAddress)) {
      return ErrorResult(EFAULT);
    }
    const int ExtensionError = CheckZeroedExtension(ExtensionAddress, static_cast<std::size_t>(Size - sizeof(HostHow)));
    if (ExtensionError != 0) {
      return ErrorResult(ExtensionError);
    }
  }

  if (GuestHow == 0 || GuestHow > std::numeric_limits<std::uint64_t>::max() - sizeof(HostHow) ||
      Wasm64CopyFromUser(&HostHow, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestHow)), sizeof(HostHow)) != 0) {
    return ErrorResult(EFAULT);
  }

  // open_how::flags is 64-bit even though every currently defined Linux open
  // flag is in the low word. Remap host-specific low-word bits while
  // preserving unknown upper bits for the kernel to reject with EINVAL.
  constexpr std::uint64_t OpenFlagsLowWord = 0xFFFF'FFFFULL;
  const std::uint64_t GuestFlags = HostHow.flags;
  HostHow.flags = (GuestFlags & ~OpenFlagsLowWord) |
                  static_cast<std::uint32_t>(FEX::HLE::RemapFromX86Flags(FEX::HLE::GuestOpenFlagsAsX86(Frame, static_cast<int>(GuestFlags & OpenFlagsLowWord))));

  const auto ValidateOpenHow = [&]() noexcept -> int {
    errno = 0;
    const long ValidationResult = ::syscall(SYSCALL_DEF(openat2), static_cast<long>(AT_FDCWD), -1L,
                                            static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostHow)),
                                            static_cast<long>(sizeof(HostHow)), 0L, 0L);
    if (ValidationResult >= 0) {
      ::close(static_cast<int>(ValidationResult));
      return EIO;
    }
    return errno != EFAULT ? (errno != 0 ? errno : EIO) : 0;
  };

  char HostPath[PATH_MAX];
  const int PathError = WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
  if (PathError != 0) {
    // Linux validates open_how before copying the pathname. Defer the extra
    // validation syscall to the path-copy failure path to preserve
    // EINVAL-before-EFAULT ordering without doubling normal openat2 syscalls.
    if (const int HowError = ValidateOpenHow(); HowError != 0) {
      return ErrorResult(HowError);
    }
    return ErrorResult(PathError);
  }

  // Keep resolve-aware lookup in FileManager. The synthetic maps snapshot is
  // only eligible for ordinary path resolution after open_how validation and
  // guest pathname capture have completed.
  if (HostHow.resolve == 0) {
    if (std::strstr(HostPath, "maps") != nullptr) {
      if (const int HowError = ValidateOpenHow(); HowError != 0) {
        return ErrorResult(HowError);
      }
    }
    std::uint64_t MapsResult {};
    if (WafexTryOpenGuestProcMapsAt(Frame, DirFD, HostPath, HostHow.flags, MapsResult)) {
      return MapsResult;
    }
  }

  // The extension was checked and contains only zeroes. Passing the known
  // structure size avoids asking the host kernel to read past this owned copy.
  const std::uint64_t Result = Manager->Openat2(DirFD, HostPath, &HostHow, sizeof(HostHow));
  if (Result == static_cast<std::uint64_t>(-1)) {
    const int HostError = errno;
    return ErrorResult(HostError != 0 ? HostError : EIO);
  }
  return Result;
}
} // namespace FEX::HLE
