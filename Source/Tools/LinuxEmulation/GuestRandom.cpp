// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestRandom.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/GuestArch.h>
#include <FEXCore/Debug/InternalThreadState.h>

#include "Interface/Core/OpcodeDispatcher.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sys/random.h>

namespace {
constexpr std::size_t MaxGuestRandomSize = 64 * 1024;
constexpr std::uint64_t GuestPageSize = 4096;
constexpr std::uint64_t GuestMaxRWCount = static_cast<std::uint64_t>(INT_MAX) & ~(GuestPageSize - 1);
static_assert(sizeof(std::uintptr_t) == sizeof(std::uint64_t));

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

// Non-x86 guests use an architecture frontend instead of the x86 opcode dispatcher.
bool GuestPointerWidth(FEXCore::Core::CpuStateFrame* Frame, bool& Is64Bit) noexcept {
  if (!Frame->Thread) return false;
  switch (static_cast<FEXCore::GuestArch>(Frame->State.GuestExt.GuestArchTag)) {
  case FEXCore::GuestArch::Arm64:
  case FEXCore::GuestArch::RiscV64:
    Is64Bit = true;
    return true;
  case FEXCore::GuestArch::Arm32:
  case FEXCore::GuestArch::RiscV32:
    Is64Bit = false;
    return true;
  default:
    if (!Frame->Thread->OpDispatcher) return false;
    Is64Bit = Frame->Thread->OpDispatcher->GetGPROpSize() == FEXCore::IR::OpSize::i64Bit;
    return true;
  }
}

bool IsNumericallyValidGuestRange(std::uint64_t Address, std::uint64_t Length) noexcept {
  // Match the shared user-copy boundary without coupling this backend helper
  // to the LinuxEmulation implementation headers.
  constexpr std::uint64_t TaskAddressLimit = std::uint64_t {1} << 48;
  return Address <= TaskAddressLimit && Length <= TaskAddressLimit - Address;
}

std::uint64_t GetrandomZeroLength(std::uint32_t Flags) noexcept {
  std::byte ValidationBuffer {};
  errno = 0;
  const ssize_t Result = ::getrandom(&ValidationBuffer, 0, Flags);
  if (Result < 0) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestGetrandom(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, uint64_t Length,
                                                                 uint32_t Flags) {
  if (Frame == nullptr) {
    if (Length == 0) {
      // Preserve the host syscall's zero-length flag validation without
      // touching the guest address or consuming random data.
      return GetrandomZeroLength(Flags);
    }
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  bool Guest64Bit {};
  if (!GuestPointerWidth(Frame, Guest64Bit)) {
    if (Length == 0) {
      return GetrandomZeroLength(Flags);
    }
    return ErrorResult(EFAULT);
  }

  if (!Guest64Bit) {
    // x32 syscall arguments use the guest's 32-bit size_t and pointer ABI.
    Address = static_cast<std::uint32_t>(Address);
    Length = static_cast<std::uint32_t>(Length);
  }
  if (Length == 0) {
    // Preserve zero-length flag validation without touching guest memory.
    return GetrandomZeroLength(Flags);
  }

  std::array<std::byte, MaxGuestRandomSize> BounceBuffer;
  const std::size_t Amount = Length > BounceBuffer.size() ? BounceBuffer.size() : static_cast<std::size_t>(Length);

  // The host call validates flags and RNG readiness before the guest kernel's
  // numeric access_ok check. It also returns a bounded result without ever
  // receiving a guest pointer. This can consume random bytes before a later
  // numeric guest-range failure, which cannot be rolled back by this adapter.
  errno = 0;
  const ssize_t Result = ::getrandom(BounceBuffer.data(), Amount, Flags);
  if (Result < 0) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  if (Result == 0) {
    // A nonzero getrandom request with no copied data is an EFAULT in the
    // guest kernel's get_random_bytes_user path.
    return ErrorResult(EFAULT);
  }
  if (static_cast<std::uint64_t>(Result) > Amount) {
    return ErrorResult(EIO);
  }

  if (Address == 0 || Address > std::numeric_limits<std::uintptr_t>::max() ||
      !IsNumericallyValidGuestRange(Address, std::min<std::uint64_t>(Length, GuestMaxRWCount))) {
    return ErrorResult(EFAULT);
  }

  const auto ResultSize = static_cast<std::size_t>(Result);
  const std::size_t NotCopied = Wasm64CopyToUserPartial(
    reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), BounceBuffer.data(), ResultSize);
  if (NotCopied > ResultSize) {
    return ErrorResult(EIO);
  }
  const std::size_t Copied = ResultSize - NotCopied;
  if (Copied == 0) {
    return ErrorResult(EFAULT);
  }
  return static_cast<uint64_t>(Copied);
}
