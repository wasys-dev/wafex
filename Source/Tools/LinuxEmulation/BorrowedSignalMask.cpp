// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/BorrowedSignalMask.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <cerrno>
#include <cstdint>
#include <limits>

namespace FEX::HLE {

std::uint64_t WasmBorrowedSignalMask(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t& LogicalMask, int How,
                                   std::uint64_t GuestSet, std::uint64_t GuestOldSet, std::uint64_t SetSize) {
  // Linux x86-64 kernel sigset_t is eight bytes, independent of libc's type.
  if (SetSize != sizeof(std::uint64_t)) {
    return static_cast<std::uint64_t>(-EINVAL);
  }
  if (!Frame) {
    return static_cast<std::uint64_t>(-EFAULT);
  }
  if (GuestSet == 0 && GuestOldSet == 0) {
    return 0;
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  const std::uint64_t OldMask = LogicalMask;
  if (GuestSet != 0) {
    std::uint64_t Set;
    if (GuestSet > std::numeric_limits<std::uintptr_t>::max() - sizeof(Set) ||
        Wasm64CopyFromUser(&Set, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestSet)), sizeof(Set)) != 0) {
      return static_cast<std::uint64_t>(-EFAULT);
    }
    // These are x86 Linux UAPI signal numbers, not host libc signal constants.
    constexpr std::uint64_t Unblockable = (1ULL << (9 - 1)) | (1ULL << (19 - 1));
    Set &= ~Unblockable;
    switch (How) {
    case 0: // SIG_BLOCK
      LogicalMask = (OldMask | Set) & ~Unblockable;
      break;
    case 1: // SIG_UNBLOCK
      LogicalMask = (OldMask & ~Set) & ~Unblockable;
      break;
    case 2: // SIG_SETMASK
      LogicalMask = Set;
      break;
    default:
      return static_cast<std::uint64_t>(-EINVAL);
    }
  }
  // Linux publishes the new mask before attempting the oldset copy. A failed
  // output copy therefore must not roll back the successful mask operation.
  if (GuestOldSet != 0 &&
      (GuestOldSet > std::numeric_limits<std::uintptr_t>::max() - sizeof(OldMask) ||
       Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOldSet)), &OldMask, sizeof(OldMask)) != 0)) {
    return static_cast<std::uint64_t>(-EFAULT);
  }
  return 0;
}

} // namespace FEX::HLE
