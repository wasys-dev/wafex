// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/ThunkArguments.h"

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestAuxiliaryReadBacking.h"
#include "Interface/Core/Runtime/GuestBacking.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/GuestMemory.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Tools/LinuxEmulation/ThunkDirtyRunQueue.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>

#include <algorithm>
#include <cstdint>
#include <csignal>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

#if !defined(ARCHITECTURE_wasm64)
#error "ThunkArguments is only used by the wasm64 runtime"
#endif

namespace {
using FEXCore::CPU::WasmGuestAddressSpace;
using FEXCore::Core::CpuStateFrame;

constexpr unsigned int WasmPageShift = 16;

struct GuestRangeFault {
  uint64_t Address {};
  bool Protection {};
  bool BusError {};
};

[[noreturn]] void InvalidRuntimeContext() noexcept {
  __builtin_trap();
}

CpuStateFrame* GetFrame() noexcept {
  CpuStateFrame* Frame = FEXCore::CPU::GetCurrentWasmGuestFrame();
  if (Frame == nullptr || Frame->Thread == nullptr) {
    InvalidRuntimeContext();
  }
  return Frame;
}

void RecordGuestPageFault(CpuStateFrame* Frame, const GuestRangeFault& Fault, bool IsWrite) noexcept {
  Frame->SynchronousFaultData = {};
  auto& Data = Frame->SynchronousFaultData;
  Data.FaultToTopAndGeneratedException = true;
  Data.Signal = Fault.BusError ? SIGBUS : SIGSEGV;
  Data.TrapNo = FEXCore::X86State::X86_TRAPNO_PF;
  Data.si_code = Fault.BusError ? BUS_ADRERR : Fault.Protection ? SEGV_ACCERR : SEGV_MAPERR;
  Data.err_code = static_cast<uint16_t>(FEXCore::X86State::X86_PF_USER |
                                        (IsWrite ? FEXCore::X86State::X86_PF_WRITE : 0) |
                                        (Fault.Protection ? FEXCore::X86State::X86_PF_PROT : 0));
  Frame->WasmMemoryFaultAddress = Fault.Address;
}

bool ValidateGuestRange(CpuStateFrame* Frame, uint64_t Address, std::size_t Size, uint32_t RequiredProtection,
                        GuestRangeFault& Fault) noexcept {
  if (Size == 0) {
    return true;
  }

  const uint64_t Size64 = static_cast<uint64_t>(Size);
  if (Size64 > std::numeric_limits<uint64_t>::max() - Address) {
    Fault = {std::numeric_limits<uint64_t>::max(), false};
    return false;
  }
  const uint64_t End = Address + Size64;

  if (WasmGuestAddressSpace* AddressSpace = Frame->WasmAddressSpace; AddressSpace != nullptr) {
    FEXCore::CPU::WasmGuestMemoryReadGuard Guard;
    if (AddressSpace->PermissionsEnabledLocked(Guard)) {
      const auto Check = AddressSpace->CheckLocked(Address, Size64, RequiredProtection, Guard);
      if (Check.Kind != WasmGuestAddressSpace::CheckKind::None) {
        Fault = {Check.Address, Check.Kind == WasmGuestAddressSpace::CheckKind::Protection,
                 Check.Kind == WasmGuestAddressSpace::CheckKind::BusError};
        return false;
      }

      uint64_t Cursor = Address;
      while (Cursor < End) {
        const uint64_t Remaining = End - Cursor;
        const auto Translation = AddressSpace->TranslateLocked(Cursor, Remaining, RequiredProtection, Guard);
        if (Translation.Kind != WasmGuestAddressSpace::CheckKind::None || Translation.Length == 0 ||
            Translation.Length > Remaining || Translation.HostAddress > UINTPTR_MAX || Translation.Length > SIZE_MAX) {
          Fault = {Translation.Kind == WasmGuestAddressSpace::CheckKind::None ? Cursor : Translation.Address,
                   Translation.Kind == WasmGuestAddressSpace::CheckKind::Protection,
                   Translation.Kind == WasmGuestAddressSpace::CheckKind::BusError};
          return false;
        }

        const auto* Backing = reinterpret_cast<const void*>(static_cast<uintptr_t>(Translation.HostAddress));
        if (WafexValidateUserRange(Backing, static_cast<std::size_t>(Translation.Length)) != 0) {
          uint64_t InvalidOffset = 0;
          const uint64_t PageCount = static_cast<uint64_t>(__builtin_wasm_memory_size(0));
          if (Translation.HostAddress != 0 && (Translation.HostAddress >> WasmPageShift) < PageCount &&
              PageCount <= (std::numeric_limits<uint64_t>::max() >> WasmPageShift)) {
            InvalidOffset = (PageCount << WasmPageShift) - Translation.HostAddress;
          }
          Fault = {Cursor + InvalidOffset, false};
          return false;
        }
        Cursor += Translation.Length;
      }
      return true;
    }
  }

  if (Address == 0) {
    Fault = {Address, false};
    return false;
  }
  const uint64_t LastByte = End - 1;
  const uint64_t PageCount = static_cast<uint64_t>(__builtin_wasm_memory_size(0));
  if ((LastByte >> WasmPageShift) < PageCount) {
    return true;
  }

  uint64_t FaultAddress = Address;
  if ((Address >> WasmPageShift) < PageCount && PageCount <= (std::numeric_limits<uint64_t>::max() >> WasmPageShift)) {
    FaultAddress = PageCount << WasmPageShift;
  }
  Fault = {FaultAddress, false};
  return false;
}

bool IsValidLocalRange(const void* Local, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (Local == nullptr || WafexValidateUserRange(Local, Size) != 0) {
    InvalidRuntimeContext();
  }
  return true;
}

bool CopyFromGuest(void* Local, uint64_t GuestAddress, std::size_t Size) noexcept {
  CpuStateFrame* Frame = GetFrame();
  IsValidLocalRange(Local, Size);

  GuestRangeFault Fault {};
  if (!ValidateGuestRange(Frame, GuestAddress, Size, WasmGuestAddressSpace::Read, Fault)) {
    RecordGuestPageFault(Frame, Fault, false);
    return false;
  }
  if (Wasm64CopyFromUser(Local, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestAddress)), Size) == 0) {
    return true;
  }

  // The copy helper repeats validation while holding the shared memory guard.
  // If the map changed after preflight, classify the now-failing access here.
  if (ValidateGuestRange(Frame, GuestAddress, Size, WasmGuestAddressSpace::Read, Fault)) {
    Fault = {GuestAddress, false};
  }
  RecordGuestPageFault(Frame, Fault, false);
  return false;
}

