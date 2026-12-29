// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestMemory.h"
#include "GuestAtomic.h"
#include "Interface/Core/Helpers/CodeInvalidation.h"
#include "Interface/Core/FrameProfile.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#if defined(ARCHITECTURE_wasm64)
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestAuxiliaryReadBacking.h"
#include "Interface/Core/Runtime/GuestBacking.h"
#endif

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <csignal>
#include <cstring>
#include <limits>
#include <span>

namespace FEXCore::CPU {
using GuestAtomic::ApplyAtomicOperation;
using GuestAtomic::ExecuteFastPathAtomic;
using GuestAtomic::IsValidAtomicOperation;
using GuestAtomic::ShouldWriteAtomic;
using GuestAtomic::WidthMask;
namespace {
  constinit thread_local WasmJitExecutionState ThreadJitExecutionState {};

#if defined(ARCHITECTURE_wasm64)
  void InvalidateSmcRanges(FEXCore::Core::CpuStateFrame* Frame,
                           const std::array<WasmGuestAddressSpace::SmcInvalidationRange, 8>& Ranges,
                           size_t Count, bool Overflowed, uint64_t FallbackAddress, uint64_t FallbackLength) noexcept {
    if (Overflowed) {
      const uint64_t PageStart = FallbackAddress & ~WasmMemoryPageMask;
      const uint64_t LastByte = (FallbackLength > 0 && FallbackLength - 1 <= std::numeric_limits<uint64_t>::max() - FallbackAddress)
                                  ? (FallbackAddress + FallbackLength - 1)
                                  : std::numeric_limits<uint64_t>::max();
      const uint64_t PageEnd = (LastByte & ~WasmMemoryPageMask);
      const uint64_t TotalLen = (PageEnd >= PageStart && PageEnd - PageStart <= std::numeric_limits<uint64_t>::max() - WasmMemoryPageSize)
                                  ? (PageEnd - PageStart + WasmMemoryPageSize)
                                  : WasmMemoryPageSize;
      WafexInvalidateCodeRange(Frame, PageStart, TotalLen);
      return;
    }
    for (size_t i = 0; i < Count; ++i) {
      WafexInvalidateCodeRange(Frame, Ranges[i].Base, Ranges[i].Length);
    }
  }

  bool ShouldRestartOnSmcWrite(const FEXCore::Core::CpuStateFrame* Frame) noexcept {
    return ThreadJitExecutionState.InJitBlock && !ThreadJitExecutionState.InSingleStep &&
           Frame != nullptr && Frame->WasmSyscallDepth == 0;
  }

  void RecordSmcRestart(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address) noexcept {
    Frame->SynchronousFaultData = {};
    Frame->SynchronousFaultData.FaultToTopAndGeneratedException = true;
    Frame->SynchronousFaultData.Signal = 0;
    Frame->WasmMemoryFaultAddress = Address;
  }
#endif
} // namespace

WasmJitExecutionState& WafexGetThreadJitExecutionState() noexcept {
  return ThreadJitExecutionState;
}

void MarkFrameDirtyRange(Core::CpuStateFrame* Frame, uint64_t Address, uint64_t Size) noexcept {
  uint64_t Identity {};
#if defined(ARCHITECTURE_wasm64)
  if (Frame && Frame->WasmAddressSpace) {
    Identity = Frame->WasmAddressSpace->GetIdentity();
  }
#else
  (void)Frame;
#endif
  MarkGuestDirtyRange(Address, Size, Identity);
}

namespace {
#if defined(ARCHITECTURE_wasm64)
  constinit thread_local WasmMemoryPageCache ThreadGuestMemoryPageCache {};

  struct WasmTrackedWriteSlot {
    uint64_t GuestPage {};
    uint64_t HostPage {};
    uint64_t Identity {};
    uint64_t Seq {};
    uint64_t TrackedEpoch {};
    std::atomic<uint8_t>* DirtyByte {};
  };
  constexpr size_t TrackedWriteCacheSize = 8;
  constinit thread_local std::array<WasmTrackedWriteSlot, TrackedWriteCacheSize> ThreadTrackedWriteCache {};

  uint64_t TryTrackedFastWrite(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, uint32_t Width,
                               uint64_t Seq, std::atomic<uint8_t>*& OutDirtyByte) noexcept {
    if (__builtin_expect(Frame->WasmAddressSpace == nullptr ||
                         ActiveTrackedDirtyRangeCount.load(std::memory_order_relaxed) == 0, 0)) {
      return 0;
    }
    const uint64_t PageOffset = Address & WasmMemoryPageMask;
    if (Address < WasmMemoryPageSize || (PageOffset + Width) > WasmMemoryPageSize) {
      return 0;
    }
    const uint64_t GuestPage = Address - PageOffset;
    const uint64_t Identity = Frame->WasmAddressSpace->GetIdentity();
    const uint64_t TrackedEpoch = GlobalTrackedDirtyRangeEpoch.load(std::memory_order_relaxed);
    const auto& Slot = ThreadTrackedWriteCache[(GuestPage >> WasmMemoryPageShift) & (TrackedWriteCacheSize - 1)];
    if (__builtin_expect(Slot.GuestPage == GuestPage &&
                         Slot.Seq == Seq &&
                         Slot.TrackedEpoch == TrackedEpoch &&
                         Slot.Identity == Identity &&
                         Slot.DirtyByte != nullptr, 1)) {
      OutDirtyByte = Slot.DirtyByte;
      return Slot.HostPage + PageOffset;
    }
    return 0;
  }

  void RecordTrackedWriteSlot(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestPage, uint64_t HostPage,
                              std::atomic<uint8_t>* DirtyByte) noexcept {
    if (DirtyByte == nullptr || Frame->WasmAddressSpace == nullptr || GuestPage == 0 || HostPage == 0) {
      return;
    }
    const uint64_t Seq = GlobalGuestMemorySeq.load(std::memory_order_relaxed);
    if ((Seq & 1ULL) != 0) {
      return;
    }
    const uint64_t Identity = Frame->WasmAddressSpace->GetIdentity();
    const uint64_t TrackedEpoch = GlobalTrackedDirtyRangeEpoch.load(std::memory_order_relaxed);
    ThreadTrackedWriteCache[(GuestPage >> WasmMemoryPageShift) & (TrackedWriteCacheSize - 1)] = {
      GuestPage, HostPage, Identity, Seq, TrackedEpoch, DirtyByte};
  }

  uint64_t TryFastPathAddress(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, uint32_t Width,
                              uint32_t RequiredPerm) noexcept {
    if (__builtin_expect(Frame->WasmAddressSpace == nullptr, 0)) {
      return 0;
    }
    const uint64_t Seq = GlobalGuestMemorySeq.load(std::memory_order_acquire);
    if (__builtin_expect((Seq & 1ULL) != 0, 0)) {
      return 0;
    }
    return ThreadGuestMemoryPageCache.Lookup(
      Address, Width, RequiredPerm, Frame->WasmAddressSpace->GetIdentity(), Seq,
      GlobalWasmActiveThreadCount.load(std::memory_order_acquire));
  }
#endif

#if defined(ARCHITECTURE_wasm64)
  constexpr uint32_t WasmPageShift = 16;
  struct AuxiliaryWriteSpan {
    const WasmGuestAuxiliaryReadBacking* Backing {};
    uint64_t Offset {};
    uint32_t GuestOffset {};
    uint32_t Length {};
  };
#else
  struct AuxiliaryWriteSpan {};
#endif
  using AuxiliaryWriteSpans = std::array<AuxiliaryWriteSpan, 16>;

  void RequireFrame(FEXCore::Core::CpuStateFrame* Frame) noexcept {
    if (__builtin_expect(Frame == nullptr || Frame->Thread == nullptr, 0)) {
      __builtin_trap();
    }
  }

  void ClearFault(FEXCore::Core::CpuStateFrame* Frame) noexcept {
    if (__builtin_expect(Frame->SynchronousFaultData.FaultToTopAndGeneratedException ||
                         Frame->WasmMemoryFaultAddress != 0, 0)) {
      Frame->SynchronousFaultData = {};
      Frame->WasmMemoryFaultAddress = 0;
    }
  }

  bool IsValidWidth(uint32_t Width, bool Vector) noexcept {
    if (Vector) {
      return Width == 1 || Width == 2 || Width == 4 || Width == 8 || Width == 16;
    }
    return Width == 1 || Width == 2 || Width == 4 || Width == 8;
  }

  bool IsValidRange(uint64_t Address, uint32_t Width, uint64_t& FaultAddress) noexcept {
    FaultAddress = Address;
    if (Address == 0 || Width == 0 || static_cast<uint64_t>(Width - 1) > std::numeric_limits<uint64_t>::max() - Address) {
      return false;
    }
    const uint64_t LastByte = Address + Width - 1;

#if defined(ARCHITECTURE_wasm64)
    const uint64_t PageCount = static_cast<uint64_t>(__builtin_wasm_memory_size(0));
    if ((LastByte >> WasmPageShift) < PageCount) {
      return true;
    }

    // Report the first byte beyond the current linear-memory extent when the
    // access starts inside memory and crosses its end.
    if ((Address >> WasmPageShift) < PageCount && PageCount <= (std::numeric_limits<uint64_t>::max() >> WasmPageShift)) {
      FaultAddress = PageCount << WasmPageShift;
    }
    return false;
#else
    if (Address > std::numeric_limits<uintptr_t>::max() || LastByte > std::numeric_limits<uintptr_t>::max()) {
      if (Address <= std::numeric_limits<uintptr_t>::max() && std::numeric_limits<uintptr_t>::max() < std::numeric_limits<uint64_t>::max()) {
        FaultAddress = static_cast<uint64_t>(std::numeric_limits<uintptr_t>::max()) + 1;
      }
      return false;
    }
    return true;
#endif
  }

  uint8_t* GuestBytes(uint64_t Address) noexcept {
    return reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(Address));
  }

#if defined(ARCHITECTURE_wasm64)
  template<typename GuardT>
  void PopulateFastPathPageLocked(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address,
                                  const GuardT& Guard, uint32_t RequiredPerm) noexcept {
    if (Frame->WasmAddressSpace == nullptr) {
      return;
    }
    const uint64_t GuestPage = Address & ~WasmMemoryPageMask;
    if (GuestPage == 0) {
      return;
    }
    const auto Info = Frame->WasmAddressSpace->TryGetFastPathPageLocked(GuestPage, Guard);
    if (!Info) {
      return;
    }
    uint64_t FaultAddr {};
    if (!IsValidRange(Info->HostPage, static_cast<uint32_t>(WasmMemoryPageSize), FaultAddr)) {
      return;
    }
    const uint64_t Seq = GlobalGuestMemorySeq.load(std::memory_order_acquire);
    if ((Seq & 1ULL) != 0) {
      return;
    }
    ThreadGuestMemoryPageCache.Insert(GuestPage, Info->HostPage, Info->Perms, Frame->WasmAddressSpace->GetIdentity(),
                                      Seq, RequiredPerm);
    if (GuestPage >= WasmMemoryPageSize && GuestPage < (uint64_t {1} << 32)) {
      const size_t PageIdx = static_cast<size_t>(GuestPage >> WasmMemoryPageShift);
      auto StoreFlatEntries = [&](uint32_t FlatPerms, bool TagTrackedWrite) noexcept {
        if ((FlatPerms & WasmGuestAddressSpace::Read) != 0) {
          if (auto* RP = Frame->WasmAddressSpace->GetFlatReadPagesFast()) {
            RP[PageIdx].store(Info->HostPage, std::memory_order_release);
          }
        }
        if ((FlatPerms & WasmGuestAddressSpace::Write) != 0) {
          if (auto* WP = Frame->WasmAddressSpace->GetFlatWritePagesFast()) {
            const uint64_t Entry = TagTrackedWrite ? (Info->HostPage | FlatWritePageTrackedBit) : Info->HostPage;
            WP[PageIdx].store(Entry, std::memory_order_release);
          }
        }
      };
      if (__builtin_expect(ActiveTrackedDirtyRangeCount.load(std::memory_order_relaxed) != 0, 0)) {
        TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
        uint32_t FlatPerms = Info->Perms;
        bool TagTrackedWrite = false;
        const uint64_t Identity = Frame->WasmAddressSpace->GetIdentity();
        if (IsGuestPageTrackedLocked(Identity, GuestPage)) {
          if ((FlatPerms & WasmGuestAddressSpace::Write) != 0 &&
              Frame->WasmAddressSpace->GetFlatDirtyFlagsFast() != nullptr &&
              CanUseFlatDirtyFlagLocked(Identity, GuestPage)) {
            TagTrackedWrite = true;
          } else {
            FlatPerms &= ~uint32_t {WasmGuestAddressSpace::Write};
          }
        }
        StoreFlatEntries(FlatPerms, TagTrackedWrite);
      } else {
        StoreFlatEntries(Info->Perms, false);
      }
    }
  }
#endif

