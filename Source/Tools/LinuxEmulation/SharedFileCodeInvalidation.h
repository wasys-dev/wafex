// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Runtime/GuestAddressSpace.h"

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>
#include <span>
#include <vector>

namespace FEXCore::Core {
struct InternalThreadState;
}

namespace FEX::HLE {
class SyscallHandler;

struct SharedFileCodeInvalidationRange {
  std::uint64_t GuestBase;
  std::uint64_t Length;
  // Offset of this mapped overlap from the file range used to collect it.
  std::uint64_t RelativeFileOffset;
};

// Call while mapping lifecycle changes are serialized. The caller must collect
// these ranges before mutating the host file so allocation failure is harmless.
FEX_DEFAULT_VISIBILITY int CollectSharedFileCodeInvalidationRanges(
  std::span<const FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings, std::uint64_t Device, std::uint64_t Inode,
  std::uint64_t FileOffset, std::uint64_t Length, std::vector<SharedFileCodeInvalidationRange>& Output) noexcept;

// Call only after VMA and guest-memory guards have been released. ActualLength
// lets short writes invalidate only the bytes the host syscall changed.
FEX_DEFAULT_VISIBILITY void InvalidateSharedFileCodeRanges(SyscallHandler* Handler, FEXCore::Core::InternalThreadState* Thread,
                                                           std::span<const SharedFileCodeInvalidationRange> Ranges,
                                                           std::uint64_t ActualLength);
} // namespace FEX::HLE