bool CopyToGuest(uint64_t GuestAddress, const void* Local, std::size_t Size) noexcept {
  CpuStateFrame* Frame = GetFrame();
  IsValidLocalRange(Local, Size);

  GuestRangeFault Fault {};
  if (!ValidateGuestRange(Frame, GuestAddress, Size, WasmGuestAddressSpace::Write, Fault)) {
    RecordGuestPageFault(Frame, Fault, true);
    return false;
  }
  if (Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestAddress)), Local, Size) == 0) {
    return true;
  }

  if (ValidateGuestRange(Frame, GuestAddress, Size, WasmGuestAddressSpace::Write, Fault)) {
    Fault = {GuestAddress, false};
  }
  RecordGuestPageFault(Frame, Fault, true);
  return false;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY bool
Wasm64ReadThunkArguments(void* Local, uint64_t GuestAddress, std::size_t Size) noexcept {
  return CopyFromGuest(Local, GuestAddress, Size);
}

extern "C" FEX_DEFAULT_VISIBILITY bool
WafexReadThunkPointer(uint64_t GuestAddress, uint32_t GuestPointerSize, uint64_t* Pointer) noexcept {
  if (Pointer == nullptr || WafexValidateUserRange(Pointer, sizeof(*Pointer)) != 0) {
    InvalidRuntimeContext();
  }

  if (GuestPointerSize == sizeof(uint32_t)) {
    uint32_t GuestPointer {};
    if (!CopyFromGuest(&GuestPointer, GuestAddress, sizeof(GuestPointer))) {
      return false;
    }
    *Pointer = GuestPointer;
    return true;
  }
  if (GuestPointerSize == sizeof(uint64_t)) {
    return CopyFromGuest(Pointer, GuestAddress, sizeof(*Pointer));
  }

  InvalidRuntimeContext();
}