  void RecordPageFault(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, bool IsWrite, bool IsProtectionFault = false,
                       uint32_t RegionProtection = 0) noexcept {
    Frame->SynchronousFaultData = {};
    auto& Fault = Frame->SynchronousFaultData;
    Fault.FaultToTopAndGeneratedException = true;
    Fault.Signal = SIGSEGV;
    Fault.TrapNo = 14; // x86 #PF
    Fault.si_code = IsProtectionFault ? SEGV_ACCERR : SEGV_MAPERR;
    // x86 #PF error-code U/S=1 for guest user access, W/R=1 for writes.
    // x86 reports the P bit for a protection violation only when the guest
    // mapping has some present permission. PROT_NONE is mapped for SIGSEGV
    // classification but faults with P=0, as it does on a native x86 host.
    Fault.err_code = static_cast<uint16_t>(0x4 | (IsWrite ? 0x2 : 0) | (IsProtectionFault && RegionProtection != 0 ? 0x1 : 0));
    Frame->WasmMemoryFaultAddress = Address;
  }

  void RecordBusError(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, bool IsWrite) noexcept {
    Frame->SynchronousFaultData = {};
    auto& Fault = Frame->SynchronousFaultData;
    Fault.FaultToTopAndGeneratedException = true;
    Fault.Signal = SIGBUS;
    Fault.TrapNo = 14; // x86 #PF: the file mapping exists but has no backing page.
    Fault.si_code = BUS_ADRERR;
    // Keep the x86 page-fault user and write bits accurate. Bus errors are
    // reported only after the address-space permission check succeeds.
    Fault.err_code = static_cast<uint16_t>(0x4 | (IsWrite ? 0x2 : 0));
    Frame->WasmMemoryFaultAddress = Address;
  }

  template<typename GuardT>
  bool CheckGuestMemoryAccess(FEXCore::Core::CpuStateFrame* Frame, const GuardT& Guard, uint64_t Address, uint32_t Width,
                              bool IsWrite, std::array<uint8_t*, 16>& BytePointers, uint8_t** Contiguous = nullptr,
                              std::array<uint8_t, 16>* ReadScratch = nullptr, AuxiliaryWriteSpans* AuxiliaryWrites = nullptr,
                              uint32_t* AuxiliaryWriteCount = nullptr, bool MarkCow = true,
                              bool* RequiresWriteTracking = nullptr) noexcept {
    if (AuxiliaryWriteCount != nullptr) {
      *AuxiliaryWriteCount = 0;
    }
    if (RequiresWriteTracking != nullptr) {
      *RequiresWriteTracking = false;
    }
#if defined(ARCHITECTURE_wasm64)
    if (auto* AddressSpace = Frame->WasmAddressSpace; AddressSpace != nullptr && AddressSpace->PermissionsEnabledLocked(Guard)) {
      const uint32_t RequiredProtection = IsWrite ? WasmGuestAddressSpace::Write : WasmGuestAddressSpace::Read;
      // A full translation already proves the permissions for this span.
      // Keep the range walk for incomplete accesses, exclusive stores and
      // wraparound. No writes or dirty tracking take place during translation.
      const bool OrdinaryStore = IsWrite && RequiresWriteTracking && !AuxiliaryWrites;
      const bool TranslateFirst = (!IsWrite || OrdinaryStore) && Width != 0 && Width <= std::numeric_limits<uint64_t>::max() - Address;
      WasmGuestAddressSpace::TranslationResult FirstSpan {};
      if (TranslateFirst) {
        FirstSpan = IsWrite ? AddressSpace->TranslateLocked(Address, Width, RequiredProtection, Guard)
                            : AddressSpace->TranslateReadLocked(Address, Width, Guard);
      }
      if (!TranslateFirst || FirstSpan.Kind != WasmGuestAddressSpace::CheckKind::None || FirstSpan.Length != Width) {
        const auto Result = AddressSpace->CheckLocked(Address, Width, RequiredProtection, Guard);
        if (Result.Kind != WasmGuestAddressSpace::CheckKind::None) {
          if (Result.Kind == WasmGuestAddressSpace::CheckKind::BusError) {
            RecordBusError(Frame, Result.Address, IsWrite);
            return false;
          }
          const bool IsProtectionFault = Result.Kind == WasmGuestAddressSpace::CheckKind::Protection;
          RecordPageFault(Frame, Result.Address, IsWrite, IsProtectionFault, Result.Protection);
          return false;
        }
      }

      // A mapped guest address is not necessarily its Wasm linear-memory
      // offset. Preflight every backing span and retain byte pointers so a
      // cross-region store/RMW cannot partially modify guest memory.
      uint64_t GuestCursor = Address;
      uint32_t TranslatedBytes = 0;
      while (TranslatedBytes < Width) {
        const uint32_t Remaining = Width - TranslatedBytes;
        WasmGuestAddressSpace::TranslationResult Translation {};
        if (TranslatedBytes == 0 && TranslateFirst) {
          Translation = FirstSpan;
        } else if (IsWrite && AuxiliaryWrites != nullptr) {
          Translation = AddressSpace->TranslateWriteLocked(GuestCursor, Remaining, Guard);
        } else if (IsWrite) {
          Translation = AddressSpace->TranslateLocked(GuestCursor, Remaining, RequiredProtection, Guard);
        } else {
          Translation = AddressSpace->TranslateReadLocked(GuestCursor, Remaining, Guard);
        }
        if (Translation.Kind != WasmGuestAddressSpace::CheckKind::None || Translation.Length == 0 || Translation.Length > Remaining) {
          if (Translation.Kind == WasmGuestAddressSpace::CheckKind::BusError) {
            RecordBusError(Frame, Translation.Address, IsWrite);
            return false;
          }
          const bool IsProtectionFault = Translation.Kind == WasmGuestAddressSpace::CheckKind::Protection;
          const uint64_t FaultAddress = Translation.Kind == WasmGuestAddressSpace::CheckKind::None ? GuestCursor : Translation.Address;
          RecordPageFault(Frame, FaultAddress, IsWrite, IsProtectionFault, Translation.Protection);
          return false;
        }

        if (Translation.AuxiliaryReadBacking != nullptr) {
          if (IsWrite) {
            if (RequiresWriteTracking != nullptr) {
              *RequiresWriteTracking = true;
            }
            if (AuxiliaryWrites == nullptr || AuxiliaryWriteCount == nullptr ||
                !Translation.AuxiliaryReadBacking->IsWritable() ||
                !Translation.AuxiliaryReadBacking->Contains(Translation.HostAddress, Translation.Length) ||
                *AuxiliaryWriteCount >= AuxiliaryWrites->size()) {
              RecordBusError(Frame, GuestCursor, true);
              return false;
            }
            (*AuxiliaryWrites)[*AuxiliaryWriteCount] = {
              Translation.AuxiliaryReadBacking,
              Translation.HostAddress,
              TranslatedBytes,
              static_cast<uint32_t>(Translation.Length),
            };
            ++*AuxiliaryWriteCount;
            for (uint32_t Index = 0; Index < Translation.Length; ++Index) {
              BytePointers[TranslatedBytes + Index] = nullptr;
            }
          } else {
            if (ReadScratch == nullptr) {
              RecordBusError(Frame, GuestCursor, false);
              return false;
            }
            auto* ScratchBytes = ReadScratch->data() + TranslatedBytes;
            auto ScratchSpan = std::as_writable_bytes(std::span<uint8_t, 16> {*ReadScratch})
                                 .subspan(TranslatedBytes, static_cast<std::size_t>(Translation.Length));
            if (Translation.AuxiliaryReadBacking->Read(Translation.HostAddress, ScratchSpan) != 0) {
              RecordBusError(Frame, GuestCursor, false);
              return false;
            }
            if (Contiguous && TranslatedBytes == 0 && Translation.Length == Width) {
              *Contiguous = ScratchBytes;
            } else {
              for (uint32_t Index = 0; Index < Translation.Length; ++Index) {
                BytePointers[TranslatedBytes + Index] = ScratchBytes + Index;
              }
            }
          }
          TranslatedBytes += static_cast<uint32_t>(Translation.Length);
          GuestCursor += Translation.Length;
          continue;
        }

        uint64_t HostFaultAddress {};
        if (!IsValidRange(Translation.HostAddress, static_cast<uint32_t>(Translation.Length), HostFaultAddress)) {
          const uint64_t HostOffset = HostFaultAddress >= Translation.HostAddress ? HostFaultAddress - Translation.HostAddress : 0;
          const uint64_t GuestOffset = HostOffset < Translation.Length ? HostOffset : Translation.Length - 1;
          RecordPageFault(Frame, GuestCursor + GuestOffset, IsWrite);
          return false;
        }

        auto* HostBytes = GuestBytes(Translation.HostAddress);
        if (IsWrite && Translation.RequiresWriteTracking && RequiresWriteTracking != nullptr) {
          *RequiresWriteTracking = true;
        }
        if (Contiguous && TranslatedBytes == 0 && Translation.Length == Width) {
          *Contiguous = HostBytes;
        } else {
          for (uint32_t Index = 0; Index < Translation.Length; ++Index) {
            BytePointers[TranslatedBytes + Index] = HostBytes + Index;
          }
        }
        TranslatedBytes += static_cast<uint32_t>(Translation.Length);
        GuestCursor += Translation.Length;
      }
      if constexpr (std::is_same_v<GuardT, WasmGuestMemoryGuard>) {
        if (IsWrite && MarkCow) {
          AddressSpace->MarkPrivateFileCowLocked(Address, Width, Guard);
        }
      }
      return true;
    }
#else
    (void)Guard;
    (void)ReadScratch;
    (void)AuxiliaryWrites;
    (void)AuxiliaryWriteCount;
    (void)MarkCow;
#endif

    uint64_t FaultAddress {};
    if (!IsValidRange(Address, Width, FaultAddress)) {
      RecordPageFault(Frame, FaultAddress, IsWrite);
      return false;
    }
    auto* HostBytes = GuestBytes(Address);
    if (Contiguous) {
      *Contiguous = HostBytes;
    } else {
      for (uint32_t Index = 0; Index < Width; ++Index) {
        BytePointers[Index] = HostBytes + Index;
      }
    }
    return true;
  }

