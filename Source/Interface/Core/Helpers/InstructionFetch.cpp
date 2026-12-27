// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/InstructionFetch.h"
#include "Interface/Core/Helpers/ReadOnlyRangeCheck.h"

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestMemory.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <limits>

namespace FEXCore::CPU {
namespace {
  constexpr uint32_t GuestPageShift = 12; // Linux x86 guest mapping granularity.
  constexpr uint32_t WasmPageShift = 16; // WebAssembly linear-memory page size.
  constexpr size_t ExecPageCacheSize = 16;

  struct ExecPageCacheEntry {
    uint64_t Identity {};
    uint64_t Epoch {};
    uint64_t Seq {};
    uint64_t GuestPage {~uint64_t {0}};
    uint64_t HostPage {};
  };

  thread_local std::array<ExecPageCacheEntry, ExecPageCacheSize> ExecPageCache {};

  bool IsInLinearMemory(uint64_t Address, uint64_t Length, uint64_t PageCount, uint64_t& FirstInvalidOffset) noexcept {
    FirstInvalidOffset = 0;
    if (Length == 0) {
      return true;
    }

    if (Length - 1 > std::numeric_limits<uint64_t>::max() - Address) {
      return false;
    }

    const uint64_t LastByte = Address + Length - 1;
    if ((LastByte >> WasmPageShift) < PageCount) {
      return true;
    }

    if ((Address >> WasmPageShift) < PageCount && PageCount <= (std::numeric_limits<uint64_t>::max() >> WasmPageShift)) {
      const uint64_t LinearMemoryEnd = PageCount << WasmPageShift;
      FirstInvalidOffset = LinearMemoryEnd - Address;
    }
    return false;
  }

