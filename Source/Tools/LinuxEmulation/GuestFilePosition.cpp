// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestFilePosition.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <cerrno>
#include <cstdint>
#include <bit>
#include <sys/types.h>
#include <unistd.h>

static_assert(sizeof(long) == sizeof(std::uint64_t), "Wasm64 file-position ABI uses 64-bit machine words");
static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 file-position ABI uses 64-bit pointers");
static_assert(sizeof(off_t) == sizeof(std::int64_t), "Linux llseek offsets must be 64 bits");

namespace {
std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestLLseek32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD,
                                                                     std::uint32_t OffsetHigh, std::uint32_t OffsetLow,
                                                                     std::uint32_t GuestResult, std::uint32_t Whence) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  const auto HostFD = std::bit_cast<std::int32_t>(FD);
  if (HostFD < 0) {
    return ErrorResult(EBADF);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  const std::uint64_t OffsetBits = (static_cast<std::uint64_t>(OffsetHigh) << 32) | OffsetLow;
  const std::int64_t Offset = std::bit_cast<std::int64_t>(OffsetBits);
  errno = 0;
  const off_t Result = ::lseek(HostFD, static_cast<off_t>(Offset), std::bit_cast<std::int32_t>(Whence));
  if (Result == static_cast<off_t>(-1)) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }

  const std::int64_t GuestOffset = static_cast<std::int64_t>(Result);
  void* GuestOutput = reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestResult));
  if (GuestResult == 0 || Wasm64CopyToUser(GuestOutput, &GuestOffset, sizeof(GuestOffset)) != 0) {
    // Linux updates the open-file-description position before copying the
    // result to userspace; an EFAULT here does not roll that position back.
    return ErrorResult(EFAULT);
  }
  return 0;
}
