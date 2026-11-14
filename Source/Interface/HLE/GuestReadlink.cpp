// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestReadlink.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestPath.h"
#include "FEXWasm/UserMemory.h"

#include "LinuxSyscalls/FileManagement.h"

#include <bit>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <linux/limits.h>
#include <new>
#include <stdexcept>
#include <vector>

namespace FEX::HLE {
namespace {
uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}
} // namespace

uint64_t FEXWasmReadlink(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int DirFD, uint64_t GuestPath,
                         uint64_t GuestBuffer, uint32_t BufferSizeBits, bool IsAt) {
  if (Frame == nullptr || Manager == nullptr) {
    return ErrorResult(EFAULT);
  }

  const int32_t BufferSize = std::bit_cast<int32_t>(BufferSizeBits);
  if (BufferSize <= 0) {
    return ErrorResult(EINVAL);
  }

  char HostPath[PATH_MAX];
  const int PathError = FEXWasmCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  const auto Amount = static_cast<std::size_t>(BufferSize);
  // Start with a bounded buffer even when the guest supplies a huge bufsiz.
  // Some proc magic links and emulated links need not obey ordinary symlink
  // storage limits, so retry only when the result filled the current buffer.
  std::size_t HostCapacity = Amount < PATH_MAX ? Amount : PATH_MAX;
  std::vector<char> Buffer;
  try {
    Buffer.resize(HostCapacity);
  } catch (const std::bad_alloc&) {
    return ErrorResult(ENOMEM);
  } catch (const std::length_error&) {
    return ErrorResult(EOVERFLOW);
  }

  uint64_t HostResult {};
  for (;;) {
    errno = 0;
    HostResult = IsAt ? Manager->Readlinkat(DirFD, HostPath, Buffer.data(), HostCapacity)
                      : Manager->Readlink(HostPath, Buffer.data(), HostCapacity);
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
      Buffer.resize(NextCapacity);
    } catch (const std::bad_alloc&) {
      return ErrorResult(ENOMEM);
    } catch (const std::length_error&) {
      return ErrorResult(EOVERFLOW);
    }
    HostCapacity = NextCapacity;
  }

  if (HostResult == 0) {
    return 0;
  }
  if (GuestBuffer > std::numeric_limits<uintptr_t>::max()) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
  const int CopyError = FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestBuffer)), Buffer.data(),
                                          static_cast<std::size_t>(HostResult));
  if (CopyError != 0) {
    return ErrorResult(EFAULT);
  }
  return HostResult;
}
} // namespace FEX::HLE
