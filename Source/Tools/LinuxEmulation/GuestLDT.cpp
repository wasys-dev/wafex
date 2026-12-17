// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestLDT.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "LinuxSyscalls/ThreadManager.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/Allocator.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <sys/mman.h>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm guest addresses require 64-bit pointers");
static_assert(sizeof(FEXCore::Core::CPUState::gdt_segment) == sizeof(std::uint64_t));
static_assert(std::endian::native == std::endian::little, "x86 LDT descriptors are little-endian");

namespace {
using Segment = FEXCore::Core::CPUState::gdt_segment;

constexpr std::size_t MaxLDTEntries = 8192;
constexpr std::size_t LDTEntrySize = sizeof(Segment);
constexpr std::size_t MaxLDTBytes = MaxLDTEntries * LDTEntrySize;
constexpr std::size_t ReadDefaultBytes = 128;
constexpr std::size_t UserDescSize = 16;
constexpr std::size_t CopyChunkSize = 1024;

constexpr std::uint32_t Seg32Bit = 1U << 0;
constexpr std::uint32_t ContentsShift = 1;
constexpr std::uint32_t ContentsMask = 3U << ContentsShift;
constexpr std::uint32_t ReadExecOnly = 1U << 3;
constexpr std::uint32_t LimitInPages = 1U << 4;
constexpr std::uint32_t SegNotPresent = 1U << 5;
constexpr std::uint32_t Useable = 1U << 6;
constexpr std::uint32_t ConformingContents = 3;

struct UserDesc32 {
  std::uint32_t EntryNumber;
  std::uint32_t BaseAddress;
  std::uint32_t Limit;
  std::uint32_t Flags;
};
static_assert(sizeof(UserDesc32) == UserDescSize);
static_assert(offsetof(UserDesc32, EntryNumber) == 0);
static_assert(offsetof(UserDesc32, BaseAddress) == 4);
static_assert(offsetof(UserDesc32, Limit) == 8);
static_assert(offsetof(UserDesc32, Flags) == 12);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

void* GuestPointer(std::uint64_t Address) noexcept {
  return reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address));
}

const void* GuestConstPointer(std::uint64_t Address) noexcept {
  return reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address));
}

std::uint64_t EncodeDescriptor(const Segment& Descriptor) noexcept {
  return static_cast<std::uint64_t>(Descriptor.Limit0) | (static_cast<std::uint64_t>(Descriptor.Base0) << 16) |
         (static_cast<std::uint64_t>(Descriptor.Base1) << 32) | (static_cast<std::uint64_t>(Descriptor.Type) << 40) |
         (static_cast<std::uint64_t>(Descriptor.S) << 44) | (static_cast<std::uint64_t>(Descriptor.DPL) << 45) |
         (static_cast<std::uint64_t>(Descriptor.P) << 47) | (static_cast<std::uint64_t>(Descriptor.Limit1) << 48) |
         (static_cast<std::uint64_t>(Descriptor.AVL) << 52) | (static_cast<std::uint64_t>(Descriptor.L) << 53) |
         (static_cast<std::uint64_t>(Descriptor.D) << 54) | (static_cast<std::uint64_t>(Descriptor.G) << 55) |
         (static_cast<std::uint64_t>(Descriptor.Base2) << 56);
}

bool IsLegacyEmpty(const UserDesc32& Desc) noexcept {
  return Desc.BaseAddress == 0 && Desc.Limit == 0;
}

bool IsModernEmpty(const UserDesc32& Desc) noexcept {
  return Desc.BaseAddress == 0 && Desc.Limit == 0 && (Desc.Flags & ContentsMask) == 0 && (Desc.Flags & ReadExecOnly) != 0 &&
         (Desc.Flags & Seg32Bit) == 0 && (Desc.Flags & LimitInPages) == 0 && (Desc.Flags & SegNotPresent) != 0 &&
         (Desc.Flags & Useable) == 0;
}