  bool WriteAuxiliarySpans(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, const AuxiliaryWriteSpans& Spans,
                           uint32_t SpanCount, const std::array<uint8_t, 16>& Bytes) noexcept {
#if defined(ARCHITECTURE_wasm64)
    for (uint32_t Index = 0; Index < SpanCount; ++Index) {
      const auto& Span = Spans[Index];
      const auto BytesToWrite = std::as_bytes(std::span<const uint8_t> {Bytes.data() + Span.GuestOffset, Span.Length});
      // The backing may have committed a prefix even when Write reports an error.
      // Record the validated attempt while the caller's WasmGuestMemoryGuard is held.
      MarkFrameDirtyRange(Frame, GuestAddress + Span.GuestOffset, Span.Length);
      if (Span.Backing->Write(Span.Offset, BytesToWrite) != 0) {
        RecordBusError(Frame, GuestAddress + Span.GuestOffset, true);
        return false;
      }
    }
#else
    (void)Frame;
    (void)GuestAddress;
    (void)Spans;
    (void)SpanCount;
    (void)Bytes;
#endif
    return true;
  }

  void RecordGeneralProtectionFault(FEXCore::Core::CpuStateFrame* Frame) noexcept {
    Frame->SynchronousFaultData = {};
    auto& Fault = Frame->SynchronousFaultData;
    Fault.FaultToTopAndGeneratedException = true;
    Fault.Signal = SIGSEGV;
    Fault.TrapNo = 13; // x86 #GP
    Fault.si_code = SI_KERNEL;
    Fault.err_code = 0;
    Frame->WasmMemoryFaultAddress = 0;
  }

  uint64_t ReadLittleEndian(const std::array<uint8_t*, 16>& Bytes, uint32_t Width) noexcept {
    uint64_t Value {};
    for (uint32_t Index = 0; Index < Width; ++Index) {
      Value |= static_cast<uint64_t>(*Bytes[Index]) << (Index * 8);
    }
    return Value;
  }

  void WriteLittleEndian(const std::array<uint8_t*, 16>& Bytes, uint64_t Value, uint32_t Width) noexcept {
    for (uint32_t Index = 0; Index < Width; ++Index) {
      *Bytes[Index] = static_cast<uint8_t>(Value >> (Index * 8));
    }
  }

  template<typename T>
  T ReadUnaligned(const uint8_t* Bytes) noexcept {
    T Value;
    std::memcpy(&Value, Bytes, sizeof(Value));
    return Value;
  }

  uint64_t ReadContiguousScalar(const uint8_t* Bytes, uint32_t Width) noexcept {
    switch (Width) {
    case 1: return ReadUnaligned<uint8_t>(Bytes);
    case 2: return ReadUnaligned<uint16_t>(Bytes);
    case 4: return ReadUnaligned<uint32_t>(Bytes);
    case 8: return ReadUnaligned<uint64_t>(Bytes);
    }
    __builtin_unreachable();
  }

  template<typename T>
  void WriteUnaligned(uint8_t* Bytes, uint64_t Scalar) noexcept {
    auto Value = static_cast<T>(Scalar);
    std::memcpy(Bytes, &Value, sizeof(Value));
  }

  void WriteContiguousScalar(uint8_t* Bytes, uint64_t Value, uint32_t Width) noexcept {
    switch (Width) {
    case 1: return WriteUnaligned<uint8_t>(Bytes, Value);
    case 2: return WriteUnaligned<uint16_t>(Bytes, Value);
    case 4: return WriteUnaligned<uint32_t>(Bytes, Value);
    case 8: return WriteUnaligned<uint64_t>(Bytes, Value);
    }
    __builtin_unreachable();
  }

  bool EqualBytes(const uint8_t* Left, const uint8_t* Right, uint32_t Width) noexcept {
    for (uint32_t Index = 0; Index < Width; ++Index) {
      if (Left[Index] != Right[Index]) {
        return false;
      }
    }
    return true;
  }
  [[gnu::noinline]] uint64_t WafexMemoryLoadSlow(uint64_t Address, FEXCore::Core::CpuStateFrame* Frame, uint32_t Width) noexcept {
    WasmGuestMemoryReadGuard Guard;
    std::array<uint8_t*, 16> BytePointers;
    std::array<uint8_t, 16> ReadScratch;
    uint8_t* Contiguous = nullptr;
    auto** ContiguousResult = std::endian::native == std::endian::little ? &Contiguous : nullptr;
    if (!CheckGuestMemoryAccess(Frame, Guard, Address, Width, false, BytePointers, ContiguousResult, &ReadScratch)) {
      return 0;
    }
#if defined(ARCHITECTURE_wasm64)
    if (Contiguous != nullptr) {
      PopulateFastPathPageLocked(Frame, Address, Guard, WasmGuestAddressSpace::Read);
    }
#endif
    return Contiguous ? ReadContiguousScalar(Contiguous, Width) : ReadLittleEndian(BytePointers, Width);
  }

#if defined(ARCHITECTURE_wasm64)
  // This is only an address prediction. A stale value cannot authorize a
  // write: TryStoreFileLocked checks the current mapping, host offset,
  // permissions, COW state and code tracking under the same read guard.
  struct FileWriteHint {
    uint64_t GuestPage {};
    uint64_t HostBase {};
  };
  constinit thread_local FileWriteHint ThreadFileWriteHint {};

  bool CommitFileStore(WasmGuestAddressSpace& Space, const WasmGuestMemoryReadGuard& Guard, uint64_t Address,
                       uint64_t HostAddress, const void* Value, uint32_t Width) noexcept {
    if (!Space.TryStoreFileLocked(Address, HostAddress, {static_cast<const uint8_t*>(Value), Width}, Guard)) {
      return false;
    }
    bool WasTracked {};
    (void)MarkGuestDirtyRangeUnderReadLock(Address, Width, Space.GetIdentity(), WasTracked);
    return true;
  }

  bool TryHintedFileStore(FEXCore::Core::CpuStateFrame* Frame, const WasmGuestMemoryReadGuard& Guard,
                          uint64_t Address, const void* Value, uint32_t Width) noexcept {
    const auto& Hint = ThreadFileWriteHint;
    const uint64_t Offset = Address - Hint.GuestPage;
    if (!Hint.HostBase || Offset > WasmMemoryPageSize - Width) {
      return false;
    }
    auto* Space = Frame->WasmAddressSpace;
    const auto HostAddress = Hint.HostBase + Offset;
    uint64_t Fault {};
    return Space && HostAddress >= Hint.HostBase && IsValidRange(HostAddress, Width, Fault) &&
           CommitFileStore(*Space, Guard, Address, HostAddress, Value, Width);
  }

  // Only ordinary stores with a complete, contiguous translation can avoid
  // dropping the JIT reader and quiescing other threads for file bookkeeping.
  bool TryStoreFile(FEXCore::Core::CpuStateFrame* Frame, const WasmGuestMemoryReadGuard& Guard,
                    uint64_t Address, const uint8_t* Contiguous, const void* Value, uint32_t Width) noexcept {
    auto* Space = Frame->WasmAddressSpace;
    const auto HostAddress = reinterpret_cast<uintptr_t>(Contiguous);
    if (!Contiguous || !Space || !CommitFileStore(*Space, Guard, Address, HostAddress, Value, Width)) {
      return false;
    }
    const auto Offset = Address & WasmMemoryPageMask;
    ThreadFileWriteHint = {Address - Offset, HostAddress > Offset ? HostAddress - Offset : 0};
    return true;
  }

  // A speculative page translation never reports a fault. On a partial
  // span the scalar loop must still commit the accessible prefix and leave
  // the precise restart address and remaining count in the guest state.
  bool CanUseBulkSpan(const WasmGuestAddressSpace::TranslationResult& Span, uint32_t Length) noexcept {
    uint64_t Fault {};
    return Span.Kind == WasmGuestAddressSpace::CheckKind::None && Span.Length == Length &&
           !Span.AuxiliaryReadBacking && IsValidRange(Span.HostAddress, Length, Fault);
  }

  bool TryBulkFileStore(WasmGuestAddressSpace& Space, const WasmGuestMemoryReadGuard& Guard, uint64_t Dst,
                        uint32_t Length, std::span<const uint8_t> Source) noexcept {
    const auto Span = Space.TranslateLocked(Dst, Length, WasmGuestAddressSpace::Write, Guard);
    if (!Span.RequiresWriteTracking || !CanUseBulkSpan(Span, Length) ||
        !Space.TryStoreFileLocked(Dst, Span.HostAddress, Source, Guard, Length)) {
      return false;
    }
    bool WasTracked {};
    (void)MarkGuestDirtyRangeUnderReadLock(Dst, Length, Space.GetIdentity(), WasTracked);
    return true;
  }

  // Fuse only a prefix of a guest loop. Preflight one more iteration than
  // we commit: that iteration runs in the original IR and reconstructs all
  // live outputs (including flags) before the next poll or possible fault.
  template<WasmScalarLoop Mode>
  uint64_t TryScalarLoopPrefix(uint64_t Dst, uint64_t Input, uint64_t Bytes, FEXCore::Core::CpuStateFrame* Frame) noexcept {
    constexpr bool Copy = Mode == WasmScalarLoop::CopyDword;
    constexpr uint32_t Stride = Copy ? 4 : 16;
    constexpr auto Limit = std::numeric_limits<uint32_t>::max();
    auto* Space = Frame->WasmAddressSpace;
    if (!Space || !ThreadJitExecutionState.InJitBlock || ThreadJitExecutionState.InSingleStep ||
        !ThreadJitReaderLockState.Depth || Frame->State.flags[FEXCore::X86State::RFLAG_TF_RAW_LOC] ||
        Dst > Limit || (Dst & 3) || Bytes > Limit - Dst || Bytes % Stride ||
        (Copy && (Input > Limit || (Input & 3) || Bytes > Limit - Input))) {
      return Bytes;
    }
    // The loop header has already charged the iteration that will run in IR.
    const uint64_t Budget = uint64_t {Frame->CooperativeDispatchBudget} + 1;
    uint64_t Available = std::min(Bytes, WasmMemoryPageSize - (Dst & WasmMemoryPageMask));
    if constexpr (Copy) {
      Available = std::min(Available, WasmMemoryPageSize - (Input & WasmMemoryPageMask));
    }
    const auto Iterations = static_cast<uint32_t>(std::min(Available / Stride, Budget));
    if (Iterations < 4) {
      return Bytes;
    }

    WasmGuestMemoryReadGuard Guard;
    if (!Space->PermissionsEnabledLocked(Guard)) {
      return Bytes;
    }
    const auto Checked = Iterations * Stride;
    const auto Prefix = Checked - Stride;
    std::span<const uint8_t> Source {reinterpret_cast<const uint8_t*>(&Input), 4};
    if constexpr (Copy) {
      const auto Read = Space->TranslateReadLocked(Input, Checked, Guard);
      if (!CanUseBulkSpan(Read, Checked) || (Read.HostAddress & 3)) {
        return Bytes;
      }
      Source = {GuestBytes(Read.HostAddress), Prefix};
    }
    const auto Write = Space->TranslateLocked(Dst, Checked, WasmGuestAddressSpace::Write, Guard);
    if (!CanUseBulkSpan(Write, Checked) || (Write.HostAddress & 3)) {
      return Bytes;
    }
    // A sole guest thread can use the page-local REP implementation. Check
    // translated addresses: two mappings may alias the same file bytes, and
    // a forward copy can read a word just written by an earlier iteration.
    const auto SrcHost = reinterpret_cast<uintptr_t>(Source.data());
    const bool Propagates = Copy && Write.HostAddress > SrcHost && Write.HostAddress - SrcHost < Prefix;
    const bool Ordered = Propagates || GlobalWasmActiveThreadCount.load(std::memory_order_acquire) != 1;
    const FileBackingDetail::PageStore Store {Source, Prefix, Ordered};
    if (Write.RequiresWriteTracking ? !Space->TryStoreFilePageLocked(Dst, Write.HostAddress, Store, Guard)
                                    : !Store.Commit(Write.HostAddress)) {
      return Bytes;
    }
    bool WasTracked {};
    (void)MarkGuestDirtyRangeUnderReadLock(Dst, Prefix, Space->GetIdentity(), WasTracked);
    Frame->CooperativeDispatchBudget -= Iterations - 1;
    return Bytes - Prefix;
  }
#endif