  void SetFaultAddress(uint64_t GuestAddress, uint64_t Offset, uint64_t* FaultAddress) noexcept {
    if (Offset <= std::numeric_limits<uint64_t>::max() - GuestAddress) {
      *FaultAddress = GuestAddress + Offset;
    } else {
      *FaultAddress = GuestAddress;
    }
  }
} // namespace

bool Wasm64ReadGuestInstructionBytes(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestAddress, void* HostDestination,
                                      size_t Length, uint64_t* FaultAddress) noexcept {
  if (FaultAddress != nullptr) {
    *FaultAddress = GuestAddress;
  }
  if (Length == 0) {
    return true;
  }
  if (Thread == nullptr || Thread->CurrentFrame == nullptr || HostDestination == nullptr || FaultAddress == nullptr) {
    return false;
  }

  const uint64_t RequestedLength = static_cast<uint64_t>(Length);
  FEXCore::CPU::WasmGuestMemoryReadGuard Guard;
  auto* Frame = Thread->CurrentFrame;

  if (auto* AddressSpace = Frame->WasmAddressSpace; AddressSpace != nullptr && AddressSpace->PermissionsEnabledLocked(Guard)) {
    const bool CanUsePageCache =
      (RequestedLength - 1 <= std::numeric_limits<uint64_t>::max() - GuestAddress) &&
      ((GuestAddress >> GuestPageShift) == ((GuestAddress + RequestedLength - 1) >> GuestPageShift));
    if (CanUsePageCache) {
      const uint64_t Identity = AddressSpace->GetIdentity();
      const uint64_t Epoch = GlobalGuestMemoryEpoch.load(std::memory_order_acquire);
      const uint64_t Seq = GlobalGuestMemorySeq.load(std::memory_order_acquire);
      const uint64_t GuestPage = GuestAddress & ~uint64_t {WasmMemoryPageMask};
      auto& Slot = ExecPageCache[((GuestPage >> GuestPageShift) ^ (GuestPage >> (GuestPageShift + 4))) & (ExecPageCacheSize - 1)];
      if (Slot.Identity == Identity && Slot.Epoch == Epoch && Slot.Seq == Seq && Slot.GuestPage == GuestPage) {
        std::memcpy(HostDestination,
                    reinterpret_cast<const void*>(static_cast<uintptr_t>(Slot.HostPage + (GuestAddress & WasmMemoryPageMask))), Length);
        return true;
      }
      auto PageTrans = AddressSpace->TranslateLocked(GuestPage, WasmMemoryPageSize, WasmGuestAddressSpace::Execute, Guard);
      if (PageTrans.Kind == WasmGuestAddressSpace::CheckKind::None && PageTrans.Length == WasmMemoryPageSize &&
          PageTrans.AuxiliaryReadBacking == nullptr) {
        const uint64_t PageCount = static_cast<uint64_t>(__builtin_wasm_memory_size(0));
        uint64_t InvalidOffset {};
        if (IsInLinearMemory(PageTrans.HostAddress, WasmMemoryPageSize, PageCount, InvalidOffset)) {
          Slot = {Identity, Epoch, Seq, GuestPage, PageTrans.HostAddress};
          std::memcpy(HostDestination,
                      reinterpret_cast<const void*>(static_cast<uintptr_t>(PageTrans.HostAddress + (GuestAddress & WasmMemoryPageMask))),
                      Length);
          return true;
        }
      }
    }

    const auto Access = AddressSpace->CheckLocked(GuestAddress, RequestedLength, WasmGuestAddressSpace::Execute, Guard);
    if (Access.Kind != WasmGuestAddressSpace::CheckKind::None) {
      *FaultAddress = Access.Address;
      return false;
    }

    const uint64_t PageCount = static_cast<uint64_t>(__builtin_wasm_memory_size(0));
    auto* Destination = static_cast<uint8_t*>(HostDestination);
    const auto ValidateTranslation = [&](const auto& Translation, uint64_t CurrentGuestAddress,
                                         uint64_t Remaining) noexcept {
      if (Translation.Kind != WasmGuestAddressSpace::CheckKind::None || Translation.Length == 0 ||
          Translation.Length > Remaining) {
        *FaultAddress = Translation.Kind == WasmGuestAddressSpace::CheckKind::None ? CurrentGuestAddress : Translation.Address;
        return false;
      }

      uint64_t InvalidOffset {};
      if (!IsInLinearMemory(Translation.HostAddress, Translation.Length, PageCount, InvalidOffset)) {
        SetFaultAddress(CurrentGuestAddress, InvalidOffset, FaultAddress);
        return false;
      }
      return true;
    };

    // CheckLocked above validates execute permission for the entire guest
    // range before any destination byte is written. Reuse the first translated
    // span for the common single-region fetch instead of translating it again.
    uint64_t CurrentGuestAddress = GuestAddress;
    uint64_t Remaining = RequestedLength;
    auto Translation = AddressSpace->TranslateLocked(CurrentGuestAddress, Remaining, WasmGuestAddressSpace::Execute, Guard);
    if (!ValidateTranslation(Translation, CurrentGuestAddress, Remaining)) {
      return false;
    }
    const bool WithinGuestPage =
      (GuestAddress >> GuestPageShift) == ((GuestAddress + RequestedLength - 1) >> GuestPageShift);
    if (Translation.Length == RequestedLength && WithinGuestPage) {
      std::memcpy(Destination, reinterpret_cast<const void*>(static_cast<uintptr_t>(Translation.HostAddress)), Length);
      return true;
    }

    // Keep the existing preflight/copy behavior for multiple translated spans.
    CurrentGuestAddress += Translation.Length;
    Remaining -= Translation.Length;
    while (Remaining != 0) {
      Translation = AddressSpace->TranslateLocked(CurrentGuestAddress, Remaining, WasmGuestAddressSpace::Execute, Guard);
      if (!ValidateTranslation(Translation, CurrentGuestAddress, Remaining)) {
        return false;
      }
      CurrentGuestAddress += Translation.Length;
      Remaining -= Translation.Length;
    }

    CurrentGuestAddress = GuestAddress;
    Remaining = RequestedLength;
    size_t Copied = 0;
    while (Remaining != 0) {
      Translation = AddressSpace->TranslateLocked(CurrentGuestAddress, Remaining, WasmGuestAddressSpace::Execute, Guard);
      std::memcpy(Destination + Copied, reinterpret_cast<const void*>(static_cast<uintptr_t>(Translation.HostAddress)),
                  static_cast<size_t>(Translation.Length));
      CurrentGuestAddress += Translation.Length;
      Remaining -= Translation.Length;
      Copied += static_cast<size_t>(Translation.Length);
    }
    return true;
  }

  if (GuestAddress == 0) {
    *FaultAddress = 0;
    return false;
  }
  const uint64_t PageCount = static_cast<uint64_t>(__builtin_wasm_memory_size(0));
  uint64_t InvalidOffset {};
  if (!IsInLinearMemory(GuestAddress, RequestedLength, PageCount, InvalidOffset)) {
    SetFaultAddress(GuestAddress, InvalidOffset, FaultAddress);
    return false;
  }

  std::memcpy(HostDestination, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestAddress)), Length);
  return true;
}

