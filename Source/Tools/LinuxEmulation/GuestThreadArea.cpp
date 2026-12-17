// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestThreadArea.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/GuestThreadSegments.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unistd.h>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm guest addresses require 64-bit pointers");
static_assert(sizeof(FEXCore::Core::CPUState::gdt_segment) == sizeof(std::uint64_t));
static_assert(std::endian::native == std::endian::little, "The x86 user_desc wire format is little-endian");

namespace {
constexpr std::uint32_t TLSFirstEntry = 12;
constexpr std::uint32_t TLSLastEntry = 14;
constexpr std::uint32_t NoEntry = UINT32_MAX;

constexpr std::uint32_t Seg32Bit = 1U << 0;
constexpr std::uint32_t ContentsShift = 1;
constexpr std::uint32_t ContentsMask = 3U << ContentsShift;
constexpr std::uint32_t ReadExecOnly = 1U << 3;
constexpr std::uint32_t LimitInPages = 1U << 4;
constexpr std::uint32_t SegNotPresent = 1U << 5;
constexpr std::uint32_t Useable = 1U << 6;

struct UserDesc32 {
  std::uint32_t EntryNumber;
  std::uint32_t BaseAddress;
  std::uint32_t Limit;
  std::uint32_t Flags;
};
static_assert(sizeof(UserDesc32) == 16);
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

bool GuestRangeFits(std::uint64_t Address, std::size_t Size) noexcept {
  return Address != 0 && Address <= UINTPTR_MAX && Size <= UINTPTR_MAX - Address;
}

bool IsLDTEmpty(const UserDesc32& Desc) noexcept {
  return Desc.BaseAddress == 0 && Desc.Limit == 0 && (Desc.Flags & ContentsMask) == 0 && (Desc.Flags & ReadExecOnly) != 0 &&
         (Desc.Flags & Seg32Bit) == 0 && (Desc.Flags & LimitInPages) == 0 && (Desc.Flags & SegNotPresent) != 0 &&
         (Desc.Flags & Useable) == 0;
}

bool IsLDTZero(const UserDesc32& Desc) noexcept {
  return Desc.BaseAddress == 0 && Desc.Limit == 0 && (Desc.Flags & ContentsMask) == 0 && (Desc.Flags & ReadExecOnly) == 0 &&
         (Desc.Flags & Seg32Bit) == 0 && (Desc.Flags & LimitInPages) == 0 && (Desc.Flags & SegNotPresent) == 0 &&
         (Desc.Flags & Useable) == 0;
}

bool IsTLSDescriptorValid(const UserDesc32& Desc) noexcept {
  if (IsLDTEmpty(Desc) || IsLDTZero(Desc)) {
    return true;
  }
  const std::uint32_t Contents = (Desc.Flags & ContentsMask) >> ContentsShift;
  return (Desc.Flags & Seg32Bit) != 0 && Contents <= 1 && (Desc.Flags & SegNotPresent) == 0;
}

bool IsEmptyGDTDescriptor(const FEXCore::Core::CPUState::gdt_segment& Descriptor) noexcept {
  return Descriptor.Limit0 == 0 && Descriptor.Base0 == 0 && Descriptor.Base1 == 0 && Descriptor.Type == 0 && Descriptor.S == 0 &&
         Descriptor.DPL == 0 && Descriptor.P == 0 && Descriptor.Limit1 == 0 && Descriptor.AVL == 0 && Descriptor.L == 0 &&
         Descriptor.D == 0 && Descriptor.G == 0 && Descriptor.Base2 == 0;
}

std::uint32_t FindFreeEntry(FEXCore::Core::CpuStateFrame* Frame) noexcept {
  auto* const* GDTs = Frame->State.segment_arrays;
  if (GDTs[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] == nullptr) {
    return NoEntry;
  }
  const auto* GDT = GDTs[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT];
  for (std::uint32_t Entry = TLSFirstEntry; Entry <= TLSLastEntry; ++Entry) {
    if (IsEmptyGDTDescriptor(GDT[Entry])) {
      return Entry;
    }
  }
  return NoEntry;
}

void UpdateCachedSegmentBases(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Entry,
                              const FEXCore::Core::CPUState::gdt_segment& Descriptor) noexcept {
  // In 64-bit mode (CS=0x33, e.g. Wine ntdll.so alloc_fs_sel via int 0x80),
  // set_thread_area only writes the GDT TLS slot; it must not clobber the
  // active 64-bit FS/GS TLS bases even if fs_idx/gs_idx was inherited as 0x63.
  if (!FEX::HLE::WafexIsCompat32CodeSelector(Frame->State.cs_idx)) {
    return;
  }
  const auto UsesGDTEntry = [Entry](auto Selector) {
    return (Selector & 4) == 0 && (Selector >> 3) == Entry;
  };
  const std::uint32_t Base = FEXCore::Core::CPUState::CalculateGDTBase(Descriptor);
  if (UsesGDTEntry(Frame->State.cs_idx)) {
    Frame->State.cs_cached = Base;
  }
  if (UsesGDTEntry(Frame->State.ds_idx)) {
    Frame->State.ds_cached = Base;
  }
  if (UsesGDTEntry(Frame->State.es_idx)) {
    Frame->State.es_cached = Base;
  }
  if (UsesGDTEntry(Frame->State.fs_idx)) {
    Frame->State.fs_cached = Base;
  }
  if (UsesGDTEntry(Frame->State.gs_idx)) {
    Frame->State.gs_cached = Base;
  }
  if (UsesGDTEntry(Frame->State.ss_idx)) {
    Frame->State.ss_cached = Base;
  }
}

void WriteGDTDescriptor(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Entry, const UserDesc32& Desc) noexcept {
  auto* const GDT = Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT];
  auto& Descriptor = GDT[Entry];
  if (IsLDTEmpty(Desc) || IsLDTZero(Desc)) {
    Descriptor = {};
  } else {
    Descriptor = {};
    FEXCore::Core::CPUState::SetGDTBase(&Descriptor, Desc.BaseAddress);
    FEXCore::Core::CPUState::SetGDTLimit(&Descriptor, Desc.Limit);
    const std::uint32_t Contents = (Desc.Flags & ContentsMask) >> ContentsShift;
    const std::uint32_t ReadOnly = (Desc.Flags & ReadExecOnly) != 0;
    Descriptor.Type = (Contents << 2) | ((ReadOnly ^ 1U) << 1) | 1U;
    Descriptor.S = 1;
    Descriptor.DPL = 3;
    Descriptor.P = (Desc.Flags & SegNotPresent) == 0;
    Descriptor.AVL = (Desc.Flags & Useable) != 0;
    Descriptor.L = 0;
    Descriptor.D = (Desc.Flags & Seg32Bit) != 0;
    Descriptor.G = (Desc.Flags & LimitInPages) != 0;
  }
  UpdateCachedSegmentBases(Frame, Entry, Descriptor);
}