Segment BuildDescriptor(const UserDesc32& Desc, bool Legacy) noexcept {
  Segment Result {};
  FEXCore::Core::CPUState::SetGDTBase(&Result, Desc.BaseAddress);
  FEXCore::Core::CPUState::SetGDTLimit(&Result, Desc.Limit);
  const std::uint32_t Contents = (Desc.Flags & ContentsMask) >> ContentsShift;
  const std::uint32_t ReadOnly = (Desc.Flags & ReadExecOnly) != 0;
  Result.Type = ((ReadOnly ^ 1U) << 1) | (Contents << 2) | 1U;
  Result.S = 1;
  Result.DPL = 3;
  Result.P = (Desc.Flags & SegNotPresent) == 0;
  Result.AVL = Legacy ? 0 : ((Desc.Flags & Useable) != 0);
  Result.L = 0;
  Result.D = (Desc.Flags & Seg32Bit) != 0;
  Result.G = (Desc.Flags & LimitInPages) != 0;
  return Result;
}

bool GuestRangeFits32(std::uint64_t Address, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  constexpr std::uint64_t GuestAddressSpaceSize = std::uint64_t {1} << 32;
  return Address != 0 && Address < GuestAddressSpaceSize && static_cast<std::uint64_t>(Size) <= GuestAddressSpaceSize - Address;
}

int CopyToGuest(std::uint32_t GuestBuffer, std::size_t Offset, const void* Source, std::size_t Size) noexcept {
  if (Offset > std::numeric_limits<std::uint64_t>::max() - static_cast<std::uint64_t>(GuestBuffer)) {
    return EFAULT;
  }
  const std::uint64_t Address = static_cast<std::uint64_t>(GuestBuffer) + Offset;
  if (!GuestRangeFits32(Address, Size)) {
    return EFAULT;
  }
  return Wasm64CopyToUser(GuestPointer(Address), Source, Size);
}

int CopyFromGuest(void* Destination, std::uint32_t GuestBuffer, std::size_t Size) noexcept {
  if (!GuestRangeFits32(GuestBuffer, Size)) {
    return EFAULT;
  }
  return Wasm64CopyFromUser(Destination, GuestConstPointer(GuestBuffer), Size);
}

std::uint64_t ReadLDT(FEX::HLE::ThreadStateObject* Thread, std::uint32_t GuestBuffer, std::uint32_t ByteCount) noexcept {
  // A missing LDT is observable: Linux returns zero without touching the user buffer.
  if (Thread->ldt_entry_count == 0) {
    return 0;
  }
  if (Thread->ldt_entries == nullptr || Thread->ldt_entry_count > MaxLDTEntries) {
    return ErrorResult(EFAULT);
  }

  const std::size_t Requested = std::min<std::size_t>(ByteCount, MaxLDTBytes);
  const std::size_t EntriesSize = std::min(Requested, Thread->ldt_entry_count * LDTEntrySize);
  std::array<std::uint8_t, CopyChunkSize> Scratch {};

  std::size_t Offset = 0;
  while (Offset < EntriesSize) {
    const std::size_t ChunkSize = std::min(Scratch.size(), EntriesSize - Offset);
    std::size_t ChunkOffset = 0;
    while (ChunkOffset < ChunkSize) {
      const std::size_t ByteOffset = Offset + ChunkOffset;
      const std::size_t EntryIndex = ByteOffset / LDTEntrySize;
      const std::size_t EntryByteOffset = ByteOffset % LDTEntrySize;
      const std::uint64_t Descriptor = EncodeDescriptor(Thread->ldt_entries[EntryIndex]);
      const std::size_t BytesToCopy = std::min(LDTEntrySize - EntryByteOffset, ChunkSize - ChunkOffset);
      std::memcpy(Scratch.data() + ChunkOffset, reinterpret_cast<const std::uint8_t*>(&Descriptor) + EntryByteOffset, BytesToCopy);
      ChunkOffset += BytesToCopy;
    }
    if (CopyToGuest(GuestBuffer, Offset, Scratch.data(), ChunkSize) != 0) {
      return ErrorResult(EFAULT);
    }
    Offset += ChunkSize;
  }

  // Linux clears the requested range after the installed entries and still returns
  // the clamped bytecount, even when the requested length ends in a partial entry.
  Scratch.fill(0);
  while (Offset < Requested) {
    const std::size_t ChunkSize = std::min(Scratch.size(), Requested - Offset);
    if (CopyToGuest(GuestBuffer, Offset, Scratch.data(), ChunkSize) != 0) {
      return ErrorResult(EFAULT);
    }
    Offset += ChunkSize;
  }
  return Requested;
}

