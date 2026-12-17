// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/FixedELFImage.h"

#include <FEXCore/Utils/TypeDefines.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <sys/types.h>
#include <unistd.h>
#include <utility>

namespace FEX::HLE {
namespace {
  constexpr uint64_t PageSize = FEXCore::Utils::FEX_PAGE_SIZE;
  constexpr uint64_t PageMask = PageSize - 1;

  [[nodiscard]] bool AlignUpToPage(uint64_t Value, uint64_t& Result) {
    const uint64_t Remainder = Value & PageMask;
    if (Remainder == 0) {
      Result = Value;
      return true;
    }

    const uint64_t Add = PageSize - Remainder;
    if (Value > std::numeric_limits<uint64_t>::max() - Add) {
      return false;
    }
    Result = Value + Add;
    return true;
  }

  [[nodiscard]] bool ReadExact(int FD, uintptr_t Destination, uint64_t FileOffset, uint64_t Size) {
    while (Size != 0) {
      const uint64_t MaxChunk = static_cast<uint64_t>(std::numeric_limits<ssize_t>::max());
      const size_t Chunk = static_cast<size_t>(std::min(Size, MaxChunk));
      const ssize_t Read = pread(FD, reinterpret_cast<void*>(Destination), Chunk, static_cast<off_t>(FileOffset));
      if (Read < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      if (Read == 0) {
        errno = EIO;
        return false;
      }

      const uint64_t BytesRead = static_cast<uint64_t>(Read);
      Destination += static_cast<uintptr_t>(BytesRead);
      FileOffset += BytesRead;
      Size -= BytesRead;
    }

    return true;
  }

  [[nodiscard]] uint32_t ProtectionFromFlags(Elf64_Word Flags) {
    uint32_t Protection = 0;
    if ((Flags & PF_R) != 0) {
      Protection |= FEXCore::CPU::WasmGuestAddressSpace::Read;
    }
    if ((Flags & PF_W) != 0) {
      Protection |= FEXCore::CPU::WasmGuestAddressSpace::Write;
    }
    if ((Flags & PF_X) != 0) {
      Protection |= FEXCore::CPU::WasmGuestAddressSpace::Execute;
    }
    return Protection;
  }
} // namespace

std::optional<WasmFixedELFImage> PrepareWasmFixedELFImage(int FD, std::span<const Elf64_Phdr> Headers, size_t BrkReserve, uint64_t LoadBias) {
  if (FD < 0 || Headers.empty()) {
    errno = EINVAL;
    return {};
  }
  if ((LoadBias & PageMask) != 0) {
    errno = EINVAL;
    return {};
  }
  if (LoadBias > std::numeric_limits<uintptr_t>::max()) {
    errno = EOVERFLOW;
    return {};
  }

  uint64_t MinPageVaddr = std::numeric_limits<uint64_t>::max();
  uint64_t MaxPageVaddr = 0;
  size_t LoadSegmentCount = 0;

  for (const Elf64_Phdr& Header : Headers) {
    if (Header.p_type != PT_LOAD) {
      continue;
    }

    if (Header.p_filesz > Header.p_memsz) {
      errno = ENOEXEC;
      return {};
    }
    if (Header.p_vaddr > std::numeric_limits<uint64_t>::max() - Header.p_memsz ||
        Header.p_offset > std::numeric_limits<uint64_t>::max() - Header.p_filesz) {
      errno = EOVERFLOW;
      return {};
    }
    const uint64_t SegmentEnd = Header.p_vaddr + Header.p_memsz;
    if (Header.p_vaddr > std::numeric_limits<uint64_t>::max() - LoadBias || SegmentEnd > std::numeric_limits<uint64_t>::max() - LoadBias) {
      errno = EOVERFLOW;
      return {};
    }
    if (Header.p_memsz > std::numeric_limits<size_t>::max() || Header.p_filesz > std::numeric_limits<size_t>::max()) {
      errno = EOVERFLOW;
      return {};
    }
    if (Header.p_filesz != 0 && (Header.p_offset & PageMask) != (Header.p_vaddr & PageMask)) {
      errno = ENOEXEC;
      return {};
    }
    if (Header.p_filesz != 0 && (Header.p_offset > static_cast<uint64_t>(std::numeric_limits<off_t>::max()) ||
                                 Header.p_filesz > static_cast<uint64_t>(std::numeric_limits<off_t>::max()) - Header.p_offset)) {
      errno = EOVERFLOW;
      return {};
    }
    if (Header.p_align > 1 &&
        ((Header.p_align & (Header.p_align - 1)) != 0 ||
         (Header.p_vaddr & (Header.p_align - 1)) != (Header.p_offset & (Header.p_align - 1)) || (LoadBias & (Header.p_align - 1)) != 0)) {
      errno = ENOEXEC;
      return {};
    }

    if (Header.p_memsz == 0) {
      continue;
    }
    if (Header.p_vaddr > std::numeric_limits<uintptr_t>::max()) {
      errno = EOVERFLOW;
      return {};
    }

    uint64_t PageEnd {};
    if (!AlignUpToPage(Header.p_vaddr + Header.p_memsz, PageEnd)) {
      errno = EOVERFLOW;
      return {};
    }
    const uint64_t PageStart = Header.p_vaddr & ~PageMask;
    if (PageEnd > std::numeric_limits<uint64_t>::max() - LoadBias || PageStart > std::numeric_limits<uint64_t>::max() - LoadBias ||
        PageEnd + LoadBias > std::numeric_limits<uintptr_t>::max() || PageStart + LoadBias > std::numeric_limits<uintptr_t>::max()) {
      errno = EOVERFLOW;
      return {};
    }
    MinPageVaddr = std::min(MinPageVaddr, PageStart);
    MaxPageVaddr = std::max(MaxPageVaddr, PageEnd);
    ++LoadSegmentCount;
  }

  if (LoadSegmentCount == 0 || MinPageVaddr == std::numeric_limits<uint64_t>::max() || MaxPageVaddr <= MinPageVaddr) {
    errno = ENOEXEC;
    return {};
  }
  if (MaxPageVaddr > std::numeric_limits<uintptr_t>::max() || LoadBias > std::numeric_limits<uintptr_t>::max() - MaxPageVaddr) {
    errno = EOVERFLOW;
    return {};
  }
  const uint64_t BiasedMaxPageVaddr = MaxPageVaddr + LoadBias;

  const uint64_t Span64 = MaxPageVaddr - MinPageVaddr;
  if (Span64 > std::numeric_limits<size_t>::max()) {
    errno = EOVERFLOW;
    return {};
  }

  size_t AlignedBrkReserve = BrkReserve;
  if (BrkReserve != 0) {
    const size_t Remainder = BrkReserve & static_cast<size_t>(PageMask);
    if (Remainder != 0) {
      const size_t Padding = static_cast<size_t>(PageSize) - Remainder;
      if (BrkReserve > std::numeric_limits<size_t>::max() - Padding) {
        errno = EOVERFLOW;
        return {};
      }
      AlignedBrkReserve += Padding;
    }
  }

  const size_t Span = static_cast<size_t>(Span64);
  if (Span > std::numeric_limits<size_t>::max() - AlignedBrkReserve) {
    errno = EOVERFLOW;
    return {};
  }
  const size_t AllocationSize = Span + AlignedBrkReserve;
  if (AllocationSize == 0 || AlignedBrkReserve > std::numeric_limits<uintptr_t>::max() ||
      BiasedMaxPageVaddr > std::numeric_limits<uintptr_t>::max() - AlignedBrkReserve) {
    errno = EOVERFLOW;
    return {};
  }

  errno = 0;
  auto Backing = FEXCore::CPU::WasmGuestBacking::Allocate(AllocationSize);
  if (!Backing) {
    if (errno == 0) {
      errno = ENOMEM;
    }
    return {};
  }

  const uint64_t HostBase = Backing->HostBase();
  if (HostBase > std::numeric_limits<uintptr_t>::max() || AllocationSize > Backing->Length() ||
      HostBase > std::numeric_limits<uintptr_t>::max() - AllocationSize) {
    errno = EOVERFLOW;
    return {};
  }

  const uintptr_t HostImageBase = static_cast<uintptr_t>(HostBase);
  for (const Elf64_Phdr& Header : Headers) {
    if (Header.p_type != PT_LOAD || Header.p_memsz == 0) {
      continue;
    }

    const uintptr_t SegmentOffset = static_cast<uintptr_t>(Header.p_vaddr - MinPageVaddr);
    const uintptr_t SegmentAddress = HostImageBase + SegmentOffset;
    if (Header.p_filesz != 0 && !ReadExact(FD, SegmentAddress, Header.p_offset, Header.p_filesz)) {
      if (errno == 0) {
        errno = EIO;
      }
      return {};
    }
    if (Header.p_memsz > Header.p_filesz) {
      const uintptr_t BSSAddress = SegmentAddress + static_cast<uintptr_t>(Header.p_filesz);
      const size_t BSSSize = static_cast<size_t>(Header.p_memsz - Header.p_filesz);
      std::memset(reinterpret_cast<void*>(BSSAddress), 0, BSSSize);
    }
  }

  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings;
  const size_t MappingCount = LoadSegmentCount + static_cast<size_t>(AlignedBrkReserve != 0);
  if (MappingCount < LoadSegmentCount || MappingCount > Mappings.max_size()) {
    errno = ENOMEM;
    return {};
  }
  try {
    Mappings.reserve(MappingCount);
  } catch (const std::bad_alloc&) {
    errno = ENOMEM;
    return {};
  }
  for (const Elf64_Phdr& Header : Headers) {
    if (Header.p_type != PT_LOAD || Header.p_memsz == 0) {
      continue;
    }

    uint64_t PageEnd {};
    if (!AlignUpToPage(Header.p_vaddr + Header.p_memsz, PageEnd)) {
      errno = EOVERFLOW;
      return {};
    }
    const uint64_t PageStart = Header.p_vaddr & ~PageMask;
    const uint64_t BackingOffset = PageStart - MinPageVaddr;
    const uint64_t PageLength = PageEnd - PageStart;
    if (PageLength > std::numeric_limits<size_t>::max() || BackingOffset > Span64 || PageLength > Span64 - BackingOffset ||
        BackingOffset > std::numeric_limits<uintptr_t>::max() - HostImageBase) {
      errno = EOVERFLOW;
      return {};
    }

    Mappings.push_back({
      .Base = PageStart + LoadBias,
      .Length = PageLength,
      .Protection = ProtectionFromFlags(Header.p_flags),
      .BackingBase = HostImageBase + static_cast<uintptr_t>(BackingOffset),
      .BackingOwner = Backing,
    });
  }

  const uintptr_t BrkBase = AlignedBrkReserve == 0 ? 0 : static_cast<uintptr_t>(BiasedMaxPageVaddr);
  if (AlignedBrkReserve != 0) {
    Mappings.push_back({
      .Base = BiasedMaxPageVaddr,
      .Length = AlignedBrkReserve,
      .Protection = FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write,
      .BackingBase = HostImageBase + Span,
      .BackingOwner = Backing,
    });
  }

  return WasmFixedELFImage {
    .Backing = std::move(Backing),
    .Mappings = std::move(Mappings),
    .BrkBase = BrkBase,
  };
}
} // namespace FEX::HLE