UserDesc32 ReadGDTDescriptor(const FEXCore::Core::CPUState::gdt_segment& Descriptor, std::uint32_t Entry) noexcept {
  UserDesc32 Result {};
  Result.EntryNumber = Entry;
  Result.BaseAddress = FEXCore::Core::CPUState::CalculateGDTBase(Descriptor);
  Result.Limit = FEXCore::Core::CPUState::CalculateGDTLimit(Descriptor);
  Result.Flags = (static_cast<std::uint32_t>(Descriptor.D) * Seg32Bit) |
                 (static_cast<std::uint32_t>(Descriptor.Type >> 2) << ContentsShift) |
                 (static_cast<std::uint32_t>((Descriptor.Type & 2) == 0) * ReadExecOnly) |
                 (static_cast<std::uint32_t>(Descriptor.G) * LimitInPages) |
                 (static_cast<std::uint32_t>(Descriptor.P == 0) * SegNotPresent) |
                 (static_cast<std::uint32_t>(Descriptor.AVL) * Useable);
  return Result;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSetThreadArea32(FEXCore::Core::CpuStateFrame* Frame,
                                                                               std::uint64_t GuestUserDesc) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  UserDesc32 Desc {};
  if (!GuestRangeFits(GuestUserDesc, sizeof(Desc)) ||
      Wasm64CopyFromUser(&Desc, GuestConstPointer(GuestUserDesc), sizeof(Desc)) != 0) {
    return ErrorResult(EFAULT);
  }
  if (!IsTLSDescriptorValid(Desc)) {
    return ErrorResult(EINVAL);
  }

  std::uint32_t Entry = Desc.EntryNumber;
  const bool AllocateEntry = Entry == NoEntry;
  if (AllocateEntry) {
    Entry = FindFreeEntry(Frame);
    if (Entry == NoEntry) {
      return ErrorResult(ESRCH);
    }
  } else if (Entry < TLSFirstEntry || Entry > TLSLastEntry) {
    return ErrorResult(EINVAL);
  }

  auto* const GDT = Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT];
  if (GDT == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (AllocateEntry && Wasm64CopyToUser(GuestPointer(GuestUserDesc), &Entry, sizeof(Entry)) != 0) {
    return ErrorResult(EFAULT);
  }

  Desc.EntryNumber = Entry;
  WriteGDTDescriptor(Frame, Entry, Desc);
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSnapshotThreadArea32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestUserDesc, std::uint32_t* Snapshot) {
  if (Frame == nullptr || Snapshot == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  UserDesc32 Desc {};
  if (!GuestRangeFits(GuestUserDesc, sizeof(Desc)) ||
      Wasm64CopyFromUser(&Desc, GuestConstPointer(GuestUserDesc), sizeof(Desc)) != 0) {
    return ErrorResult(EFAULT);
  }
  if (!IsTLSDescriptorValid(Desc)) {
    return ErrorResult(EINVAL);
  }

  // copy_thread() uses do_set_thread_area(..., can_allocate=0): clone requires
  // the descriptor's existing TLS entry, so entry_number == -1 is invalid.
  if (Desc.EntryNumber < TLSFirstEntry || Desc.EntryNumber > TLSLastEntry) {
    return ErrorResult(EINVAL);
  }

  static_assert(sizeof(Desc) == 4 * sizeof(std::uint32_t));
  std::memcpy(Snapshot, &Desc, sizeof(Desc));
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestInstallThreadArea32(FEXCore::Core::CpuStateFrame* Frame, const std::uint32_t* Snapshot) {
  if (Frame == nullptr || Snapshot == nullptr) {
    return ErrorResult(EFAULT);
  }

  UserDesc32 Desc {};
  std::memcpy(&Desc, Snapshot, sizeof(Desc));
  if (!IsTLSDescriptorValid(Desc)) {
    return ErrorResult(EINVAL);
  }
  if (Desc.EntryNumber < TLSFirstEntry || Desc.EntryNumber > TLSLastEntry) {
    return ErrorResult(EINVAL);
  }

  auto* const GDT = Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT];
  if (GDT == nullptr) {
    return ErrorResult(EFAULT);
  }
  WriteGDTDescriptor(Frame, Desc.EntryNumber, Desc);
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestGetThreadArea32(FEXCore::Core::CpuStateFrame* Frame,
                                                                               std::uint64_t GuestUserDesc) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  std::uint32_t Entry {};
  if (!GuestRangeFits(GuestUserDesc, sizeof(UserDesc32)) ||
      Wasm64CopyFromUser(&Entry, GuestConstPointer(GuestUserDesc), sizeof(Entry)) != 0) {
    return ErrorResult(EFAULT);
  }
  if (Entry < TLSFirstEntry || Entry > TLSLastEntry) {
    return ErrorResult(EINVAL);
  }

  auto* const GDT = Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT];
  if (GDT == nullptr) {
    return ErrorResult(EFAULT);
  }
  const UserDesc32 Result = ReadGDTDescriptor(GDT[Entry], Entry);
  if (Wasm64CopyToUser(GuestPointer(GuestUserDesc), &Result, sizeof(Result)) != 0) {
    return ErrorResult(EFAULT);
  }
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY bool
WafexTryInt80In64BitSyscall(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestRIP, std::uint64_t* OutResult) {
  if (Frame == nullptr || OutResult == nullptr) {
    return false;
  }
  std::uint8_t Insn[2] {};
  {
    FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
    if (!GuestRangeFits(GuestRIP, sizeof(Insn)) ||
        Wasm64CopyFromUser(Insn, GuestConstPointer(GuestRIP), sizeof(Insn)) != 0) {
      return false;
    }
  }
  if (Insn[0] != 0xCDU || Insn[1] != 0x80U) {
    return false;
  }
  *OutResult = WafexHandleInt80In64BitSyscall(Frame, GuestRIP);
  return true;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexHandleInt80In64BitSyscall(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestRIP) {
  const std::uint32_t Sys32 = static_cast<std::uint32_t>(Frame->State.gregs[FEXCore::X86State::REG_RAX]);
  const std::uint32_t Arg0 = static_cast<std::uint32_t>(Frame->State.gregs[FEXCore::X86State::REG_RBX]);
  switch (Sys32) {
  case 243: // ia32 set_thread_area
    return WafexGuestSetThreadArea32(Frame, Arg0);
  case 244: // ia32 get_thread_area
    return WafexGuestGetThreadArea32(Frame, Arg0);
  default: {
    char Buf[128];
    const int Len = std::snprintf(Buf, sizeof(Buf), "[fex-int80-64] unsupported ia32 sys=%u ebx=0x%x rip=0x%llx\n", Sys32, Arg0,
                                  static_cast<unsigned long long>(GuestRIP));
    if (Len > 0) {
      const auto Clamped = static_cast<std::size_t>(Len >= static_cast<int>(sizeof(Buf)) ? sizeof(Buf) - 1 : Len);
      const auto Ignored = ::write(STDERR_FILENO, Buf, Clamped);
      (void)Ignored;
    }
    return ErrorResult(ENOSYS);
  }
  }
}