  [[gnu::noinline]] bool AccessWasmGuestIntegerStoreSlow(uint64_t Address, uint64_t Value, FEXCore::Core::CpuStateFrame* Frame,
                                                         uint32_t Width, bool Write) noexcept {
    {
      WasmGuestMemoryReadGuard ReadGuard;
      std::array<uint8_t*, 16> BytePointers;
      uint8_t* Contiguous = nullptr;
      auto** ContiguousResult = std::endian::native == std::endian::little ? &Contiguous : nullptr;
      bool RequiresWriteTracking = false;
      if (CheckGuestMemoryAccess(Frame, ReadGuard, Address, Width, true, BytePointers, ContiguousResult, nullptr, nullptr,
                                 nullptr, false, &RequiresWriteTracking)) {
#if defined(ARCHITECTURE_wasm64)
        if (RequiresWriteTracking && Write && TryStoreFile(Frame, ReadGuard, Address, Contiguous, &Value, Width)) {
          return true;
        }
#endif
        if (!RequiresWriteTracking) {
          if (!Write) {
            return true;
          }
#if defined(ARCHITECTURE_wasm64)
          bool WasTracked = false;
          const uint64_t Identity = Frame->WasmAddressSpace != nullptr ? Frame->WasmAddressSpace->GetIdentity() : 0;
          std::atomic<uint8_t>* DirtyByte = MarkGuestDirtyRangeUnderReadLock(Address, Width, Identity, WasTracked);
#else
          MarkFrameDirtyRange(Frame, Address, Width);
#endif
          if (Contiguous) {
            WriteContiguousScalar(Contiguous, Value, Width);
          } else {
            for (uint32_t Index = 0; Index < Width; ++Index) {
              *BytePointers[Index] = static_cast<uint8_t>(Value >> (Index * 8));
            }
          }
#if defined(ARCHITECTURE_wasm64)
          if (Contiguous) {
            if (WasTracked && DirtyByte != nullptr &&
                ((Address & WasmMemoryPageMask) + Width) <= WasmMemoryPageSize) {
              RecordTrackedWriteSlot(Frame, Address & ~WasmMemoryPageMask,
                                     reinterpret_cast<uintptr_t>(Contiguous) & ~WasmMemoryPageMask, DirtyByte);
            }
            PopulateFastPathPageLocked(Frame, Address, ReadGuard, WasmGuestAddressSpace::Write);
          }
#endif
          return true;
        }
      } else {
        ClearFault(Frame);
      }
    }

    bool SmcRestart = false;
    bool Result = false;
#if defined(ARCHITECTURE_wasm64)
    std::array<WasmGuestAddressSpace::SmcInvalidationRange, 8> SmcRanges {};
    size_t SmcRangeCount = 0;
    bool SmcOverflowed = false;
#endif
    {
      WasmGuestMemoryGuard Guard;
      std::array<uint8_t*, 16> BytePointers;
      AuxiliaryWriteSpans AuxiliaryWrites {};
      uint32_t AuxiliaryWriteCount {};
      uint8_t* Contiguous = nullptr;
      auto** ContiguousResult = std::endian::native == std::endian::little ? &Contiguous : nullptr;
      if (!CheckGuestMemoryAccess(Frame, Guard, Address, Width, true, BytePointers, ContiguousResult, nullptr, &AuxiliaryWrites,
                                  &AuxiliaryWriteCount, false)) {
        return false;
      }
      if (!Write) {
        return true;
      }

#if defined(ARCHITECTURE_wasm64)
      if (Frame->WasmAddressSpace != nullptr && Frame->WasmAddressSpace->GetTrackedCodePageCountFast() != 0) {
        SmcRangeCount = Frame->WasmAddressSpace->ConsumeTrackedCodePagesLocked(Address, Width, SmcRanges, SmcOverflowed, Guard);
        if (SmcRangeCount != 0 && ShouldRestartOnSmcWrite(Frame)) {
          SmcRestart = true;
        }
      }
#endif
      if (!SmcRestart) {
        std::array<uint8_t, 16> Bytes {};
        for (uint32_t Index = 0; Index < Width; ++Index) {
          Bytes[Index] = static_cast<uint8_t>(Value >> (Index * 8));
        }
        if (!WriteAuxiliarySpans(Frame, Address, AuxiliaryWrites, AuxiliaryWriteCount, Bytes)) {
          return false;
        }
        if (Frame->WasmAddressSpace != nullptr) {
          Frame->WasmAddressSpace->MarkPrivateFileCowLocked(Address, Width, Guard);
        }
        if (Contiguous && AuxiliaryWriteCount == 0) {
          WriteContiguousScalar(Contiguous, Value, Width);
        } else {
          for (uint32_t Index = 0; Index < Width; ++Index) {
            if (BytePointers[Index] != nullptr) {
              *BytePointers[Index] = Bytes[Index];
            }
          }
        }
        MarkFrameDirtyRange(Frame, Address, Width);
        if (Frame->WasmAddressSpace != nullptr) {
          Frame->WasmAddressSpace->MarkSharedFileWriteLocked(Address, Width, Guard);
        }
#if defined(ARCHITECTURE_wasm64)
        if (Contiguous && AuxiliaryWriteCount == 0) {
          PopulateFastPathPageLocked(Frame, Address, Guard, WasmGuestAddressSpace::Write);
        }
#endif
        Result = true;
      }
    }
#if defined(ARCHITECTURE_wasm64)
    if (SmcRangeCount != 0) {
      InvalidateSmcRanges(Frame, SmcRanges, SmcRangeCount, SmcOverflowed, Address, Width);
    }
    if (SmcRestart) {
      RecordSmcRestart(Frame, Address);
      return false;
    }
#endif
    return Result;
  }

  [[gnu::noinline]] WasmGuestMemoryVector WafexMemoryLoadVectorSlow(uint64_t Address, FEXCore::Core::CpuStateFrame* Frame,
                                                                      uint32_t Width) noexcept {
    WasmGuestMemoryReadGuard Guard;
    std::array<uint8_t*, 16> BytePointers {};
    std::array<uint8_t, 16> ReadScratch;
    uint8_t* Contiguous = nullptr;
    auto** ContiguousResult = std::endian::native == std::endian::little ? &Contiguous : nullptr;
    if (!CheckGuestMemoryAccess(Frame, Guard, Address, Width, false, BytePointers, ContiguousResult, &ReadScratch)) {
      return WasmGuestMemoryVector {};
    }
    std::array<uint8_t, 16> Bytes {};
    if (Contiguous != nullptr) {
      std::memcpy(Bytes.data(), Contiguous, Width);
#if defined(ARCHITECTURE_wasm64)
      PopulateFastPathPageLocked(Frame, Address, Guard, WasmGuestAddressSpace::Read);
#endif
    } else {
      for (uint32_t Index = 0; Index < Width; ++Index) {
        Bytes[Index] = *BytePointers[Index];
      }
    }
    return std::bit_cast<WasmGuestMemoryVector>(Bytes);
  }

  [[gnu::noinline]] void WafexMemoryStoreVectorSlow(uint64_t Address, WasmGuestMemoryVector Value,
                                                      FEXCore::Core::CpuStateFrame* Frame, uint32_t Width) noexcept {
    {
      WasmGuestMemoryReadGuard ReadGuard;
      std::array<uint8_t*, 16> BytePointers {};
      uint8_t* Contiguous = nullptr;
      auto** ContiguousResult = std::endian::native == std::endian::little ? &Contiguous : nullptr;
      bool RequiresWriteTracking = false;
      if (CheckGuestMemoryAccess(Frame, ReadGuard, Address, Width, true, BytePointers, ContiguousResult, nullptr, nullptr,
                                 nullptr, false, &RequiresWriteTracking)) {
#if defined(ARCHITECTURE_wasm64)
        if (RequiresWriteTracking && TryStoreFile(Frame, ReadGuard, Address, Contiguous, &Value, Width)) {
          return;
        }
#endif
        if (!RequiresWriteTracking) {
          const auto Bytes = std::bit_cast<std::array<uint8_t, 16>>(Value);
          if (Contiguous != nullptr) {
#if defined(ARCHITECTURE_wasm64)
            bool WasTracked = false;
            const uint64_t Identity = Frame->WasmAddressSpace != nullptr ? Frame->WasmAddressSpace->GetIdentity() : 0;
            std::atomic<uint8_t>* DirtyByte = MarkGuestDirtyRangeUnderReadLock(Address, Width, Identity, WasTracked);
#else
            MarkFrameDirtyRange(Frame, Address, Width);
#endif
            std::memcpy(Contiguous, Bytes.data(), Width);
#if defined(ARCHITECTURE_wasm64)
            if (WasTracked && DirtyByte != nullptr &&
                ((Address & WasmMemoryPageMask) + Width) <= WasmMemoryPageSize) {
              RecordTrackedWriteSlot(Frame, Address & ~WasmMemoryPageMask,
                                     reinterpret_cast<uintptr_t>(Contiguous) & ~WasmMemoryPageMask, DirtyByte);
            }
            PopulateFastPathPageLocked(Frame, Address, ReadGuard, WasmGuestAddressSpace::Write);
#endif
          } else {
            MarkFrameDirtyRange(Frame, Address, Width);
            for (uint32_t Index = 0; Index < Width; ++Index) {
              *BytePointers[Index] = Bytes[Index];
            }
          }
          return;
        }
      } else {
        ClearFault(Frame);
      }
    }

    bool SmcRestart = false;
#if defined(ARCHITECTURE_wasm64)
    std::array<WasmGuestAddressSpace::SmcInvalidationRange, 8> SmcRanges {};
    size_t SmcRangeCount = 0;
    bool SmcOverflowed = false;
#endif
    {
      WasmGuestMemoryGuard Guard;
      std::array<uint8_t*, 16> BytePointers {};
      AuxiliaryWriteSpans AuxiliaryWrites {};
      uint32_t AuxiliaryWriteCount {};
      uint8_t* Contiguous = nullptr;
      auto** ContiguousResult = std::endian::native == std::endian::little ? &Contiguous : nullptr;
      if (!CheckGuestMemoryAccess(Frame, Guard, Address, Width, true, BytePointers, ContiguousResult, nullptr, &AuxiliaryWrites,
                                  &AuxiliaryWriteCount, false)) {
        return;
      }
#if defined(ARCHITECTURE_wasm64)
      if (Frame->WasmAddressSpace != nullptr && Frame->WasmAddressSpace->GetTrackedCodePageCountFast() != 0) {
        SmcRangeCount = Frame->WasmAddressSpace->ConsumeTrackedCodePagesLocked(Address, Width, SmcRanges, SmcOverflowed, Guard);
        if (SmcRangeCount != 0 && ShouldRestartOnSmcWrite(Frame)) {
          SmcRestart = true;
        }
      }
#endif
      if (!SmcRestart) {
        const auto Bytes = std::bit_cast<std::array<uint8_t, 16>>(Value);
        if (!WriteAuxiliarySpans(Frame, Address, AuxiliaryWrites, AuxiliaryWriteCount, Bytes)) {
          return;
        }
        if (Frame->WasmAddressSpace != nullptr) {
          Frame->WasmAddressSpace->MarkPrivateFileCowLocked(Address, Width, Guard);
        }
        if (Contiguous != nullptr && AuxiliaryWriteCount == 0) {
          std::memcpy(Contiguous, Bytes.data(), Width);
          MarkFrameDirtyRange(Frame, Address, Width);
#if defined(ARCHITECTURE_wasm64)
          PopulateFastPathPageLocked(Frame, Address, Guard, WasmGuestAddressSpace::Write);
#endif
        } else {
          for (uint32_t Index = 0; Index < Width; ++Index) {
            if (BytePointers[Index] != nullptr) {
              *BytePointers[Index] = Bytes[Index];
            }
          }
          MarkFrameDirtyRange(Frame, Address, Width);
        }
        if (Frame->WasmAddressSpace != nullptr) {
          Frame->WasmAddressSpace->MarkSharedFileWriteLocked(Address, Width, Guard);
        }
      }
    }
#if defined(ARCHITECTURE_wasm64)
    if (SmcRangeCount != 0) {
      InvalidateSmcRanges(Frame, SmcRanges, SmcRangeCount, SmcOverflowed, Address, Width);
    }
    if (SmcRestart) {
      RecordSmcRestart(Frame, Address);
    }
#endif
  }

