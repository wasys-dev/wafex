// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestResidency.h"

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace {
constexpr std::uint64_t GuestPageSize = 4096;
constexpr std::uint64_t GuestPageMask = GuestPageSize - 1;
constexpr std::uint64_t GuestTaskAddressLimit = std::uint64_t {1} << 48;
constexpr std::size_t StatusChunkSize = 4096;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

bool IsWithinGuestTask(std::uint64_t Address, std::uint64_t Size) noexcept {
  return Address <= GuestTaskAddressLimit && Size <= GuestTaskAddressLimit - Address;
}

std::uint64_t GetPageCount(std::uint64_t Length) noexcept {
  return Length / GuestPageSize + static_cast<std::uint64_t>((Length & GuestPageMask) != 0);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestMincore64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, std::uint64_t Length, std::uint64_t VectorAddress) {
  if ((Address & GuestPageMask) != 0) {
    return ErrorResult(EINVAL);
  }
  if (!IsWithinGuestTask(Address, Length)) {
    return ErrorResult(ENOMEM);
  }

  const std::uint64_t Pages = GetPageCount(Length);
  // Linux checks the vector's numeric user range before walking guest VMAs,
  // but the actual write is still performed after each mapped range is read.
  if (!IsWithinGuestTask(VectorAddress, Pages)) {
    return ErrorResult(EFAULT);
  }
  if (Pages == 0) {
    return 0;
  }
  if (Frame == nullptr || Frame->WasmAddressSpace == nullptr) {
    return ErrorResult(ENOMEM);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings;
  const int CaptureResult = Frame->WasmAddressSpace->CaptureMappings(Mappings);
  if (CaptureResult != 0) {
    return ErrorResult(CaptureResult == -ENOMEM ? ENOMEM : EIO);
  }

  // The x86 kernel fills one PAGE_SIZE-sized status vector at a time. Keeping
  // the same bound avoids allocating a vector proportional to guest length.
  std::array<std::uint8_t, StatusChunkSize> Status {};
  std::size_t MappingIndex {};
  std::uint64_t PagesCompleted {};

  while (PagesCompleted < Pages) {
    const std::uint64_t ChunkPages = std::min<std::uint64_t>(Status.size(), Pages - PagesCompleted);
    std::uint64_t ChunkPagesReady {};
    bool FoundHole {};

    while (ChunkPagesReady < ChunkPages) {
      const std::uint64_t GuestPage = Address + ((PagesCompleted + ChunkPagesReady) * GuestPageSize);
      while (MappingIndex < Mappings.size()) {
        const auto& Mapping = Mappings[MappingIndex];
        if (Mapping.Length > std::numeric_limits<std::uint64_t>::max() - Mapping.Base) {
          return ErrorResult(EIO);
        }
        if (Mapping.Base + Mapping.Length <= GuestPage) {
          ++MappingIndex;
        } else {
          break;
        }
      }

      if (MappingIndex == Mappings.size() || Mappings[MappingIndex].Base > GuestPage) {
        FoundHole = true;
        break;
      }

      const auto& Mapping = Mappings[MappingIndex];
      const std::uint64_t MappingEnd = Mapping.Base + Mapping.Length;
      if (MappingEnd <= GuestPage) {
        FoundHole = true;
        break;
      }

      // Every non-BusError page in this private address space has an eagerly
      // materialized backing. BusError pages represent the file range beyond
      // its accessible EOF and therefore cannot be resident.
      const std::uint8_t Residency = Mapping.BusError ? 0 : 1;
      const std::uint64_t MappedPages = (MappingEnd - GuestPage) / GuestPageSize;
      if (MappedPages == 0) {
        FoundHole = true;
        break;
      }
      const std::uint64_t PagesToFill = std::min(MappedPages, ChunkPages - ChunkPagesReady);
      std::fill_n(Status.begin() + static_cast<std::ptrdiff_t>(ChunkPagesReady), static_cast<std::size_t>(PagesToFill), Residency);
      ChunkPagesReady += PagesToFill;
    }

    if (ChunkPagesReady != 0) {
      const std::uint64_t VectorChunkAddress = VectorAddress + PagesCompleted;
      const std::size_t Remaining = Wasm64CopyToUserPartial(reinterpret_cast<void*>(static_cast<std::uintptr_t>(VectorChunkAddress)),
                                                             Status.data(), static_cast<std::size_t>(ChunkPagesReady));
      if (Remaining != 0) {
        return ErrorResult(EFAULT);
      }
      PagesCompleted += ChunkPagesReady;
    }

    // Linux copies each preceding VMA's statuses before reporting a later
    // unmapped hole. A vector fault during that prefix takes precedence.
    if (FoundHole) {
      return ErrorResult(ENOMEM);
    }
  }

  return 0;
}

