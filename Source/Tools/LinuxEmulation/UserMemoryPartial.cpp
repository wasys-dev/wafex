// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/UserMemory.h"

#include "Interface/Core/Helpers/CodeInvalidation.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestAuxiliaryReadBacking.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Tools/LinuxEmulation/UserCopyStackGrowth.h"
#include "Interface/Core/Runtime/GuestMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>

namespace {
constexpr uint32_t WasmPageShift = 16;
constexpr uint64_t GuestTaskAddressLimit = uint64_t {1} << 48;

static_assert(sizeof(std::uintptr_t) == sizeof(std::uint64_t));
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));

std::size_t LinearMemoryBytesAvailable(uint64_t Address) noexcept {
  if (Address == 0 || Address > std::numeric_limits<std::uintptr_t>::max()) {
    return 0;
  }

  const uint64_t PageCount = static_cast<uint64_t>(__builtin_wasm_memory_size(0));
  const uint64_t PageIndex = Address >> WasmPageShift;
  if (PageIndex >= PageCount) {
    return 0;
  }

  const uint64_t PageOffset = Address & ((uint64_t {1} << WasmPageShift) - 1);
  const uint64_t FirstPageBytes = (uint64_t {1} << WasmPageShift) - PageOffset;
  const uint64_t RemainingPages = PageCount - PageIndex - 1;
  if (RemainingPages > ((std::numeric_limits<uint64_t>::max() - FirstPageBytes) >> WasmPageShift)) {
    return std::numeric_limits<std::size_t>::max();
  }

  const uint64_t Available = FirstPageBytes + (RemainingPages << WasmPageShift);
  return Available > std::numeric_limits<std::size_t>::max() ? std::numeric_limits<std::size_t>::max() : static_cast<std::size_t>(Available);
}

} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::size_t Wasm64CopyToUserPartial(void* Dest, const void* Src, std::size_t Size) {
  if (Size == 0) {
    return 0;
  }
  if (Dest == nullptr || Src == nullptr) {
    return Size;
  }

  // Never read beyond the owned result buffer, even if the guest destination
  // faults partway through its mapping.
  if (WafexValidateUserRange(Src, Size) != 0) {
    return Size;
  }

  const uint64_t GuestAddress = static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(Dest));
  if (GuestAddress >= GuestTaskAddressLimit || static_cast<uint64_t>(Size) > GuestTaskAddressLimit - GuestAddress) {
    return Size;
  }

  const auto* HostSource = static_cast<const uint8_t*>(Src);