  template<bool Profiled>
  [[gnu::always_inline]] inline uint64_t WafexMemoryLoadImpl(uint64_t Address, FEXCore::Core::CpuStateFrame* Frame,
                                                               uint32_t Width,
                                                               [[maybe_unused]] const WasmMemoryHelperSample& Sample) noexcept {
    RequireFrame(Frame);
    ClearFault(Frame);
    if (__builtin_expect(!IsValidWidth(Width, false), 0)) {
      __builtin_trap();
    }

#if defined(ARCHITECTURE_wasm64)
    if (std::endian::native == std::endian::little && __builtin_expect(Frame->WasmAddressSpace != nullptr, 1)) {
      const bool HoldsJitRead = ThreadJitReaderLockState.Depth != 0;
      const uint64_t Seq1 = GlobalGuestMemorySeq.load(HoldsJitRead ? std::memory_order_relaxed : std::memory_order_acquire);
      if (__builtin_expect(HoldsJitRead || (Seq1 & 1ULL) == 0, 1)) {
        const uint64_t FastHostAddr = ThreadGuestMemoryPageCache.Lookup(
          Address, Width, WasmGuestAddressSpace::Read, Frame->WasmAddressSpace->GetIdentity(), Seq1,
          GlobalWasmActiveThreadCount.load(std::memory_order_relaxed));
        if (__builtin_expect(FastHostAddr != 0, 1)) {
          const uint64_t Value = ReadContiguousScalar(GuestBytes(FastHostAddr), Width);
          if (HoldsJitRead) {
            if (Address >= WasmMemoryPageSize && Address < (uint64_t {1} << 32)) {
              if (auto* RP = Frame->WasmAddressSpace->GetFlatReadPagesFast()) {
                RP[Address >> WasmMemoryPageShift].store(FastHostAddr & ~WasmMemoryPageMask, std::memory_order_release);
              }
            }
            if constexpr (Profiled) {
              WafexRecordMemoryHelperFastReturn(Sample);
            }
            return Value;
          }
          std::atomic_signal_fence(std::memory_order_acquire);
          if (__builtin_expect(GlobalGuestMemorySeq.load(std::memory_order_acquire) == Seq1, 1)) {
            if constexpr (Profiled) {
              WafexRecordMemoryHelperFastReturn(Sample);
            }
            return Value;
          }
        }
      }
    }
#endif

    if constexpr (Profiled) {
      WafexBeginMemoryHelperSlowPath(Sample);
    }
    const uint64_t Value = WafexMemoryLoadSlow(Address, Frame, Width);
    if constexpr (Profiled) {
      WafexFinishMemoryHelperSlowPath(Sample);
    }
    return Value;
  }

  template<bool Profiled>
  [[gnu::always_inline]] inline bool AccessWasmGuestIntegerStoreImpl(
    uint64_t Address, uint64_t Value, FEXCore::Core::CpuStateFrame* Frame, uint32_t Width, bool Write,
    [[maybe_unused]] const WasmMemoryHelperSample& Sample) {
    RequireFrame(Frame);
    ClearFault(Frame);
    if (__builtin_expect(!IsValidWidth(Width, false), 0)) {
      __builtin_trap();
    }

#if defined(ARCHITECTURE_wasm64)
    if (Write && std::endian::native == std::endian::little) {
      bool FastReturn = false;
      {
        const bool InJitRead = ThreadJitReaderLockState.Depth != 0;
        WasmGuestMemoryReadGuard ReadGuard(!InJitRead && GlobalWasmActiveThreadCount.load(std::memory_order_acquire) > 1);
        const uint64_t Seq = GlobalGuestMemorySeq.load(InJitRead ? std::memory_order_relaxed : std::memory_order_acquire);
        std::atomic<uint8_t>* TrackedDirtyByte = nullptr;
        if ((Seq & 1ULL) == 0) {
          if (const uint64_t TrackedHostAddr = TryTrackedFastWrite(Frame, Address, Width, Seq, TrackedDirtyByte);
              __builtin_expect(TrackedHostAddr != 0, 0)) {
            if (__builtin_expect(TrackedDirtyByte->load(std::memory_order_relaxed) == 0, 0)) {
              TrackedDirtyByte->store(1, std::memory_order_release);
              std::atomic_thread_fence(std::memory_order_release);
            }
            WriteContiguousScalar(GuestBytes(TrackedHostAddr), Value, Width);
            if constexpr (Profiled) {
              FastReturn = true;
            } else {
              return true;
            }
          } else if (const uint64_t FastHostAddr = TryFastPathAddress(Frame, Address, Width, WasmGuestAddressSpace::Write);
                     __builtin_expect(FastHostAddr != 0, 1)) {
            WriteContiguousScalar(GuestBytes(FastHostAddr), Value, Width);
            if (Address >= WasmMemoryPageSize && Address < (uint64_t {1} << 32) && Frame->WasmAddressSpace != nullptr) {
              if (auto* WP = Frame->WasmAddressSpace->GetFlatWritePagesFast()) {
                WP[Address >> WasmMemoryPageShift].store(FastHostAddr & ~WasmMemoryPageMask, std::memory_order_release);
              }
            }
            if constexpr (Profiled) {
              FastReturn = true;
            } else {
              return true;
            }
          } else if (TryHintedFileStore(Frame, ReadGuard, Address, &Value, Width)) {
            if constexpr (Profiled) {
              FastReturn = true;
            } else {
              return true;
            }
          }
        }
      }
      if constexpr (Profiled) {
        if (FastReturn) {
          WafexRecordMemoryHelperFastReturn(Sample);
          return true;
        }
      }
    }
#endif

    if constexpr (Profiled) {
      WafexBeginMemoryHelperSlowPath(Sample);
    }
    const bool Result = AccessWasmGuestIntegerStoreSlow(Address, Value, Frame, Width, Write);
    if constexpr (Profiled) {
      WafexFinishMemoryHelperSlowPath(Sample);
    }
    return Result;
  }

  template<bool Profiled>
  [[gnu::always_inline]] inline WasmGuestMemoryVector WafexMemoryLoadVectorImpl(
    uint64_t Address, FEXCore::Core::CpuStateFrame* Frame, uint32_t Width,
    [[maybe_unused]] const WasmMemoryHelperSample& Sample) noexcept {
    RequireFrame(Frame);
    ClearFault(Frame);
    if (__builtin_expect(!IsValidWidth(Width, true), 0)) {
      __builtin_trap();
    }

#if defined(ARCHITECTURE_wasm64)
    if (std::endian::native == std::endian::little && __builtin_expect(Frame->WasmAddressSpace != nullptr, 1)) {
      const bool HoldsJitRead = ThreadJitReaderLockState.Depth != 0;
      const uint64_t Seq1 = GlobalGuestMemorySeq.load(HoldsJitRead ? std::memory_order_relaxed : std::memory_order_acquire);
      if (__builtin_expect(HoldsJitRead || (Seq1 & 1ULL) == 0, 1)) {
        const uint64_t FastHostAddr = ThreadGuestMemoryPageCache.Lookup(
          Address, Width, WasmGuestAddressSpace::Read, Frame->WasmAddressSpace->GetIdentity(), Seq1,
          GlobalWasmActiveThreadCount.load(std::memory_order_relaxed));
        if (__builtin_expect(FastHostAddr != 0, 1)) {
          std::array<uint8_t, 16> Bytes {};
          std::memcpy(Bytes.data(), GuestBytes(FastHostAddr), Width);
          if (HoldsJitRead) {
            if (Address >= WasmMemoryPageSize && Address < (uint64_t {1} << 32)) {
              if (auto* RP = Frame->WasmAddressSpace->GetFlatReadPagesFast()) {
                RP[Address >> WasmMemoryPageShift].store(FastHostAddr & ~WasmMemoryPageMask, std::memory_order_release);
              }
            }
            if constexpr (Profiled) {
              WafexRecordMemoryHelperFastReturn(Sample);
            }
            return std::bit_cast<WasmGuestMemoryVector>(Bytes);
          }
          std::atomic_signal_fence(std::memory_order_acquire);
          if (__builtin_expect(GlobalGuestMemorySeq.load(std::memory_order_acquire) == Seq1, 1)) {
            if constexpr (Profiled) {
              WafexRecordMemoryHelperFastReturn(Sample);
            }
            return std::bit_cast<WasmGuestMemoryVector>(Bytes);
          }
        }
      }
    }
#endif

    if constexpr (Profiled) {
      WafexBeginMemoryHelperSlowPath(Sample);
    }
    const WasmGuestMemoryVector Value = WafexMemoryLoadVectorSlow(Address, Frame, Width);
    if constexpr (Profiled) {
      WafexFinishMemoryHelperSlowPath(Sample);
    }
    return Value;
  }

