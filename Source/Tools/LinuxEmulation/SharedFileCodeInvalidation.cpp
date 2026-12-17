// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/SharedFileCodeInvalidation.h"

#include "Interface/Core/Runtime/GuestBacking.h"

#include "LinuxSyscalls/Syscalls.h"

#include <algorithm>
#include <cerrno>
#include <limits>
#include <new>
#include <stdexcept>

namespace FEX::HLE {
int CollectSharedFileCodeInvalidationRanges(std::span<const FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings, std::uint64_t Device,
                                            std::uint64_t Inode, std::uint64_t FileOffset, std::uint64_t Length,
                                            std::vector<SharedFileCodeInvalidationRange>& Output) noexcept {
  Output.clear();
  if (Length == 0) {
    return 0;
  }
  if (Length > std::numeric_limits<std::uint64_t>::max() - FileOffset) {
    return -EOVERFLOW;
  }
  if (Mappings.empty()) {
    return 0;
  }
  const std::uint64_t FileEnd = FileOffset + Length;

  try {
    Output.reserve(Mappings.size());
  } catch (const std::bad_alloc&) {
    return -ENOMEM;
  } catch (const std::length_error&) {
    return -ENOMEM;
  }

  for (const auto& Mapping : Mappings) {
    if (!Mapping.Shared || Mapping.BusError || (Mapping.Protection & FEXCore::CPU::WasmGuestAddressSpace::Execute) == 0 || !Mapping.FileSource ||
        !Mapping.FileSource->IsRegularFile() || Mapping.FileSource->GetDevice() != Device || Mapping.FileSource->GetInode() != Inode) {
      continue;
    }
    if (Mapping.Length > std::numeric_limits<std::uint64_t>::max() - Mapping.Base ||
        Mapping.Length > std::numeric_limits<std::uint64_t>::max() - Mapping.FileOffset) {
      return -EOVERFLOW;
    }

    const std::uint64_t MappingFileEnd = Mapping.FileOffset + Mapping.Length;
    const std::uint64_t OverlapBegin = std::max(FileOffset, Mapping.FileOffset);
    const std::uint64_t OverlapEnd = std::min(FileEnd, MappingFileEnd);
    if (OverlapBegin >= OverlapEnd) {
      continue;
    }
    const std::uint64_t GuestOffset = OverlapBegin - Mapping.FileOffset;
    const std::uint64_t GuestLength = OverlapEnd - OverlapBegin;
    if (GuestOffset > std::numeric_limits<std::uint64_t>::max() - Mapping.Base ||
        GuestLength > std::numeric_limits<std::uint64_t>::max() - (Mapping.Base + GuestOffset)) {
      return -EOVERFLOW;
    }

    try {
      Output.push_back({Mapping.Base + GuestOffset, GuestLength, OverlapBegin - FileOffset});
    } catch (const std::bad_alloc&) {
      Output.clear();
      return -ENOMEM;
    } catch (const std::length_error&) {
      Output.clear();
      return -ENOMEM;
    }
  }
  return 0;
}

void InvalidateSharedFileCodeRanges(SyscallHandler* Handler, FEXCore::Core::InternalThreadState* Thread,
                                    std::span<const SharedFileCodeInvalidationRange> Ranges, std::uint64_t ActualLength) {
  if (Handler == nullptr || Thread == nullptr || ActualLength == 0) {
    return;
  }

  const int SavedErrno = errno;
  for (const auto& Range : Ranges) {
    if (Range.RelativeFileOffset >= ActualLength) {
      continue;
    }
    const std::uint64_t Length = std::min(Range.Length, ActualLength - Range.RelativeFileOffset);
    if (Length != 0) {
      Handler->InvalidateCodeRangeIfNecessary(Thread, Range.GuestBase, Length, false);
    }
  }
  errno = SavedErrno;
}
} // namespace FEX::HLE