#if defined(ARCHITECTURE_wasm64)
  FEXCore::Core::CpuStateFrame* Frame = FEXCore::CPU::GetCurrentWasmGuestFrame();
  std::size_t Copied = 0;
  for (;;) {
    bool NeedsGrowth = false;
    uint64_t FaultAddress {};
    bool Done = false;
    std::array<FEXCore::CPU::WasmGuestAddressSpace::SmcInvalidationRange, 16> SmcRanges {};
    size_t SmcRangeCount = 0;
    bool SmcOverflowed = false;
    const std::size_t CopiedBefore = Copied;
    {
      FEXCore::CPU::WasmGuestMemoryGuard Guard;
      if (Frame && Frame->WasmAddressSpace && Frame->WasmAddressSpace->PermissionsEnabledLocked(Guard)) {
        auto* AddressSpace = Frame->WasmAddressSpace;
        while (Copied < Size) {
          const uint64_t Remaining = static_cast<uint64_t>(Size - Copied);
          const auto Translation = AddressSpace->TranslateWriteLocked(GuestAddress + Copied, Remaining, Guard);
          if (Translation.Kind == FEXCore::CPU::WasmGuestAddressSpace::CheckKind::Unmapped) {
            NeedsGrowth = true;
            FaultAddress = Translation.Address;
            break;
          }
          if (Translation.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None || Translation.Length == 0 ||
              Translation.Length > Remaining || Translation.Length > std::numeric_limits<std::size_t>::max()) {
            Done = true;
            break;
          }

          const std::size_t SpanSize = static_cast<std::size_t>(Translation.Length);
          if (Translation.AuxiliaryReadBacking != nullptr) {
            if (!Translation.AuxiliaryReadBacking->IsWritable() ||
                !Translation.AuxiliaryReadBacking->Contains(Translation.HostAddress, Translation.Length)) {
              Done = true;
              break;
            }
            const auto SourceSpan = std::as_bytes(std::span<const uint8_t> {HostSource + Copied, SpanSize});
            // Write may commit a prefix before returning an error, so dirty the
            // entire validated span before attempting it while Guard is held.
            FEXCore::CPU::MarkFrameDirtyRange(Frame, GuestAddress + Copied, Translation.Length);
            if (Translation.AuxiliaryReadBacking->Write(Translation.HostAddress, SourceSpan) != 0) {
              Done = true;
              break;
            }
            Copied += SpanSize;
            continue;
          }

          if (Translation.HostAddress > std::numeric_limits<std::uintptr_t>::max()) {
            Done = true;
            break;
          }
          const std::size_t CopySize = std::min(SpanSize, LinearMemoryBytesAvailable(Translation.HostAddress));
          if (CopySize == 0) {
            Done = true;
            break;
          }

          auto* Backing = reinterpret_cast<void*>(static_cast<std::uintptr_t>(Translation.HostAddress));
          AddressSpace->MarkPrivateFileCowLocked(GuestAddress + Copied, static_cast<uint64_t>(CopySize), Guard);
          std::memcpy(Backing, HostSource + Copied, CopySize);
          FEXCore::CPU::MarkFrameDirtyRange(Frame, GuestAddress + Copied, static_cast<uint64_t>(CopySize));
          AddressSpace->MarkSharedFileWriteLocked(GuestAddress + Copied, static_cast<uint64_t>(CopySize), Guard);
          Copied += CopySize;
          if (CopySize != SpanSize) {
            Done = true;
            break;
          }
        }
        if (Copied > CopiedBefore && AddressSpace->GetTrackedCodePageCountFast() != 0) {
          SmcRangeCount = AddressSpace->ConsumeTrackedCodePagesLocked(
            GuestAddress + CopiedBefore, static_cast<uint64_t>(Copied - CopiedBefore), SmcRanges, SmcOverflowed, Guard);
        }
        if (!NeedsGrowth) {
          Done = true;
        }
      } else {
        // Without an enabled software map, guest addresses remain identity
        // linear-memory offsets; this path has no grow-down VMA metadata.
        const std::size_t CopySize = std::min(Size, LinearMemoryBytesAvailable(GuestAddress));
        if (CopySize != 0) {
          std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), HostSource, CopySize);
          FEXCore::CPU::MarkFrameDirtyRange(Frame, GuestAddress, static_cast<uint64_t>(CopySize));
        }
        return Size - CopySize;
      }
    }

    if (SmcRangeCount != 0) {
      if (SmcOverflowed) {
        FEXCore::CPU::WafexInvalidateCodeRange(Frame, (GuestAddress + CopiedBefore) & ~FEXCore::CPU::WasmMemoryPageMask,
                                                 static_cast<uint64_t>(Copied - CopiedBefore) + FEXCore::CPU::WasmMemoryPageSize);
      } else {
        for (size_t i = 0; i < SmcRangeCount; ++i) {
          FEXCore::CPU::WafexInvalidateCodeRange(Frame, SmcRanges[i].Base, SmcRanges[i].Length);
        }
      }
    }
    if (Done) {
      return Size - Copied;
    }

#if WAFEX_SOFTWARE_MAPPINGS
    if (!NeedsGrowth || !FEXCore::CPU::TryGrowWasmUserCopyStack(Frame, FaultAddress, true)) {
      return Size - Copied;
    }
#else
    return Size - Copied;
#endif
  }
#else
  // Non-wasm64 guest addresses use identity linear-memory offsets.
  const std::size_t CopySize = std::min(Size, LinearMemoryBytesAvailable(GuestAddress));
  if (CopySize != 0) {
    std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), HostSource, CopySize);
    FEXCore::CPU::MarkFrameDirtyRange(nullptr, GuestAddress, static_cast<uint64_t>(CopySize));
  }
  return Size - CopySize;
#endif
}