  template<bool Profiled>
  [[gnu::always_inline]] inline void WafexMemoryStoreVectorImpl(
    uint64_t Address, WasmGuestMemoryVector Value, FEXCore::Core::CpuStateFrame* Frame, uint32_t Width,
    [[maybe_unused]] const WasmMemoryHelperSample& Sample) {
    RequireFrame(Frame);
    ClearFault(Frame);
    if (__builtin_expect(!IsValidWidth(Width, true), 0)) {
      __builtin_trap();
    }

#if defined(ARCHITECTURE_wasm64)
    if (std::endian::native == std::endian::little) {
      bool FastReturn = false;
      {
        const bool InJitRead = ThreadJitReaderLockState.Depth != 0;
        WasmGuestMemoryReadGuard ReadGuard(!InJitRead && GlobalWasmActiveThreadCount.load(std::memory_order_acquire) > 1);
        const uint64_t Seq = GlobalGuestMemorySeq.load(InJitRead ? std::memory_order_relaxed : std::memory_order_acquire);
        std::atomic<uint8_t>* TrackedDirtyByte = nullptr;
        if ((Seq & 1ULL) == 0) {
          if (const uint64_t TrackedHostAddr = TryTrackedFastWrite(Frame, Address, Width, Seq, TrackedDirtyByte);
              __builtin_expect(TrackedHostAddr != 0, 0)) {
            const auto Bytes = std::bit_cast<std::array<uint8_t, 16>>(Value);
            if (__builtin_expect(TrackedDirtyByte->load(std::memory_order_relaxed) == 0, 0)) {
              TrackedDirtyByte->store(1, std::memory_order_release);
              std::atomic_thread_fence(std::memory_order_release);
            }
            std::memcpy(GuestBytes(TrackedHostAddr), Bytes.data(), Width);
            if constexpr (Profiled) {
              FastReturn = true;
            } else {
              return;
            }
          } else if (const uint64_t FastHostAddr = TryFastPathAddress(Frame, Address, Width, WasmGuestAddressSpace::Write);
                     __builtin_expect(FastHostAddr != 0, 1)) {
            const auto Bytes = std::bit_cast<std::array<uint8_t, 16>>(Value);
            std::memcpy(GuestBytes(FastHostAddr), Bytes.data(), Width);
            if (Address >= WasmMemoryPageSize && Address < (uint64_t {1} << 32) && Frame->WasmAddressSpace != nullptr) {
              if (auto* WP = Frame->WasmAddressSpace->GetFlatWritePagesFast()) {
                WP[Address >> WasmMemoryPageShift].store(FastHostAddr & ~WasmMemoryPageMask, std::memory_order_release);
              }
            }
            if constexpr (Profiled) {
              FastReturn = true;
            } else {
              return;
            }
          } else if (TryHintedFileStore(Frame, ReadGuard, Address, &Value, Width)) {
            if constexpr (Profiled) {
              FastReturn = true;
            } else {
              return;
            }
          }
        }
      }
      if constexpr (Profiled) {
        if (FastReturn) {
          WafexRecordMemoryHelperFastReturn(Sample);
          return;
        }
      }
    }
#endif

    if constexpr (Profiled) {
      WafexBeginMemoryHelperSlowPath(Sample);
    }
    WafexMemoryStoreVectorSlow(Address, Value, Frame, Width);
    if constexpr (Profiled) {
      WafexFinishMemoryHelperSlowPath(Sample);
    }
  }
} // namespace

WasmGuestMemoryGuard::WasmGuestMemoryGuard() noexcept {
  if (__builtin_expect(ThreadJitReaderLockState.Depth != 0, 0)) {
    SuspendedJitRead = true;
    SuspendedStripe = ThreadJitReaderLockState.Stripe;
    SeqBeforeSuspend = GlobalGuestMemorySeq.load(std::memory_order_relaxed);
    ThreadJitReaderLockState.Depth = 0;
    GlobalGuestMemoryRWLock.UnlockRead(SuspendedStripe);
  }
  GlobalGuestMemoryRWLock.LockWrite();
}

WasmGuestMemoryGuard::~WasmGuestMemoryGuard() {
  GlobalGuestMemoryRWLock.UnlockWrite();
  if (__builtin_expect(SuspendedJitRead, 0)) {
    GlobalGuestMemoryRWLock.LockRead(SuspendedStripe);
    ThreadJitReaderLockState.Stripe = SuspendedStripe;
    ThreadJitReaderLockState.Depth = 1;
    const uint64_t SeqAfterResume = GlobalGuestMemorySeq.load(std::memory_order_relaxed);
    if (__builtin_expect(SeqAfterResume != SeqBeforeSuspend, 0)) {
      if (ThreadJitReaderLockState.ActivePageCache != nullptr) {
        ThreadJitReaderLockState.ActivePageCache->Clear();
      }
      if (ThreadJitReaderLockState.FrameSeqReadTagSlot != nullptr) {
        *ThreadJitReaderLockState.FrameSeqReadTagSlot = (SeqAfterResume << 32) | 1ULL;
      }
    }
  }
}

void WafexClearGuestMemoryPageCache() noexcept {
#if defined(ARCHITECTURE_wasm64)
  ThreadGuestMemoryPageCache.Clear();
  ThreadTrackedWriteCache = {};
#endif
}