std::uint64_t ReadDefaultLDT(std::uint32_t GuestBuffer, std::uint32_t ByteCount) noexcept {
  const std::size_t Requested = std::min<std::size_t>(ByteCount, ReadDefaultBytes);
  std::array<std::uint8_t, ReadDefaultBytes> Zeroes {};
  if (Requested != 0 && CopyToGuest(GuestBuffer, 0, Zeroes.data(), Requested) != 0) {
    return ErrorResult(EFAULT);
  }
  return Requested;
}

std::uint64_t WriteLDT(FEXCore::Core::CpuStateFrame* Frame, FEX::HLE::ThreadStateObject* Thread, std::uint32_t GuestBuffer,
                       std::uint32_t ByteCount, bool Legacy) noexcept {
  if (ByteCount != UserDescSize) {
    return ErrorResult(EINVAL);
  }

  UserDesc32 Desc {};
  if (CopyFromGuest(&Desc, GuestBuffer, sizeof(Desc)) != 0) {
    return ErrorResult(EFAULT);
  }

  if (Desc.EntryNumber >= MaxLDTEntries) {
    return ErrorResult(EINVAL);
  }

  const std::uint32_t Contents = (Desc.Flags & ContentsMask) >> ContentsShift;
  const bool SegNotPresentValue = (Desc.Flags & SegNotPresent) != 0;
  if (Contents == ConformingContents && (Legacy || !SegNotPresentValue)) {
    return ErrorResult(EINVAL);
  }

  const bool IsEmpty = (Legacy && IsLegacyEmpty(Desc)) || (!Legacy && IsModernEmpty(Desc));
  Segment NewSegment {};
  if (!IsEmpty) {
    // FEX's existing x64 implementation supports 32-bit descriptors only.
    // 16-bit LDT execution remains a separate backend capability.
    if ((Desc.Flags & Seg32Bit) == 0) {
      return ErrorResult(EINVAL);
    }
    NewSegment = BuildDescriptor(Desc, Legacy);
  }

  if (Thread->ldt_entry_count > MaxLDTEntries || (Thread->ldt_entry_count != 0 && Thread->ldt_entries == nullptr)) {
    return ErrorResult(EFAULT);
  }

  const std::size_t OldCount = Thread->ldt_entry_count;
  const std::size_t NewCount = std::max(OldCount, static_cast<std::size_t>(Desc.EntryNumber) + 1);
  const std::size_t NewSize = NewCount * LDTEntrySize;
  auto* const NewEntries = static_cast<Segment*>(FEXCore::Allocator::mmap(nullptr, NewSize, PROT_READ | PROT_WRITE,
                                                                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (NewEntries == MAP_FAILED) {
    return ErrorResult(ENOMEM);
  }

  if (OldCount != 0) {
    std::memcpy(NewEntries, Thread->ldt_entries, OldCount * LDTEntrySize);
  }
  NewEntries[Desc.EntryNumber] = NewSegment;
  FEXCore::Allocator::VirtualName("FEXMem_Misc", reinterpret_cast<void*>(NewEntries), NewSize);

  auto* const OldEntries = Thread->ldt_entries;
  const std::size_t OldSize = OldCount * LDTEntrySize;
  Thread->ldt_entries = NewEntries;
  Thread->ldt_entry_count = NewCount;
  Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = NewEntries;

  if (OldEntries != nullptr && OldCount != 0) {
    FEXCore::Allocator::munmap(OldEntries, OldSize);
  }
  return 0;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestModifyLDT32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Func,
                                                                          std::uint32_t GuestBuffer,
                                                                          std::uint32_t ByteCount) noexcept {
  if (Frame == nullptr || Frame->Thread == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  auto* const Thread = FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame);
  if (Thread == nullptr) {
    return ErrorResult(EFAULT);
  }

  switch (Func) {
  case 0:
    return ReadLDT(Thread, GuestBuffer, ByteCount);
  case 1:
    return WriteLDT(Frame, Thread, GuestBuffer, ByteCount, true);
  case 2:
    return ReadDefaultLDT(GuestBuffer, ByteCount);
  case 0x11:
    return WriteLDT(Frame, Thread, GuestBuffer, ByteCount, false);
  default:
    return ErrorResult(ENOSYS);
  }
}