extern "C" FEX_DEFAULT_VISIBILITY WafexThunkStringReadResult
WafexReadThunkString(char* Local, uint64_t GuestAddress, std::size_t Capacity,
                       std::size_t* StringLength) noexcept {
  if (StringLength == nullptr || WafexValidateUserRange(StringLength, sizeof(*StringLength)) != 0 ||
      Local == nullptr || Capacity == 0) {
    InvalidRuntimeContext();
  }
  IsValidLocalRange(Local, Capacity);

  for (std::size_t Offset = 0; Offset < Capacity; ++Offset) {
    if (Offset > std::numeric_limits<uint64_t>::max() - GuestAddress) {
      // Route address wrap through the normal guest fault recorder.
      char Byte {};
      (void)CopyFromGuest(&Byte, std::numeric_limits<uint64_t>::max(), sizeof(Byte));
      return WafexThunkStringReadResult::GuestFault;
    }

    if (!CopyFromGuest(&Local[Offset], GuestAddress + Offset, sizeof(Local[Offset]))) {
      return WafexThunkStringReadResult::GuestFault;
    }
    if (Local[Offset] == '\0') {
      *StringLength = Offset;
      return WafexThunkStringReadResult::Success;
    }
  }

  return WafexThunkStringReadResult::TooLong;
}

extern "C" FEX_DEFAULT_VISIBILITY bool Wasm64WriteThunkResult(uint64_t GuestAddress, const void* Local, std::size_t Size) noexcept {
  return CopyToGuest(GuestAddress, Local, Size);
}

extern "C" FEX_DEFAULT_VISIBILITY void WafexRecordThunkWriteFault(uint64_t GuestAddress) noexcept {
  CpuStateFrame* Frame = GetFrame();
  RecordGuestPageFault(Frame, {GuestAddress, false}, true);
}

extern "C" FEX_DEFAULT_VISIBILITY bool
Wasm64ValidateThunkResultRange(uint64_t GuestBase, std::size_t ResultOffset, std::size_t Size, uint64_t* ResultAddress) noexcept {
  if (ResultAddress == nullptr || WafexValidateUserRange(ResultAddress, sizeof(*ResultAddress)) != 0) {
    InvalidRuntimeContext();
  }

  CpuStateFrame* Frame = GetFrame();
  const uint64_t Offset64 = static_cast<uint64_t>(ResultOffset);
  if (Offset64 > std::numeric_limits<uint64_t>::max() - GuestBase) {
    const GuestRangeFault Fault {std::numeric_limits<uint64_t>::max(), false};
    RecordGuestPageFault(Frame, Fault, true);
    return false;
  }

  const uint64_t Address = GuestBase + Offset64;
  GuestRangeFault Fault {};
  if (!ValidateGuestRange(Frame, Address, Size, WasmGuestAddressSpace::Write, Fault)) {
    RecordGuestPageFault(Frame, Fault, true);
    return false;
  }

  *ResultAddress = Address;
  return true;
}

extern "C" FEX_DEFAULT_VISIBILITY void
WafexTrackGuestDirtyRange(uint64_t GuestBase, uint64_t Size) noexcept {
  auto* AddressSpace = GetFrame()->WasmAddressSpace;
  const uint64_t Identity = AddressSpace != nullptr ? AddressSpace->GetIdentity() : 0;
  FEXCore::CPU::TrackGuestDirtyRange(
    GuestBase, Size, Identity,
    [AddressSpace]() noexcept { return AddressSpace != nullptr ? AddressSpace->GetFlatWritePagesFast() : nullptr; },
    [AddressSpace]() noexcept { return AddressSpace != nullptr ? AddressSpace->GetFlatDirtyFlagsFast() : nullptr; });
}

extern "C" FEX_DEFAULT_VISIBILITY void
WafexUntrackGuestDirtyRange(uint64_t GuestBase, uint64_t Size) noexcept {
  auto* AddressSpace = GetFrame()->WasmAddressSpace;
  const uint64_t Identity = AddressSpace != nullptr ? AddressSpace->GetIdentity() : 0;
  FEXCore::CPU::UntrackGuestDirtyRange(
    GuestBase, Size, Identity,
    [AddressSpace]() noexcept { return AddressSpace != nullptr ? AddressSpace->GetFlatWritePagesFast() : nullptr; },
    [AddressSpace]() noexcept { return AddressSpace != nullptr ? AddressSpace->GetFlatDirtyFlagsFast() : nullptr; });
}