WasmMemoryPageCache* WafexGetThreadGuestMemoryPageCache() noexcept {
#if defined(ARCHITECTURE_wasm64)
  return &ThreadGuestMemoryPageCache;
#else
  return nullptr;
#endif
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexMemoryLoad(uint64_t Address, FEXCore::Core::CpuStateFrame* Frame, uint32_t Width) {
  if (__builtin_expect(WafexFrameProfileEnabled(), 0)) {
    auto& Profile = WafexGetThreadFrameProfile();
    ++Profile.MemSlowLoadCount;
    const auto Sample = WafexBeginMemoryHelperProfile(Profile, WasmMemoryHelperKind::ScalarLoad);
    return WafexMemoryLoadImpl<true>(Address, Frame, Width, Sample);
  }
  return WafexMemoryLoadImpl<false>(Address, Frame, Width, {});
}

bool AccessWasmGuestIntegerStore(uint64_t Address, uint64_t Value, FEXCore::Core::CpuStateFrame* Frame, uint32_t Width,
                                 bool Write) {
  return AccessWasmGuestIntegerStoreImpl<false>(Address, Value, Frame, Width, Write, {});
}

extern "C" FEX_DEFAULT_VISIBILITY void WafexMemoryStore(uint64_t Address, uint64_t Value, FEXCore::Core::CpuStateFrame* Frame, uint32_t Width) {
  if (__builtin_expect(WafexFrameProfileEnabled(), 0)) {
    auto& Profile = WafexGetThreadFrameProfile();
    ++Profile.MemSlowStoreCount;
    const auto Sample = WafexBeginMemoryHelperProfile(Profile, WasmMemoryHelperKind::ScalarStore);
    AccessWasmGuestIntegerStoreImpl<true>(Address, Value, Frame, Width, true, Sample);
    return;
  }
  AccessWasmGuestIntegerStore(Address, Value, Frame, Width, true);
}

extern "C" FEX_DEFAULT_VISIBILITY WasmGuestMemoryVector WafexMemoryLoadVector(uint64_t Address, FEXCore::Core::CpuStateFrame* Frame,
                                                                                uint32_t Width) {
  if (__builtin_expect(WafexFrameProfileEnabled(), 0)) {
    auto& Profile = WafexGetThreadFrameProfile();
    ++Profile.MemSlowLoadCount;
    const auto Sample = WafexBeginMemoryHelperProfile(Profile, WasmMemoryHelperKind::VectorLoad);
    return WafexMemoryLoadVectorImpl<true>(Address, Frame, Width, Sample);
  }
  return WafexMemoryLoadVectorImpl<false>(Address, Frame, Width, {});
}

extern "C" FEX_DEFAULT_VISIBILITY void
WafexMemoryStoreVector(uint64_t Address, WasmGuestMemoryVector Value, FEXCore::Core::CpuStateFrame* Frame, uint32_t Width) {
  if (__builtin_expect(WafexFrameProfileEnabled(), 0)) {
    auto& Profile = WafexGetThreadFrameProfile();
    ++Profile.MemSlowStoreCount;
    const auto Sample = WafexBeginMemoryHelperProfile(Profile, WasmMemoryHelperKind::VectorStore);
    WafexMemoryStoreVectorImpl<true>(Address, Value, Frame, Width, Sample);
    return;
  }
  WafexMemoryStoreVectorImpl<false>(Address, Value, Frame, Width, {});
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexMemoryAtomic(uint64_t Address, uint64_t Value, uint64_t Expected,
                                                               FEXCore::Core::CpuStateFrame* Frame, uint32_t Width, uint32_t Operation) {
  RequireFrame(Frame);
  ClearFault(Frame);
  if (!IsValidWidth(Width, false) || !IsValidAtomicOperation(Operation)) {
    __builtin_trap();
  }

#if defined(ARCHITECTURE_wasm64)
  if (std::endian::native == std::endian::little && (Address & (Width - 1)) == 0) {
    const bool InJitRead = ThreadJitReaderLockState.Depth != 0;
    WasmGuestMemoryReadGuard ReadGuard(!InJitRead && GlobalWasmActiveThreadCount.load(std::memory_order_acquire) > 1);
    uint64_t FastHostAddr = 0;
    if (Address < (uint64_t {1} << 32) && Address >= WasmMemoryPageSize &&
        ((Address & WasmMemoryPageMask) + Width) <= WasmMemoryPageSize &&
        Frame->WasmAddressSpace != nullptr) {
      if (auto* WP = Frame->WasmAddressSpace->GetFlatWritePagesFast()) {
        const uint64_t Entry = WP[Address >> WasmMemoryPageShift].load(std::memory_order_relaxed);
        if (Entry != 0 && (Entry & FlatWritePageTrackedBit) == 0) {
          FastHostAddr = Entry + (Address & WasmMemoryPageMask);
        }
      }
    }
    if (FastHostAddr == 0) {
      FastHostAddr = TryFastPathAddress(Frame, Address, Width, WasmGuestAddressSpace::Write);
    }
    if (__builtin_expect(FastHostAddr != 0 && (FastHostAddr & (Width - 1)) == 0, 1)) {
      switch (Width) {
      case 1: return ExecuteFastPathAtomic<uint8_t>(FastHostAddr, Value, Expected, Operation);
      case 2: return ExecuteFastPathAtomic<uint16_t>(FastHostAddr, Value, Expected, Operation);
      case 4: return ExecuteFastPathAtomic<uint32_t>(FastHostAddr, Value, Expected, Operation);
      case 8: return ExecuteFastPathAtomic<uint64_t>(FastHostAddr, Value, Expected, Operation);
      }
    }
    // Cold miss on an aligned atomic: try resolving under ReadGuard (without
    // acquiring global LockWrite() / kicking other threads out of JIT) and
    // populate PageCache / FlatWritePages for subsequent atomics.
    std::array<uint8_t*, 16> ReadBytePointers {};
    uint8_t* Contiguous = nullptr;
    bool RequiresWriteTracking = false;
    if (CheckGuestMemoryAccess(Frame, ReadGuard, Address, Width, true, ReadBytePointers, &Contiguous, nullptr, nullptr,
                               nullptr, false, &RequiresWriteTracking)) {
      if (!RequiresWriteTracking && Contiguous != nullptr &&
          (reinterpret_cast<uintptr_t>(Contiguous) & (Width - 1)) == 0) {
        const uint64_t Identity = Frame->WasmAddressSpace != nullptr ? Frame->WasmAddressSpace->GetIdentity() : 0;
        const uint64_t HostAddr = reinterpret_cast<uintptr_t>(Contiguous);
        bool WasTracked = false;
        (void)MarkGuestDirtyRangeUnderReadLock(Address, Width, Identity, WasTracked);
        uint64_t Result = 0;
        switch (Width) {
        case 1: Result = ExecuteFastPathAtomic<uint8_t>(HostAddr, Value, Expected, Operation); break;
        case 2: Result = ExecuteFastPathAtomic<uint16_t>(HostAddr, Value, Expected, Operation); break;
        case 4: Result = ExecuteFastPathAtomic<uint32_t>(HostAddr, Value, Expected, Operation); break;
        case 8: Result = ExecuteFastPathAtomic<uint64_t>(HostAddr, Value, Expected, Operation); break;
        }
        PopulateFastPathPageLocked(Frame, Address, ReadGuard, WasmGuestAddressSpace::Write);
        return Result;
      }
    } else {
      ClearFault(Frame);
    }
  }
#endif

  uint64_t ReturnOld = 0;
  bool SmcRestart = false;
#if defined(ARCHITECTURE_wasm64)
  std::array<WasmGuestAddressSpace::SmcInvalidationRange, 8> SmcRanges {};
  size_t SmcRangeCount = 0;
  bool SmcOverflowed = false;
#endif
  {
    WasmGuestMemoryGuard Guard;
    std::array<uint8_t*, 16> BytePointers {};
    AuxiliaryWriteSpans AuxiliaryWrites {};
    uint32_t AuxiliaryWriteCount {};
    if (!CheckGuestMemoryAccess(Frame, Guard, Address, Width, true, BytePointers, nullptr, nullptr, &AuxiliaryWrites,
                                &AuxiliaryWriteCount)) {
      return 0;
    }
#if defined(ARCHITECTURE_wasm64)
    if (AuxiliaryWriteCount != 0) {
      const auto& Span = AuxiliaryWrites.front();
      if (AuxiliaryWriteCount != 1 || Span.Length != Width || Address % Width != 0) {
        RecordBusError(Frame, Address, true);
        return 0;
      }

      if (Frame->WasmAddressSpace != nullptr && Frame->WasmAddressSpace->GetTrackedCodePageCountFast() != 0) {
        SmcRangeCount = Frame->WasmAddressSpace->ConsumeTrackedCodePagesLocked(Address, Width, SmcRanges, SmcOverflowed, Guard);
        if (SmcRangeCount != 0 && ShouldRestartOnSmcWrite(Frame)) {
          SmcRestart = true;
        }
      }
      if (!SmcRestart) {
        uint64_t Observed {};
        if (Operation == static_cast<uint32_t>(WasmGuestAtomicOperation::CompareExchange)) {
          const uint64_t Mask = WidthMask(Width);
          if (Span.Backing->CompareExchangeAtomic(Span.Offset, Width, Expected & Mask, Value & Mask, Observed) != 0) {
            RecordBusError(Frame, Address, true);
            return 0;
          }
          ReturnOld = Observed;
        } else {
          if (Span.Backing->LoadAtomic(Span.Offset, Width, Observed) != 0) {
            RecordBusError(Frame, Address, true);
            return 0;
          }
          for (;;) {
            const uint64_t Old = Observed;
            const uint64_t New = ApplyAtomicOperation(Old, Value, Expected, Width, Operation);
            if (Span.Backing->CompareExchangeAtomic(Span.Offset, Width, Old, New, Observed) != 0) {
              RecordBusError(Frame, Address, true);
              return 0;
            }
            if (Observed == Old) {
              ReturnOld = Old;
              break;
            }
          }
        }
      }
    } else
#endif
    {
      const uint64_t Old = ReadLittleEndian(BytePointers, Width);
      ReturnOld = Old;
      if (ShouldWriteAtomic(Old, Expected, Width, Operation)) {
#if defined(ARCHITECTURE_wasm64)
        if (Frame->WasmAddressSpace != nullptr && Frame->WasmAddressSpace->GetTrackedCodePageCountFast() != 0) {
          SmcRangeCount = Frame->WasmAddressSpace->ConsumeTrackedCodePagesLocked(Address, Width, SmcRanges, SmcOverflowed, Guard);
          if (SmcRangeCount != 0 && ShouldRestartOnSmcWrite(Frame)) {
            SmcRestart = true;
          }
        }
#endif
        if (!SmcRestart) {
          const uint64_t NewValue = ApplyAtomicOperation(Old, Value, Expected, Width, Operation);
          WriteLittleEndian(BytePointers, NewValue, Width);
          MarkFrameDirtyRange(Frame, Address, Width);
          if (Frame->WasmAddressSpace != nullptr) {
            Frame->WasmAddressSpace->MarkSharedFileWriteLocked(Address, Width, Guard);
          }
        }
      }
    }
  }
#if defined(ARCHITECTURE_wasm64)
  if (SmcRangeCount != 0) {
    InvalidateSmcRanges(Frame, SmcRanges, SmcRangeCount, SmcOverflowed, Address, Width);
  }
  if (SmcRestart) {
    RecordSmcRestart(Frame, Address);
    return 0;
  }
#endif
  return ReturnOld;
}

extern "C" FEX_DEFAULT_VISIBILITY WasmGuestMemoryVector WafexMemoryCAS128(
  uint64_t Address, WasmGuestMemoryVector Expected, WasmGuestMemoryVector Desired, FEXCore::Core::CpuStateFrame* Frame) {
  RequireFrame(Frame);
  ClearFault(Frame);
  if ((Address & 0xf) != 0) {
    RecordGeneralProtectionFault(Frame);
    return WasmGuestMemoryVector {};
  }
  std::array<uint8_t, 16> Old {};
  bool SmcRestart = false;
#if defined(ARCHITECTURE_wasm64)
  std::array<WasmGuestAddressSpace::SmcInvalidationRange, 8> SmcRanges {};
  size_t SmcRangeCount = 0;
  bool SmcOverflowed = false;
#endif
  {
    WasmGuestMemoryGuard Guard;
    std::array<uint8_t*, 16> BytePointers {};
    if (!CheckGuestMemoryAccess(Frame, Guard, Address, 16, true, BytePointers)) {
      return WasmGuestMemoryVector {};
    }
    std::array<uint8_t, 16> ExpectedBytes = std::bit_cast<std::array<uint8_t, 16>>(Expected);
    const auto DesiredBytes = std::bit_cast<std::array<uint8_t, 16>>(Desired);
    for (uint32_t Index = 0; Index < 16; ++Index) {
      Old[Index] = *BytePointers[Index];
    }
    if (EqualBytes(Old.data(), ExpectedBytes.data(), 16)) {
#if defined(ARCHITECTURE_wasm64)
      if (Frame->WasmAddressSpace != nullptr && Frame->WasmAddressSpace->GetTrackedCodePageCountFast() != 0) {
        SmcRangeCount = Frame->WasmAddressSpace->ConsumeTrackedCodePagesLocked(Address, 16, SmcRanges, SmcOverflowed, Guard);
        if (SmcRangeCount != 0 && ShouldRestartOnSmcWrite(Frame)) {
          SmcRestart = true;
        }
      }
#endif
      if (!SmcRestart) {
        for (uint32_t Index = 0; Index < 16; ++Index) {
          *BytePointers[Index] = DesiredBytes[Index];
        }
        MarkFrameDirtyRange(Frame, Address, 16);
        if (Frame->WasmAddressSpace != nullptr) {
          Frame->WasmAddressSpace->MarkSharedFileWriteLocked(Address, 16, Guard);
        }
      }
    }
  }
#if defined(ARCHITECTURE_wasm64)
  if (SmcRangeCount != 0) {
    InvalidateSmcRanges(Frame, SmcRanges, SmcRangeCount, SmcOverflowed, Address, 16);
  }
  if (SmcRestart) {
    RecordSmcRestart(Frame, Address);
    return WasmGuestMemoryVector {};
  }
#endif
  return std::bit_cast<WasmGuestMemoryVector>(Old);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexMemoryBulkSet(uint64_t DstAddr, uint64_t Value, uint64_t Count, uint32_t ElemWidth, FEXCore::Core::CpuStateFrame* Frame) noexcept {
  RequireFrame(Frame);
#if defined(ARCHITECTURE_wasm64)
  if (ElemWidth == static_cast<uint32_t>(WasmScalarLoop::FillFourDwords)) {
    return TryScalarLoopPrefix<WasmScalarLoop::FillFourDwords>(DstAddr, Value, Count, Frame);
  }
#endif
  ClearFault(Frame);
  // Match ExternalGuestMemory.cpp: bit 31 selects DF=1 backward fill (StringOps.cpp:292).
  const bool Backward = (ElemWidth & 0x80000000u) != 0u;
  ElemWidth &= 0x7fffffffu;
  if (__builtin_expect(!IsValidWidth(ElemWidth, false), 0)) {
    __builtin_trap();
  }
  if (Count == 0) {
    return 0;
  }

  const bool IsCompat32 = (Frame->State.cs_idx & 0xfffcU) == 0x20U;
  const uint32_t Shift = (ElemWidth == 1) ? 0u : (ElemWidth == 2) ? 1u : (ElemWidth == 4) ? 2u : 3u;
  const bool WrapDst32 = IsCompat32 && DstAddr <= 0xffffffffULL;
  const bool DstWraps32 = WrapDst32 && Count > 1 &&
                          (Count - 1) > ((Backward ? DstAddr : (0xffffffffULL - DstAddr)) >> Shift);
  uint64_t Remaining = Count;
  uint64_t CurDst = DstAddr;
  if (__builtin_expect(DstWraps32, 0)) {
    while (Remaining > 0) {
      AccessWasmGuestIntegerStore(CurDst, Value, Frame, ElemWidth, true);
      if (Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
        return Remaining;
      }
      CurDst = static_cast<uint32_t>(Backward ? (CurDst - ElemWidth) : (CurDst + ElemWidth));
      --Remaining;
    }
    return 0;
  }
  if (Backward) {
    while (Remaining > 0) {
      AccessWasmGuestIntegerStore(CurDst, Value, Frame, ElemWidth, true);
      if (Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
        return Remaining;
      }
      CurDst -= ElemWidth;
      --Remaining;
    }
    return 0;
  }

  const uint8_t FirstByte = static_cast<uint8_t>(Value & 0xFFu);
  bool UniformBytes = (ElemWidth == 1);
  if (!UniformBytes) {
    uint64_t Pattern = FirstByte;
    for (uint32_t Byte = 1; Byte < ElemWidth; ++Byte) {
      Pattern |= (static_cast<uint64_t>(FirstByte) << (Byte * 8));
    }
    UniformBytes = ((Value & WidthMask(ElemWidth)) == Pattern);
  }

  while (Remaining > 0) {
#if defined(ARCHITECTURE_wasm64)
    if (std::endian::native == std::endian::little && Frame->WasmAddressSpace != nullptr) {
      WasmGuestMemoryReadGuard ReadGuard(GlobalWasmActiveThreadCount.load(std::memory_order_acquire) > 1);
      const uint64_t PageOff = CurDst & WasmMemoryPageMask;
      const uint64_t MaxElemsOnPage = (WasmMemoryPageSize - PageOff) / ElemWidth;
      if (MaxElemsOnPage > 0) {
        const uint64_t Seq = GlobalGuestMemorySeq.load(std::memory_order_acquire);
        const uint64_t Identity = Frame->WasmAddressSpace->GetIdentity();
        const uint64_t FastHostAddr = ((Seq & 1ULL) == 0)
          ? ThreadGuestMemoryPageCache.Lookup(CurDst, ElemWidth, WasmGuestAddressSpace::Write, Identity, Seq)
          : 0;
        if (__builtin_expect(FastHostAddr != 0, 1)) {
          const uint64_t ChunkElems = std::min(Remaining, MaxElemsOnPage);
          const uint64_t ChunkBytes = ChunkElems * ElemWidth;
          uint8_t* DstBytes = GuestBytes(FastHostAddr);
          MarkFrameDirtyRange(Frame, CurDst, ChunkBytes);
          if (UniformBytes) {
            std::memset(DstBytes, FirstByte, static_cast<size_t>(ChunkBytes));
          } else {
            uint64_t i = 0;
            for (; i + 4 <= ChunkElems; i += 4) {
              WriteContiguousScalar(DstBytes + (i + 0) * ElemWidth, Value, ElemWidth);
              WriteContiguousScalar(DstBytes + (i + 1) * ElemWidth, Value, ElemWidth);
              WriteContiguousScalar(DstBytes + (i + 2) * ElemWidth, Value, ElemWidth);
              WriteContiguousScalar(DstBytes + (i + 3) * ElemWidth, Value, ElemWidth);
            }
            for (; i < ChunkElems; ++i) {
              WriteContiguousScalar(DstBytes + i * ElemWidth, Value, ElemWidth);
            }
          }
          CurDst += ChunkBytes;
          Remaining -= ChunkElems;
          continue;
        }
        const auto Elems = std::min(Remaining, MaxElemsOnPage);
        const auto Length = static_cast<uint32_t>(Elems * ElemWidth);
        if (Elems > 1 && UniformBytes) {
          const auto Span = Frame->WasmAddressSpace->TranslateWriteLocked(CurDst, Length, ReadGuard);
          if (!Span.RequiresWriteTracking && CanUseBulkSpan(Span, Length)) {
            MarkFrameDirtyRange(Frame, CurDst, Length);
            std::memset(GuestBytes(Span.HostAddress), FirstByte, static_cast<size_t>(Length));
            CurDst += Length;
            Remaining -= Elems;
            continue;
          }
        }
        if (Elems > 1 && TryBulkFileStore(*Frame->WasmAddressSpace, ReadGuard, CurDst, Length,
                                         {reinterpret_cast<const uint8_t*>(&Value), UniformBytes ? 1u : ElemWidth})) {
          CurDst += Length;
          Remaining -= Elems;
          continue;
        }
      }
    }
#endif

    AccessWasmGuestIntegerStore(CurDst, Value, Frame, ElemWidth, true);
    if (Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
      return Remaining;
    }
    CurDst += ElemWidth;
    --Remaining;
  }

  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexMemoryBulkCopy(uint64_t DstAddr, uint64_t SrcAddr, uint64_t Count, uint32_t ElemWidth, FEXCore::Core::CpuStateFrame* Frame) noexcept {
  RequireFrame(Frame);
#if defined(ARCHITECTURE_wasm64)
  if (ElemWidth == static_cast<uint32_t>(WasmScalarLoop::CopyDword)) {
    return TryScalarLoopPrefix<WasmScalarLoop::CopyDword>(DstAddr, SrcAddr, Count, Frame);
  }
#endif
  ClearFault(Frame);
  // Match ExternalGuestMemory.cpp: bit 31 selects DF=1 backward copy (StringOps.cpp:368).
  const bool Backward = (ElemWidth & 0x80000000u) != 0u;
  ElemWidth &= 0x7fffffffu;
  if (__builtin_expect(!IsValidWidth(ElemWidth, false), 0)) {
    __builtin_trap();
  }
  if (Count == 0) {
    return 0;
  }

  const bool IsCompat32 = (Frame->State.cs_idx & 0xfffcU) == 0x20U;
  const uint32_t Shift = (ElemWidth == 1) ? 0u : (ElemWidth == 2) ? 1u : (ElemWidth == 4) ? 2u : 3u;
  const bool WrapDst32 = IsCompat32 && DstAddr <= 0xffffffffULL;
  const bool WrapSrc32 = IsCompat32 && SrcAddr <= 0xffffffffULL;
  const bool DstWraps32 = WrapDst32 && Count > 1 &&
                          (Count - 1) > ((Backward ? DstAddr : (0xffffffffULL - DstAddr)) >> Shift);
  const bool SrcWraps32 = WrapSrc32 && Count > 1 &&
                          (Count - 1) > ((Backward ? SrcAddr : (0xffffffffULL - SrcAddr)) >> Shift);
  uint64_t Remaining = Count;
  uint64_t CurDst = DstAddr;
  uint64_t CurSrc = SrcAddr;

  if (__builtin_expect(DstWraps32 || SrcWraps32, 0)) {
    while (Remaining > 0) {
      const uint64_t Val = WafexMemoryLoad(CurSrc, Frame, ElemWidth);
      if (Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
        return Remaining;
      }
      AccessWasmGuestIntegerStore(CurDst, Val, Frame, ElemWidth, true);
      if (Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
        return Remaining;
      }
      if (Backward) {
        CurSrc = WrapSrc32 ? static_cast<uint32_t>(CurSrc - ElemWidth) : (CurSrc - ElemWidth);
        CurDst = WrapDst32 ? static_cast<uint32_t>(CurDst - ElemWidth) : (CurDst - ElemWidth);
      } else {
        CurSrc = WrapSrc32 ? static_cast<uint32_t>(CurSrc + ElemWidth) : (CurSrc + ElemWidth);
        CurDst = WrapDst32 ? static_cast<uint32_t>(CurDst + ElemWidth) : (CurDst + ElemWidth);
      }
      --Remaining;
    }
    return 0;
  }

  if (Backward) {
    while (Remaining > 0) {
      const uint64_t Val = WafexMemoryLoad(CurSrc, Frame, ElemWidth);
      if (Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
        return Remaining;
      }
      AccessWasmGuestIntegerStore(CurDst, Val, Frame, ElemWidth, true);
      if (Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
        return Remaining;
      }
      CurSrc -= ElemWidth;
      CurDst -= ElemWidth;
      --Remaining;
    }
    return 0;
  }

  const bool HasTotalBytes = Count <= (std::numeric_limits<uint64_t>::max() / ElemWidth);
  const uint64_t TotalBytes = HasTotalBytes ? (Count * ElemWidth) : 0;
  const bool OverlapForward =
    DstAddr > SrcAddr &&
    (!HasTotalBytes || (SrcAddr > std::numeric_limits<uint64_t>::max() - TotalBytes) || DstAddr < SrcAddr + TotalBytes);

  if (OverlapForward) {
    while (Remaining > 0) {
      const uint64_t Val = WafexMemoryLoad(CurSrc, Frame, ElemWidth);
      if (Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
        return Remaining;
      }
      AccessWasmGuestIntegerStore(CurDst, Val, Frame, ElemWidth, true);
      if (Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
        return Remaining;
      }
      CurSrc += ElemWidth;
      CurDst += ElemWidth;
      --Remaining;
    }
    return 0;
  }

  while (Remaining > 0) {
#if defined(ARCHITECTURE_wasm64)
    if (std::endian::native == std::endian::little && Frame->WasmAddressSpace != nullptr) {
      WasmGuestMemoryReadGuard ReadGuard(GlobalWasmActiveThreadCount.load(std::memory_order_acquire) > 1);
      if (Remaining > (WasmMemoryPageSize / ElemWidth)) {
        constexpr uint64_t kMaxBulkSpanBytes = 16ULL * 1024ULL * 1024ULL;
        const uint64_t MaxElems = std::min(Remaining, kMaxBulkSpanBytes / ElemWidth);
        const uint64_t TryBytes = MaxElems * ElemWidth;
        const auto SrcSpan = Frame->WasmAddressSpace->TranslateReadLocked(CurSrc, TryBytes, ReadGuard);
        if (SrcSpan.Kind == WasmGuestAddressSpace::CheckKind::None && !SrcSpan.AuxiliaryReadBacking &&
            SrcSpan.Length >= WasmMemoryPageSize) {
          const auto DstSpan = Frame->WasmAddressSpace->TranslateWriteLocked(CurDst, SrcSpan.Length, ReadGuard);
          if (DstSpan.Kind == WasmGuestAddressSpace::CheckKind::None && !DstSpan.RequiresWriteTracking &&
              DstSpan.Length >= WasmMemoryPageSize) {
            const uint64_t ContigElems = std::min(SrcSpan.Length, DstSpan.Length) / ElemWidth;
            const auto CopyBytes = static_cast<uint32_t>(ContigElems * ElemWidth);
            uint64_t Fault {};
            if (ContigElems > 0 && IsValidRange(SrcSpan.HostAddress, CopyBytes, Fault) &&
                IsValidRange(DstSpan.HostAddress, CopyBytes, Fault) &&
                (DstSpan.HostAddress <= SrcSpan.HostAddress || DstSpan.HostAddress - SrcSpan.HostAddress >= CopyBytes)) {
              MarkFrameDirtyRange(Frame, CurDst, CopyBytes);
              std::memmove(GuestBytes(DstSpan.HostAddress), GuestBytes(SrcSpan.HostAddress), CopyBytes);
              CurSrc += CopyBytes;
              CurDst += CopyBytes;
              Remaining -= ContigElems;
              continue;
            }
          }
        }
      }
      const uint64_t SrcOff = CurSrc & WasmMemoryPageMask;
      const uint64_t DstOff = CurDst & WasmMemoryPageMask;
      const uint64_t MaxPageBytes = std::min(WasmMemoryPageSize - SrcOff, WasmMemoryPageSize - DstOff);
      const uint64_t ChunkElems = std::min(Remaining, MaxPageBytes / ElemWidth);
      if (ChunkElems > 0) {
        const uint64_t Seq = GlobalGuestMemorySeq.load(std::memory_order_acquire);
        const uint64_t Identity = Frame->WasmAddressSpace->GetIdentity();
        uint64_t FastSrcHost = ((Seq & 1ULL) == 0)
          ? ThreadGuestMemoryPageCache.Lookup(CurSrc, ElemWidth, WasmGuestAddressSpace::Read, Identity, Seq)
          : 0;
        const auto ChunkBytes = static_cast<uint32_t>(ChunkElems * ElemWidth);
        if (!FastSrcHost && ChunkElems > 1) {
          const auto Span = Frame->WasmAddressSpace->TranslateReadLocked(CurSrc, ChunkBytes, ReadGuard);
          if (CanUseBulkSpan(Span, ChunkBytes)) {
            FastSrcHost = Span.HostAddress;
          }
        }
        uint64_t FastDstHost = (FastSrcHost && (Seq & 1ULL) == 0)
          ? ThreadGuestMemoryPageCache.Lookup(CurDst, ElemWidth, WasmGuestAddressSpace::Write, Identity, Seq)
          : 0;
        if (!FastDstHost && FastSrcHost && ChunkElems > 1) {
          const auto Span = Frame->WasmAddressSpace->TranslateWriteLocked(CurDst, ChunkBytes, ReadGuard);
          if (!Span.RequiresWriteTracking && CanUseBulkSpan(Span, ChunkBytes)) {
            FastDstHost = Span.HostAddress;
          }
        }
        bool Copied = false;
        if (FastDstHost && (FastDstHost <= FastSrcHost || FastDstHost - FastSrcHost >= ChunkBytes)) {
          MarkFrameDirtyRange(Frame, CurDst, ChunkBytes);
          std::memmove(GuestBytes(FastDstHost), GuestBytes(FastSrcHost), ChunkBytes);
          Copied = true;
        } else if (!FastDstHost && FastSrcHost && ChunkElems > 1) {
          Copied = TryBulkFileStore(*Frame->WasmAddressSpace, ReadGuard, CurDst, ChunkBytes, {GuestBytes(FastSrcHost), ChunkBytes});
        }
        if (Copied) {
          CurSrc += ChunkBytes;
          CurDst += ChunkBytes;
          Remaining -= ChunkElems;
          continue;
        }
      }
    }
#endif

    const uint64_t Val = WafexMemoryLoad(CurSrc, Frame, ElemWidth);
    if (Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
      return Remaining;
    }
    AccessWasmGuestIntegerStore(CurDst, Val, Frame, ElemWidth, true);
    if (Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
      return Remaining;
    }
    CurSrc += ElemWidth;
    CurDst += ElemWidth;
    --Remaining;
  }

  return 0;
}

} // namespace FEXCore::CPU

extern "C" FEX_DEFAULT_VISIBILITY void WafexResetMemoryThreadState() noexcept {
  FEXCore::CPU::ThreadJitExecutionState = {};
#if defined(ARCHITECTURE_wasm64)
  FEXCore::CPU::ThreadTrackedWriteCache = {};
  FEXCore::CPU::ThreadFileWriteHint = {};
#endif
}
