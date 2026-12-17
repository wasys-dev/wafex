// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestFilesystemContext.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Core/CoreState.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <fcntl.h>
#include <linux/mount.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
constexpr std::size_t X86GuestStringLimit = 4096;

static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(unsigned long) == sizeof(std::uint64_t));
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));

#if !defined(SYS_open_tree) || !defined(SYS_fsopen) || !defined(SYS_fspick)
#error "Wasm64 filesystem context support requires open_tree, fsopen and fspick syscalls"
#endif

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

long HostAddress(const void* Pointer) noexcept {
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(Pointer));
}

template<typename T>
T* InvalidHostPointer() noexcept {
  return reinterpret_cast<T*>(std::numeric_limits<std::uintptr_t>::max());
}

bool CopyFromGuest(void* HostBuffer, std::uint64_t GuestAddress, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress == 0 || GuestAddress > std::numeric_limits<std::uintptr_t>::max() ||
      Size - 1 > std::numeric_limits<std::uintptr_t>::max() - static_cast<std::uintptr_t>(GuestAddress)) {
    return false;
  }
  return Wasm64CopyFromUser(HostBuffer, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), Size) == 0;
}

enum class GuestStringResult {
  Terminated,
  Fault,
  TooLong,
};

struct GuestString {
  std::array<char, X86GuestStringLimit> Bytes {};
};

GuestStringResult CaptureGuestString(std::uint64_t GuestAddress, GuestString& Result) noexcept {
  for (std::size_t Index = 0; Index < Result.Bytes.size(); ++Index) {
    if (GuestAddress > std::numeric_limits<std::uint64_t>::max() - Index ||
        !CopyFromGuest(&Result.Bytes[Index], GuestAddress + Index, sizeof(Result.Bytes[Index]))) {
      return GuestStringResult::Fault;
    }
    if (Result.Bytes[Index] == '\0') {
      return GuestStringResult::Terminated;
    }
  }
  return GuestStringResult::TooLong;
}

const char* InvalidGuestStringPointer(GuestStringResult Result, const GuestString& String) noexcept {
  return Result == GuestStringResult::Fault ? InvalidHostPointer<const char>() : String.Bytes.data();
}

const char* EmulatedPathPointer(FEX::HLE::SyscallHandler* Handler, GuestStringResult Result, const GuestString& String, bool FollowSymlink,
                                fextl::string& EmulatedPath) {
  const char* Path = InvalidGuestStringPointer(Result, String);
  if (Result != GuestStringResult::Terminated || String.Bytes[0] != '/' || Handler == nullptr) {
    return Path;
  }

  EmulatedPath = Handler->FM.GetEmulatedPath(String.Bytes.data(), FollowSymlink);
  return EmulatedPath.empty() ? String.Bytes.data() : EmulatedPath.c_str();
}

std::uint64_t FinishSyscall(long Result) noexcept {
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestOpenTree64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirectoryFD, std::uint64_t GuestPath, std::uint32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  GuestString Path {};
  const auto PathResult = CaptureGuestString(GuestPath, Path);
  fextl::string EmulatedPath;
  const char* HostPath = EmulatedPathPointer(FEX::HLE::_SyscallHandler, PathResult, Path, (Flags & AT_SYMLINK_NOFOLLOW) == 0, EmulatedPath);

  errno = 0;
  return FinishSyscall(
    Wafex::HostSyscall(static_cast<long>(SYS_open_tree), static_cast<long>(DirectoryFD), HostAddress(HostPath),
                         static_cast<unsigned long>(Flags)));
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFsopen64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestFilesystemName, std::uint32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  GuestString FilesystemName {};
  const auto NameResult = CaptureGuestString(GuestFilesystemName, FilesystemName);
  const char* HostName = InvalidGuestStringPointer(NameResult, FilesystemName);

  // x86-64 strndup_user() examines at most its 4K PAGE_SIZE. A guest name
  // without a terminator in that range must still reach the host kernel's
  // strndup_user() path, whose PAGE_SIZE may be larger (for example 64K).
  // Supply a complete non-NUL buffer covering the host bound so the kernel
  // returns the same overlength error without reading past this allocation.
  using NameAllocation = std::unique_ptr<char, decltype(&std::free)>;
  NameAllocation NonTerminatedName {nullptr, &std::free};
  if (NameResult == GuestStringResult::TooLong) {
    static const long CachedHostPageSize = []() noexcept -> long {
      const long Value = ::sysconf(_SC_PAGESIZE);
      return Value > 0 ? Value : 0;
    }();
    const long HostPageSize = CachedHostPageSize > 0 ? CachedHostPageSize : ::sysconf(_SC_PAGESIZE);
    if (HostPageSize > 0 && static_cast<unsigned long>(HostPageSize) <= std::numeric_limits<std::size_t>::max()) {
      const std::size_t BufferSize = std::max<std::size_t>(X86GuestStringLimit, static_cast<std::size_t>(HostPageSize));
      NonTerminatedName.reset(static_cast<char*>(std::malloc(BufferSize)));
      if (NonTerminatedName) {
        std::memset(NonTerminatedName.get(), 'x', BufferSize);
        HostName = NonTerminatedName.get();
      } else {
        // Preserve kernel capability/flag validation order under host OOM.
        HostName = InvalidHostPointer<const char>();
      }
    } else {
      HostName = InvalidHostPointer<const char>();
    }
  }

  errno = 0;
  return FinishSyscall(Wafex::HostSyscall(static_cast<long>(SYS_fsopen), HostAddress(HostName), static_cast<unsigned long>(Flags)));
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFspick64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirectoryFD, std::uint64_t GuestPath, std::uint32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  GuestString Path {};
  const auto PathResult = CaptureGuestString(GuestPath, Path);
  fextl::string EmulatedPath;
  const char* HostPath = EmulatedPathPointer(FEX::HLE::_SyscallHandler, PathResult, Path, (Flags & FSPICK_SYMLINK_NOFOLLOW) == 0, EmulatedPath);

  errno = 0;
  return FinishSyscall(
    Wafex::HostSyscall(static_cast<long>(SYS_fspick), static_cast<long>(DirectoryFD), HostAddress(HostPath),
                         static_cast<unsigned long>(Flags)));
}