extern "C" FEX_DEFAULT_VISIBILITY void
WafexMarkGuestDirtyRange(uint64_t GuestBase, uint64_t Size) noexcept {
  auto* AddressSpace = GetFrame()->WasmAddressSpace;
  const uint64_t Identity = AddressSpace != nullptr ? AddressSpace->GetIdentity() : 0;
  FEXCore::CPU::MarkGuestDirtyRange(GuestBase, Size, Identity);
}

namespace {
struct TrackedDirtySnapshotRollback final {
  uint64_t GuestAddress;
  uint64_t Size;
  uint64_t AddressSpaceIdentity;
  const std::vector<uint8_t>& DirtyPages;
  bool Armed {true};

  ~TrackedDirtySnapshotRollback() {
    if (Armed) {
      FEXCore::CPU::RestoreTrackedDirtyRange(GuestAddress, Size, AddressSpaceIdentity, DirtyPages);
    }
  }

  void Commit() noexcept {
    Armed = false;
  }
};
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY bool
WafexDiffAndCopyGuestMappedRange(uint64_t GuestAddress, void* HostBase, std::size_t Size,
                                   WafexDirtySpanCallback Callback, void* UserData) noexcept {
  if (Size == 0) {
    return true;
  }
  CpuStateFrame* Frame = GetFrame();
  IsValidLocalRange(HostBase, Size);

  const uint64_t Size64 = static_cast<uint64_t>(Size);
  if (Size64 > std::numeric_limits<uint64_t>::max() - GuestAddress) {
    RecordGuestPageFault(Frame, {std::numeric_limits<uint64_t>::max(), false}, false);
    return false;
  }
  const uint64_t End = GuestAddress + Size64;
  auto* HostBytes = static_cast<uint8_t*>(HostBase);

  constexpr std::size_t kPageBytes = 4096;
  static thread_local std::vector<FEX::HLE::ThunkDirtyRunQueue::Run> PendingRuns;
  std::size_t RunStart = 0;
  std::size_t RunLen = 0;
  auto DispatchPendingRuns = [&]() noexcept {
    if (Callback) {
      FEX::HLE::ThunkDirtyRunQueue::DispatchRuns(
        PendingRuns, [Callback, UserData](std::size_t Off, std::size_t Len) noexcept { Callback(Off, Len, UserData); });
    } else {
      PendingRuns.clear();
    }
  };
  auto FlushRun = [&]() noexcept {
    if (RunLen > 0) {
      if (Callback) {
        Callback(RunStart, RunLen, UserData);
      }
      RunLen = 0;
    }
  };
  auto DiffSpan = [&](const uint8_t* GuestBytes, std::size_t BaseOffset, std::size_t SpanLen) noexcept {
    for (std::size_t Off = 0; Off < SpanLen; Off += kPageBytes) {
      const std::size_t PageLen = std::min(SpanLen - Off, kPageBytes);
      const std::size_t Pos = BaseOffset + Off;
      if (std::memcmp(GuestBytes + Off, HostBytes + Pos, PageLen) != 0) {
        std::memcpy(HostBytes + Pos, GuestBytes + Off, PageLen);
        if (RunLen == 0) {
          RunStart = Pos;
        }
        RunLen += PageLen;
      } else {
        FlushRun();
      }
    }
  };

  static thread_local std::vector<uint8_t> TrackedDirtyPages;
  TrackedDirtyPages.clear();
  bool TrackedAnyDirty = false;
  WasmGuestAddressSpace* AddressSpace = Frame->WasmAddressSpace;
  const uint64_t AddressSpaceIdentity = AddressSpace != nullptr ? AddressSpace->GetIdentity() : 0;
  if (FEXCore::CPU::SnapshotAndClearTrackedDirtyRange(
        GuestAddress, Size64, AddressSpaceIdentity, TrackedDirtyPages, TrackedAnyDirty,
        [AddressSpace]() noexcept -> std::atomic<uint64_t>* {
          return AddressSpace != nullptr ? AddressSpace->GetFlatWritePagesFast() : nullptr;
        },
        [AddressSpace]() noexcept -> std::atomic<uint8_t>* {
          return AddressSpace != nullptr ? AddressSpace->GetFlatDirtyFlagsFast() : nullptr;
        })) {
    if (!TrackedAnyDirty) {
      return true;
    }
    TrackedDirtySnapshotRollback Rollback {GuestAddress, Size64, AddressSpaceIdentity, TrackedDirtyPages};

    const uint64_t AlignedBase = GuestAddress & ~FEXCore::CPU::WasmMemoryPageMask;
    auto IsSliceDirty = [&](uint64_t SliceStart, std::size_t SliceLen) noexcept -> bool {
      const std::size_t FirstIdx = static_cast<std::size_t>((SliceStart - AlignedBase) >> FEXCore::CPU::WasmMemoryPageShift);
      const std::size_t LastIdx =
        static_cast<std::size_t>(((SliceStart + SliceLen - 1) - AlignedBase) >> FEXCore::CPU::WasmMemoryPageShift);
      for (std::size_t Idx = FirstIdx; Idx <= LastIdx; ++Idx) {
        if (TrackedDirtyPages[Idx] != 0) {
          return true;
        }
      }
      return false;
    };

    bool HandledWithPermissions = false;
    bool TrackedSucceeded = true;
    {
      FEXCore::CPU::WasmGuestMemoryReadGuard Guard;
      if (WasmGuestAddressSpace* AddressSpace = Frame->WasmAddressSpace;
          AddressSpace != nullptr && AddressSpace->PermissionsEnabledLocked(Guard)) {
        HandledWithPermissions = true;
        FEX::HLE::ThunkDirtyRunQueue::RunRecorder Recorder {PendingRuns};
        const auto Check = AddressSpace->CheckLocked(GuestAddress, Size64, WasmGuestAddressSpace::Read, Guard);
        if (Check.Kind != WasmGuestAddressSpace::CheckKind::None) {
          RecordGuestPageFault(Frame,
                               {Check.Address, Check.Kind == WasmGuestAddressSpace::CheckKind::Protection,
                                Check.Kind == WasmGuestAddressSpace::CheckKind::BusError},
                               false);
          TrackedSucceeded = false;
        } else {
          auto* FlatRP = AddressSpace->GetFlatReadPagesFast();
          for (std::size_t Off = 0; Off < Size && TrackedSucceeded; Off += kPageBytes) {
            const std::size_t PageLen = std::min(Size - Off, kPageBytes);
            const uint64_t PageAddr = GuestAddress + Off;
            if (!IsSliceDirty(PageAddr, PageLen)) {
              Recorder.Break();
              continue;
            }

            // O(1) FlatReadPages fast path for aligned 32-bit pages: avoids
            // per-page VMA lookup and user-range validation on cached pages.
            if (FlatRP != nullptr && PageAddr >= FEXCore::CPU::WasmMemoryPageSize &&
                (PageAddr + PageLen) <= (uint64_t {1} << 32) &&
                ((PageAddr & FEXCore::CPU::WasmMemoryPageMask) + PageLen) <= FEXCore::CPU::WasmMemoryPageSize) {
              const uint64_t HostPage = FlatRP[PageAddr >> FEXCore::CPU::WasmMemoryPageShift].load(std::memory_order_relaxed);
              if (HostPage != 0) {
                const auto* Backing = reinterpret_cast<const uint8_t*>(
                  static_cast<uintptr_t>(HostPage + (PageAddr & FEXCore::CPU::WasmMemoryPageMask)));
                if (!Recorder.DiffAndCopy(Backing, HostBytes, Off, PageLen)) {
                  TrackedSucceeded = false;
                }
                continue;
              }
            }

            std::size_t SubOff = 0;
            while (SubOff < PageLen) {
              const uint64_t Cursor = PageAddr + SubOff;
              const uint64_t Remaining = PageLen - SubOff;
              const auto Translation = AddressSpace->TranslateReadLocked(Cursor, Remaining, Guard);
              if (Translation.Kind != WasmGuestAddressSpace::CheckKind::None || Translation.Length == 0 ||
                  Translation.Length > Remaining || Translation.Length > SIZE_MAX) {
                Recorder.Break();
                RecordGuestPageFault(
                    Frame,
                    {Translation.Kind == WasmGuestAddressSpace::CheckKind::None ? Cursor : Translation.Address,
                     Translation.Kind == WasmGuestAddressSpace::CheckKind::Protection,
                     Translation.Kind == WasmGuestAddressSpace::CheckKind::BusError},
                    false);
                TrackedSucceeded = false;
                break;
              }

              const std::size_t SpanLen = static_cast<std::size_t>(Translation.Length);
              const std::size_t Pos = Off + SubOff;
              if (Translation.AuxiliaryReadBacking) {
                alignas(16) uint8_t AuxPage[kPageBytes];
                auto DstSpan = std::span<std::byte> {reinterpret_cast<std::byte*>(AuxPage), SpanLen};
                if (Translation.AuxiliaryReadBacking->Read(Translation.HostAddress, DstSpan) != 0) {
                  Recorder.Break();
                  RecordGuestPageFault(Frame, {Cursor, false, true}, false);
                  TrackedSucceeded = false;
                  break;
                }
                if (!Recorder.DiffAndCopy(AuxPage, HostBytes, Pos, SpanLen)) {
                  TrackedSucceeded = false;
                  break;
                }
              } else {
                if (Translation.HostAddress > UINTPTR_MAX) {
                  Recorder.Break();
                  RecordGuestPageFault(Frame, {Cursor, false}, false);
                  TrackedSucceeded = false;
                  break;
                }
                const auto* Backing = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(Translation.HostAddress));
                if (WafexValidateUserRange(Backing, SpanLen) != 0) {
                  Recorder.Break();
                  uint64_t InvalidOffset = 0;
                  const uint64_t PageCount = static_cast<uint64_t>(__builtin_wasm_memory_size(0));
                  if (Translation.HostAddress != 0 && (Translation.HostAddress >> WasmPageShift) < PageCount &&
                      PageCount <= (std::numeric_limits<uint64_t>::max() >> WasmPageShift)) {
                    InvalidOffset = (PageCount << WasmPageShift) - Translation.HostAddress;
                  }
                  RecordGuestPageFault(Frame, {Cursor + InvalidOffset, false}, false);
                  TrackedSucceeded = false;
                  break;
                }
                if (!Recorder.DiffAndCopy(Backing, HostBytes, Pos, SpanLen)) {
                  TrackedSucceeded = false;
                  break;
                }
              }
              SubOff += SpanLen;
            }
          }
        }
      }
    }
    if (HandledWithPermissions) {
      if (TrackedSucceeded) {
        Rollback.Commit();
      }
      // Dispatch every span already copied into HostBytes even on partial
      // failure so callers never lose notifications for mutated bytes.
      DispatchPendingRuns();
      return TrackedSucceeded;
    }

    if (GuestAddress == 0) {
      RecordGuestPageFault(Frame, {GuestAddress, false}, false);
      return false;
    }
    const uint64_t LastByte = End - 1;
    const uint64_t PageCount = static_cast<uint64_t>(__builtin_wasm_memory_size(0));
    if ((LastByte >> WasmPageShift) >= PageCount) {
      uint64_t FaultAddress = GuestAddress;
      if ((GuestAddress >> WasmPageShift) < PageCount &&
          PageCount <= (std::numeric_limits<uint64_t>::max() >> WasmPageShift)) {
        FaultAddress = PageCount << WasmPageShift;
      }
      RecordGuestPageFault(Frame, {FaultAddress, false}, false);
      return false;
    }

    const auto* Backing = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(GuestAddress));
    for (std::size_t Off = 0; Off < Size; Off += kPageBytes) {
      const std::size_t PageLen = std::min(Size - Off, kPageBytes);
      if (!IsSliceDirty(GuestAddress + Off, PageLen)) {
        FlushRun();
        continue;
      }
      if (std::memcmp(Backing + Off, HostBytes + Off, PageLen) != 0) {
        std::memcpy(HostBytes + Off, Backing + Off, PageLen);
        if (RunLen == 0) {
          RunStart = Off;
        }
        RunLen += PageLen;
      } else {
        FlushRun();
      }
    }
    FlushRun();
    Rollback.Commit();
    return true;
  }

  FEXCore::CPU::WasmGuestMemoryReadGuard Guard;
  if (WasmGuestAddressSpace* AddressSpace = Frame->WasmAddressSpace;
      AddressSpace != nullptr && AddressSpace->PermissionsEnabledLocked(Guard)) {
    const auto Check = AddressSpace->CheckLocked(GuestAddress, Size64, WasmGuestAddressSpace::Read, Guard);
    if (Check.Kind != WasmGuestAddressSpace::CheckKind::None) {
      RecordGuestPageFault(Frame,
                           {Check.Address, Check.Kind == WasmGuestAddressSpace::CheckKind::Protection,
                            Check.Kind == WasmGuestAddressSpace::CheckKind::BusError},
                           false);
      return false;
    }

    uint64_t Cursor = GuestAddress;
    while (Cursor < End) {
      const uint64_t Remaining = End - Cursor;
      const auto Translation = AddressSpace->TranslateReadLocked(Cursor, Remaining, Guard);
      if (Translation.Kind != WasmGuestAddressSpace::CheckKind::None || Translation.Length == 0 ||
          Translation.Length > Remaining || Translation.Length > SIZE_MAX) {
        RecordGuestPageFault(
            Frame,
            {Translation.Kind == WasmGuestAddressSpace::CheckKind::None ? Cursor : Translation.Address,
             Translation.Kind == WasmGuestAddressSpace::CheckKind::Protection,
             Translation.Kind == WasmGuestAddressSpace::CheckKind::BusError},
            false);
        return false;
      }

      const std::size_t BaseOffset = static_cast<std::size_t>(Cursor - GuestAddress);
      const std::size_t SpanLen = static_cast<std::size_t>(Translation.Length);
      if (Translation.AuxiliaryReadBacking) {
        alignas(16) uint8_t AuxPage[kPageBytes];
        for (std::size_t Off = 0; Off < SpanLen; Off += kPageBytes) {
          const std::size_t PageLen = std::min(SpanLen - Off, kPageBytes);
          const std::size_t Pos = BaseOffset + Off;
          auto DstSpan = std::span<std::byte> {reinterpret_cast<std::byte*>(AuxPage), PageLen};
          if (Translation.AuxiliaryReadBacking->Read(Translation.HostAddress + Off, DstSpan) != 0) {
            FlushRun();
            RecordGuestPageFault(Frame, {Cursor + Off, false, true}, false);
            return false;
          }
          if (std::memcmp(AuxPage, HostBytes + Pos, PageLen) != 0) {
            std::memcpy(HostBytes + Pos, AuxPage, PageLen);
            if (RunLen == 0) {
              RunStart = Pos;
            }
            RunLen += PageLen;
          } else {
            FlushRun();
          }
        }
      } else {
        if (Translation.HostAddress > UINTPTR_MAX) {
          FlushRun();
          RecordGuestPageFault(Frame, {Cursor, false}, false);
          return false;
        }
        const auto* Backing = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(Translation.HostAddress));
        if (WafexValidateUserRange(Backing, SpanLen) != 0) {
          FlushRun();
          uint64_t InvalidOffset = 0;
          const uint64_t PageCount = static_cast<uint64_t>(__builtin_wasm_memory_size(0));
          if (Translation.HostAddress != 0 && (Translation.HostAddress >> WasmPageShift) < PageCount &&
              PageCount <= (std::numeric_limits<uint64_t>::max() >> WasmPageShift)) {
            InvalidOffset = (PageCount << WasmPageShift) - Translation.HostAddress;
          }
          RecordGuestPageFault(Frame, {Cursor + InvalidOffset, false}, false);
          return false;
        }
        DiffSpan(Backing, BaseOffset, SpanLen);
      }
      Cursor += Translation.Length;
    }
    FlushRun();
    return true;
  }

  if (GuestAddress == 0) {
    RecordGuestPageFault(Frame, {GuestAddress, false}, false);
    return false;
  }
  const uint64_t LastByte = End - 1;
  const uint64_t PageCount = static_cast<uint64_t>(__builtin_wasm_memory_size(0));
  if ((LastByte >> WasmPageShift) >= PageCount) {
    uint64_t FaultAddress = GuestAddress;
    if ((GuestAddress >> WasmPageShift) < PageCount &&
        PageCount <= (std::numeric_limits<uint64_t>::max() >> WasmPageShift)) {
      FaultAddress = PageCount << WasmPageShift;
    }
    RecordGuestPageFault(Frame, {FaultAddress, false}, false);
    return false;
  }

  const auto* Backing = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(GuestAddress));
  DiffSpan(Backing, 0, Size);
  FlushRun();
  return true;
}