bool Wasm64ReadGuestReadOnlyData(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestAddress, void* HostDestination,
                                  size_t Length) noexcept {
  if (Length == 0) {
    return true;
  }
  if (Thread == nullptr || Thread->CurrentFrame == nullptr || HostDestination == nullptr || GuestAddress == 0) {
    return false;
  }

  const uint64_t RequestedLength = static_cast<uint64_t>(Length);
  FEXCore::CPU::WasmGuestMemoryReadGuard Guard;
  auto* Frame = Thread->CurrentFrame;

  if (auto* AddressSpace = Frame->WasmAddressSpace; AddressSpace != nullptr && AddressSpace->PermissionsEnabledLocked(Guard)) {
    const auto ReadAccess = AddressSpace->CheckLocked(GuestAddress, RequestedLength, WasmGuestAddressSpace::Read, Guard);
    if (ReadAccess.Kind != WasmGuestAddressSpace::CheckKind::None) {
      return false;
    }

    const uint64_t PageCount = static_cast<uint64_t>(__builtin_wasm_memory_size(0));
    auto* Destination = static_cast<uint8_t*>(HostDestination);
    const auto ValidateTranslation = [&](const auto& Translation, uint64_t SpanAddress, uint64_t Remaining) noexcept {
      if (Translation.Kind != WasmGuestAddressSpace::CheckKind::None || Translation.Length == 0 ||
          Translation.Length > Remaining) {
        return false;
      }
      if (!IsGuestSpanReadOnly(*AddressSpace, SpanAddress, Translation.Length, Guard)) {
        return false;
      }
      uint64_t InvalidOffset {};
      return IsInLinearMemory(Translation.HostAddress, Translation.Length, PageCount, InvalidOffset);
    };

    uint64_t CurrentGuestAddress = GuestAddress;
    uint64_t Remaining = RequestedLength;
    auto Translation = AddressSpace->TranslateLocked(CurrentGuestAddress, Remaining, WasmGuestAddressSpace::Read, Guard);
    if (!ValidateTranslation(Translation, CurrentGuestAddress, Remaining)) {
      return false;
    }
    const bool WithinGuestPage =
      (GuestAddress >> GuestPageShift) == ((GuestAddress + RequestedLength - 1) >> GuestPageShift);
    if (Translation.Length == RequestedLength && WithinGuestPage) {
      std::memcpy(Destination, reinterpret_cast<const void*>(static_cast<uintptr_t>(Translation.HostAddress)), Length);
      return true;
    }

    CurrentGuestAddress += Translation.Length;
    Remaining -= Translation.Length;
    while (Remaining != 0) {
      Translation = AddressSpace->TranslateLocked(CurrentGuestAddress, Remaining, WasmGuestAddressSpace::Read, Guard);
      if (!ValidateTranslation(Translation, CurrentGuestAddress, Remaining)) {
        return false;
      }
      CurrentGuestAddress += Translation.Length;
      Remaining -= Translation.Length;
    }

    CurrentGuestAddress = GuestAddress;
    Remaining = RequestedLength;
    size_t Copied = 0;
    while (Remaining != 0) {
      Translation = AddressSpace->TranslateLocked(CurrentGuestAddress, Remaining, WasmGuestAddressSpace::Read, Guard);
      std::memcpy(Destination + Copied, reinterpret_cast<const void*>(static_cast<uintptr_t>(Translation.HostAddress)),
                  static_cast<size_t>(Translation.Length));
      CurrentGuestAddress += Translation.Length;
      Remaining -= Translation.Length;
      Copied += static_cast<size_t>(Translation.Length);
    }
    return true;
  }

  const uint64_t PageCount = static_cast<uint64_t>(__builtin_wasm_memory_size(0));
  uint64_t InvalidOffset {};
  if (!IsInLinearMemory(GuestAddress, RequestedLength, PageCount, InvalidOffset)) {
    return false;
  }
  std::memcpy(HostDestination, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestAddress)), Length);
  return true;
}

bool Wasm64TranslateGuestReadOnlyPage(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestPage,
                                       uint64_t* HostPageOut) noexcept {
  constexpr uint64_t GuestPageSize = uint64_t {1} << GuestPageShift;
  if (Thread == nullptr || Thread->CurrentFrame == nullptr || HostPageOut == nullptr ||
      GuestPage == 0 || (GuestPage & (GuestPageSize - 1)) != 0) {
    return false;
  }

  FEXCore::CPU::WasmGuestMemoryReadGuard Guard;
  auto* Frame = Thread->CurrentFrame;
  auto* AddressSpace = Frame->WasmAddressSpace;
  if (AddressSpace == nullptr || !AddressSpace->PermissionsEnabledLocked(Guard)) {
    return false;
  }

  const auto ReadAccess = AddressSpace->CheckLocked(GuestPage, GuestPageSize, WasmGuestAddressSpace::Read, Guard);
  if (ReadAccess.Kind != WasmGuestAddressSpace::CheckKind::None) {
    return false;
  }
  const auto WriteAccess = AddressSpace->CheckLocked(GuestPage, GuestPageSize, WasmGuestAddressSpace::Write, Guard);
  if (WriteAccess.Kind != WasmGuestAddressSpace::CheckKind::Protection) {
    return false;
  }

  const auto Translation = AddressSpace->TranslateLocked(GuestPage, GuestPageSize, WasmGuestAddressSpace::Read, Guard);
  if (Translation.Kind != WasmGuestAddressSpace::CheckKind::None || Translation.Length != GuestPageSize ||
      Translation.AuxiliaryReadBacking != nullptr) {
    return false;
  }

  const uint64_t PageCount = static_cast<uint64_t>(__builtin_wasm_memory_size(0));
  uint64_t InvalidOffset {};
  if (!IsInLinearMemory(Translation.HostAddress, GuestPageSize, PageCount, InvalidOffset)) {
    return false;
  }

  *HostPageOut = Translation.HostAddress;
  return true;
}
} // namespace FEXCore::CPU
