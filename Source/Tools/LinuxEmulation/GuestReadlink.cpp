// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestReadlink.h"

#include "Tools/LinuxEmulation/GuestExecFilename.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/FileManagement.h"

#include <array>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <cstdint>
#include <limits>
#include <linux/limits.h>
#include <new>
#include <stdexcept>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace FEX::HLE {
namespace {
uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

bool IsProcExeAlias(std::string_view Path, bool IsAt, int DirFD) {
  if (Path.empty()) {
    return false;
  }

  if (Path.starts_with('/')) {
    if (!Path.starts_with("/proc/")) {
      return false;
    }
    if (Path == "/proc/self/exe" || Path == "/proc/thread-self/exe") {
      return true;
    }
    if (!Path.ends_with("/exe")) {
      return false;
    }
    char PidExe[50];
    std::snprintf(PidExe, sizeof(PidExe), "/proc/%d/exe", getpid());
    return Path == PidExe;
  }

  if (!IsAt || DirFD < 0) {
    return false;
  }

  // Match the same literal dirfd path join as FileManager::Readlinkat.
  char FDName[64];
  std::snprintf(FDName, sizeof(FDName), "/proc/self/fd/%d", DirFD);
  char Directory[PATH_MAX];
  const ssize_t Length = readlink(FDName, Directory, sizeof(Directory));
  if (Length <= 0 || static_cast<std::size_t>(Length) == sizeof(Directory)) {
    return false;
  }
  const std::string_view Base {Directory, static_cast<std::size_t>(Length)};
  if (!Base.starts_with("/proc")) {
    return false;
  }

  char PidExe[50];
  std::snprintf(PidExe, sizeof(PidExe), "/proc/%d/exe", getpid());
  const std::array<std::string_view, 3> Aliases {"/proc/self/exe", "/proc/thread-self/exe", PidExe};
  for (auto Alias : Aliases) {
    if (Alias.size() > Base.size() && Alias.starts_with(Base) && Alias[Base.size()] == '/' &&
        Alias.substr(Base.size() + 1) == Path) {
      return true;
    }
  }
  return false;
}

uint64_t CopyReadlinkResult(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestBuffer, std::string_view Result) {
  if (Result.empty()) {
    return 0;
  }
  constexpr uint64_t MaxAddress = static_cast<uint64_t>(std::numeric_limits<uintptr_t>::max());
  if (GuestBuffer == 0 || GuestBuffer > MaxAddress || Result.size() > MaxAddress - GuestBuffer) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
  const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestBuffer)), Result.data(), Result.size());
  return CopyError == 0 ? Result.size() : ErrorResult(EFAULT);
}
} // namespace

uint64_t WafexReadlink(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int DirFD, uint64_t GuestPath,
                         uint64_t GuestBuffer, uint32_t BufferSizeBits, bool IsAt) {
  if (Frame == nullptr || Manager == nullptr) {
    return ErrorResult(EFAULT);
  }

  const int32_t BufferSize = std::bit_cast<int32_t>(BufferSizeBits);
  if (BufferSize <= 0) {
    return ErrorResult(EINVAL);
  }

  char HostPath[PATH_MAX];
  const int PathError = WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  const auto Amount = static_cast<std::size_t>(BufferSize);
  const auto ProcExe = WasmGuestProcExePath();
  if (!ProcExe.empty() && IsProcExeAlias(HostPath, IsAt, DirFD)) {
    return CopyReadlinkResult(Frame, GuestBuffer, ProcExe.substr(0, Amount));
  }
  // Start with a bounded stack buffer even when the guest supplies a huge
  // bufsiz. Some proc magic links and emulated links need not obey ordinary
  // symlink storage limits, so spill to heap and retry only when the result
  // filled the current buffer.
  std::size_t HostCapacity = Amount < PATH_MAX ? Amount : PATH_MAX;
  char StackBuffer[PATH_MAX];
  std::vector<char> HeapBuffer;
  char* ActiveBuffer = StackBuffer;

  uint64_t HostResult {};
  for (;;) {
    errno = 0;
    HostResult = IsAt ? Manager->Readlinkat(DirFD, HostPath, ActiveBuffer, HostCapacity)
                      : Manager->Readlink(HostPath, ActiveBuffer, HostCapacity);
    if (HostResult == static_cast<uint64_t>(-1)) {
      const int HostError = errno;
      return ErrorResult(HostError != 0 ? HostError : EIO);
    }
    if (HostResult > HostCapacity) {
      return ErrorResult(EIO);
    }
    if (HostResult < HostCapacity || HostCapacity == Amount) {
      break;
    }

    const std::size_t NextCapacity = HostCapacity > Amount / 2 ? Amount : HostCapacity * 2;
    if (NextCapacity <= HostCapacity) {
      return ErrorResult(EOVERFLOW);
    }
    try {
      HeapBuffer.resize(NextCapacity);
    } catch (const std::bad_alloc&) {
      return ErrorResult(ENOMEM);
    } catch (const std::length_error&) {
      return ErrorResult(EOVERFLOW);
    }
    ActiveBuffer = HeapBuffer.data();
    HostCapacity = NextCapacity;
  }

  return CopyReadlinkResult(Frame, GuestBuffer, {ActiveBuffer, static_cast<std::size_t>(HostResult)});
}
} // namespace FEX::HLE
