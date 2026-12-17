// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/UserMemory.h"
#include "Interface/Core/Helpers/CodeInvalidation.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestAuxiliaryReadBacking.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserCopyStackGrowth.h"
#include "Interface/Core/Runtime/GuestMemory.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"

#include <FEXCore/Core/CoreState.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <span>

namespace FEXCore::CPU {
#if defined(ARCHITECTURE_wasm64) && WAFEX_SOFTWARE_MAPPINGS
namespace {
  constinit std::atomic<WasmUserCopyStackGrowthFunction> UserCopyStackGrowthFunction {};
}

void SetWasmUserCopyStackGrowthFunction(WasmUserCopyStackGrowthFunction Function) noexcept {
  UserCopyStackGrowthFunction.store(Function, std::memory_order_release);
}

bool TryGrowWasmUserCopyStack(Core::CpuStateFrame* Frame, uint64_t FaultAddress, bool IsWrite) noexcept {
  const auto Function = UserCopyStackGrowthFunction.load(std::memory_order_acquire);
  return Frame != nullptr && Function != nullptr && Function(Frame, FaultAddress, IsWrite);
}
#endif
} // namespace FEXCore::CPU

namespace {
constexpr unsigned int WasmPageShift = 16;

bool IsInLinearMemory(const void* Pointer, std::size_t Size, uintptr_t PageCount) {
  if (Pointer == nullptr) {
    return false;
  }

  const uintptr_t Address = reinterpret_cast<uintptr_t>(Pointer);
  if (Size - 1 > UINTPTR_MAX - Address) {
    return false;
  }

  const uintptr_t LastByte = Address + Size - 1;
  return (LastByte >> WasmPageShift) < PageCount;
}

enum class GuestBufferDirection : uint8_t {
  FromGuest,
  ToGuest,
};

// Valid only under the guard that validated the range. In particular, a
// preflight before a blocking system call must not retain the host pointer.
struct CopyBacking {
  void* SingleSpan {};
  bool RequiresWriteTracking {};
};

template<typename GuardT>
bool ValidateMappedGuestRangeLocked(FEXCore::CPU::WasmGuestAddressSpace* AddressSpace, uint64_t Address, std::size_t Size,
                                    uint32_t RequiredProtection, const GuardT& Guard,
                                    bool AllowAuxiliaryRead, bool AllowAuxiliaryWrite,
                                    CopyBacking* Backing) noexcept {
  const uint64_t TotalSize = static_cast<uint64_t>(Size);
  if (TotalSize > UINT64_MAX - Address) {
    return false;
  }

  // Each translation checks the mapping, permissions and bus errors. Finish
  // validating every span before accessing any of them, even for a short copy.
  uint64_t Offset = 0;
  while (Offset < TotalSize) {
    const uint64_t Remaining = TotalSize - Offset;
    const bool UseAuxiliaryRead = AllowAuxiliaryRead && RequiredProtection == FEXCore::CPU::WasmGuestAddressSpace::Read;
    const bool UseAuxiliaryWrite = AllowAuxiliaryWrite && RequiredProtection == FEXCore::CPU::WasmGuestAddressSpace::Write;
    const auto Translation = UseAuxiliaryRead
                               ? AddressSpace->TranslateReadLocked(Address + Offset, Remaining, Guard)
                               : UseAuxiliaryWrite
                                   ? AddressSpace->TranslateWriteLocked(Address + Offset, Remaining, Guard)
                                   : AddressSpace->TranslateLocked(Address + Offset, Remaining, RequiredProtection, Guard);
    if (Translation.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None || Translation.Length == 0 ||
        Translation.Length > Remaining || Translation.Length > SIZE_MAX) {
      return false;
    }
    if (Backing && Translation.RequiresWriteTracking) {
      Backing->RequiresWriteTracking = true;
    }

    if (Translation.AuxiliaryReadBacking) {
      const bool ReadAllowed = UseAuxiliaryRead && RequiredProtection == FEXCore::CPU::WasmGuestAddressSpace::Read;
      const bool WriteAllowed = UseAuxiliaryWrite && RequiredProtection == FEXCore::CPU::WasmGuestAddressSpace::Write &&
                                Translation.AuxiliaryReadBacking->IsWritable();
      if ((!ReadAllowed && !WriteAllowed) ||
          !Translation.AuxiliaryReadBacking->Contains(Translation.HostAddress, Translation.Length)) {
        return false;
      }
    } else {
      if (Translation.HostAddress > UINTPTR_MAX) {
        return false;
      }
      auto* Host = reinterpret_cast<void*>(static_cast<uintptr_t>(Translation.HostAddress));
      if (WafexValidateUserRange(Host, static_cast<std::size_t>(Translation.Length)) != 0) {
        return false;
      }
      if (Backing && Translation.Length == TotalSize) {
        Backing->SingleSpan = Host;
      }
    }
    Offset += Translation.Length;
  }
  return true;
}

template<typename GuardT>
int ValidateGuestRangeLocked(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size, uint32_t RequiredProtection,
                             const GuardT& Guard, bool* UsesAddressSpace = nullptr,
                             bool AllowAuxiliaryRead = false, bool AllowAuxiliaryWrite = false,
                             CopyBacking* Backing = nullptr) noexcept {
  if (UsesAddressSpace) {
    *UsesAddressSpace = false;
  }
  if (Backing) {
    *Backing = {};
  }
  if (Size == 0) {
    return 0;
  }

#if ARCHITECTURE_wasm64
  if (Frame && Frame->WasmAddressSpace && Frame->WasmAddressSpace->PermissionsEnabledLocked(Guard)) {
    if (UsesAddressSpace) {
      *UsesAddressSpace = true;
    }
    return ValidateMappedGuestRangeLocked(Frame->WasmAddressSpace, Address, Size, RequiredProtection, Guard,
                                          AllowAuxiliaryRead, AllowAuxiliaryWrite, Backing)
             ? 0
             : EFAULT;
  }
#else
  (void)Frame;
  (void)RequiredProtection;
  (void)Guard;
  (void)AllowAuxiliaryRead;
  (void)AllowAuxiliaryWrite;
#endif

  if (Address > UINTPTR_MAX) {
    return EFAULT;
  }
  return WafexValidateUserRange(reinterpret_cast<const void*>(static_cast<uintptr_t>(Address)), Size);
}

int CopyUserMemory(void* Dest, const void* Src, std::size_t Size, GuestBufferDirection Direction) {
  if (Size == 0) {
    return 0;
  }
  if (Dest == nullptr || Src == nullptr) {
    return EFAULT;
  }

  FEXCore::Core::CpuStateFrame* Frame = nullptr;
#if defined(ARCHITECTURE_wasm64)
  Frame = FEXCore::CPU::GetCurrentWasmGuestFrame();
#endif

  const bool IsWrite = Direction == GuestBufferDirection::ToGuest;
  const void* GuestPointer = IsWrite ? Dest : Src;
  const void* HostBuffer = IsWrite ? Src : Dest;
  const uint64_t GuestAddress = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(GuestPointer));
  const uint32_t RequiredProtection = IsWrite ? FEXCore::CPU::WasmGuestAddressSpace::Write : FEXCore::CPU::WasmGuestAddressSpace::Read;

  if (!IsWrite) {
    for (;;) {
      bool NeedsGrowth = false;
      uint64_t FaultAddress {};
      {
        FEXCore::CPU::WasmGuestMemoryReadGuard Guard;
        bool UsesAddressSpace = false;
        CopyBacking Source;
        const int GuestRangeError = ValidateGuestRangeLocked(Frame, GuestAddress, Size, RequiredProtection, Guard,
                                                             &UsesAddressSpace, true, false, &Source);
        if (GuestRangeError != 0) {
#if defined(ARCHITECTURE_wasm64) && WAFEX_SOFTWARE_MAPPINGS
          if (UsesAddressSpace && Frame != nullptr && Frame->WasmAddressSpace != nullptr) {
            const auto Check = Frame->WasmAddressSpace->CheckLocked(GuestAddress, static_cast<uint64_t>(Size), RequiredProtection, Guard);
            if (Check.Kind == FEXCore::CPU::WasmGuestAddressSpace::CheckKind::Unmapped) {
              NeedsGrowth = true;
              FaultAddress = Check.Address;
            } else {
              return EFAULT;
            }
          } else {
            return EFAULT;
          }
#else
          return EFAULT;
#endif
        } else if (UsesAddressSpace) {
          if (WafexValidateUserRange(HostBuffer, Size) != 0) {
            return EFAULT;
          }
          if (Source.SingleSpan) {
            std::memcpy(Dest, Source.SingleSpan, Size);
            return 0;
          }
          auto* AddressSpace = Frame->WasmAddressSpace;
          const uint64_t TotalSize = static_cast<uint64_t>(Size);
          uint64_t Copied = 0;
          auto* HostDestination = static_cast<uint8_t*>(Dest);
          while (Copied < TotalSize) {
            const uint64_t Remaining = TotalSize - Copied;
            const auto Translation = AddressSpace->TranslateReadLocked(GuestAddress + Copied, Remaining, Guard);
            const auto SpanSize = static_cast<std::size_t>(Translation.Length);
            if (Translation.AuxiliaryReadBacking) {
              auto DestinationSpan = std::span<std::byte> {reinterpret_cast<std::byte*>(HostDestination + Copied), SpanSize};
              if (Translation.AuxiliaryReadBacking->Read(Translation.HostAddress, DestinationSpan) != 0) {
                return EFAULT;
              }
            } else {
              auto* Backing = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(Translation.HostAddress));
              std::memcpy(HostDestination + Copied, Backing, SpanSize);
            }
            Copied += Translation.Length;
          }
          return 0;
        } else {
          if (WafexValidateUserRange(Dest, Size) != 0 || WafexValidateUserRange(Src, Size) != 0) {
            return EFAULT;
          }
          std::memcpy(Dest, Src, Size);
          return 0;
        }
      }

#if defined(ARCHITECTURE_wasm64) && WAFEX_SOFTWARE_MAPPINGS
      if (!NeedsGrowth || !FEXCore::CPU::TryGrowWasmUserCopyStack(Frame, FaultAddress, false)) {
        return EFAULT;
      }
#else
      return EFAULT;
#endif
    }
  }

  // Fast-path for CopyToUser under WasmGuestMemoryReadGuard when all spans are
  // directly writable (non-COW, non-SharedFileChunk, non-auxiliary).
  {
    FEXCore::CPU::WasmGuestMemoryReadGuard ReadGuard;
    bool UsesAddressSpace = false;
    CopyBacking Target;
    const int GuestRangeError = ValidateGuestRangeLocked(Frame, GuestAddress, Size, RequiredProtection, ReadGuard,
                                                         &UsesAddressSpace, false, true, &Target);
    if (GuestRangeError == 0) {
      if (!UsesAddressSpace) {
        if (WafexValidateUserRange(Dest, Size) != 0 || WafexValidateUserRange(Src, Size) != 0) {
          return EFAULT;
        }
        std::memcpy(Dest, Src, Size);
        FEXCore::CPU::MarkFrameDirtyRange(Frame, GuestAddress, Size);
        return 0;
      }
      if (!Target.RequiresWriteTracking) {
        if (WafexValidateUserRange(HostBuffer, Size) != 0) {
          return EFAULT;
        }
        if (Target.SingleSpan) {
          std::memcpy(Target.SingleSpan, Src, Size);
          FEXCore::CPU::MarkFrameDirtyRange(Frame, GuestAddress, Size);
          return 0;
        }
        auto* AddressSpace = Frame->WasmAddressSpace;
        const uint64_t TotalSize = static_cast<uint64_t>(Size);
        uint64_t Copied = 0;
        const auto* HostSource = static_cast<const uint8_t*>(Src);
        while (Copied < TotalSize) {
          const uint64_t Remaining = TotalSize - Copied;
          const auto Translation = AddressSpace->TranslateLocked(
              GuestAddress + Copied, Remaining, FEXCore::CPU::WasmGuestAddressSpace::Write, ReadGuard);
          const auto SpanSize = static_cast<std::size_t>(Translation.Length);
          auto* Backing = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(Translation.HostAddress));
          std::memcpy(Backing, HostSource + Copied, SpanSize);
          Copied += Translation.Length;
        }
        FEXCore::CPU::MarkFrameDirtyRange(Frame, GuestAddress, Size);
        return 0;
      }
    }
  }

  for (;;) {
    bool NeedsGrowth = false;
    uint64_t FaultAddress {};
    bool CopySucceeded = false;
#if defined(ARCHITECTURE_wasm64)
    std::array<FEXCore::CPU::WasmGuestAddressSpace::SmcInvalidationRange, 16> SmcRanges {};
    size_t SmcRangeCount = 0;
    bool SmcOverflowed = false;
#endif
    {
      FEXCore::CPU::WasmGuestMemoryGuard Guard;
      bool UsesAddressSpace = false;
      const int GuestRangeError = ValidateGuestRangeLocked(Frame, GuestAddress, Size, RequiredProtection, Guard,
                                                           &UsesAddressSpace, !IsWrite, IsWrite);
      if (GuestRangeError != 0) {
#if defined(ARCHITECTURE_wasm64) && WAFEX_SOFTWARE_MAPPINGS
        if (UsesAddressSpace && Frame != nullptr && Frame->WasmAddressSpace != nullptr) {
          const auto Check = Frame->WasmAddressSpace->CheckLocked(GuestAddress, static_cast<uint64_t>(Size), RequiredProtection, Guard);
          if (Check.Kind == FEXCore::CPU::WasmGuestAddressSpace::CheckKind::Unmapped) {
            NeedsGrowth = true;
            FaultAddress = Check.Address;
          } else {
            return EFAULT;
          }
        } else {
          return EFAULT;
        }
#else
        return EFAULT;
#endif
      } else if (UsesAddressSpace) {
        if (WafexValidateUserRange(HostBuffer, Size) != 0) {
          return EFAULT;
        }

        // The guest map and Wasm linear memory remain protected for both passes,
        // so every translation here is one of the spans preflighted above.
        auto* AddressSpace = Frame->WasmAddressSpace;
        if (IsWrite) {
          AddressSpace->MarkPrivateFileCowLocked(GuestAddress, static_cast<uint64_t>(Size), Guard);
        }
        const uint64_t TotalSize = static_cast<uint64_t>(Size);
        uint64_t Copied = 0;
        const auto* HostSource = IsWrite ? static_cast<const uint8_t*>(Src) : nullptr;
        auto* HostDestination = IsWrite ? nullptr : static_cast<uint8_t*>(Dest);
        while (Copied < TotalSize) {
          const uint64_t Remaining = TotalSize - Copied;
          const auto Translation = IsWrite
                                     ? AddressSpace->TranslateWriteLocked(GuestAddress + Copied, Remaining, Guard)
                                     : AddressSpace->TranslateReadLocked(GuestAddress + Copied, Remaining, Guard);
          const auto SpanSize = static_cast<std::size_t>(Translation.Length);
          if (!IsWrite && Translation.AuxiliaryReadBacking) {
            auto DestinationSpan = std::span<std::byte> {reinterpret_cast<std::byte*>(HostDestination + Copied), SpanSize};
            if (Translation.AuxiliaryReadBacking->Read(Translation.HostAddress, DestinationSpan) != 0) {
              return EFAULT;
            }
          } else if (IsWrite && Translation.AuxiliaryReadBacking) {
            const auto SourceSpan = std::as_bytes(std::span<const uint8_t> {HostSource + Copied, SpanSize});
            // The backing write may fail after a partial commit. Mark while
            // the writer guard is held so snapshots cannot consume it early.
            FEXCore::CPU::MarkFrameDirtyRange(Frame, GuestAddress + Copied, SpanSize);
            if (Translation.AuxiliaryReadBacking->Write(Translation.HostAddress, SourceSpan) != 0) {
              return EFAULT;
            }
          } else if (IsWrite) {
            auto* Backing = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(Translation.HostAddress));
            std::memcpy(Backing, HostSource + Copied, SpanSize);
            AddressSpace->MarkSharedFileWriteLocked(GuestAddress + Copied, Translation.Length, Guard);
            FEXCore::CPU::MarkFrameDirtyRange(Frame, GuestAddress + Copied, SpanSize);
          } else {
            auto* Backing = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(Translation.HostAddress));
            std::memcpy(HostDestination + Copied, Backing, SpanSize);
          }
          Copied += Translation.Length;
        }
#if defined(ARCHITECTURE_wasm64)
        if (IsWrite && AddressSpace->GetTrackedCodePageCountFast() != 0) {
          SmcRangeCount = AddressSpace->ConsumeTrackedCodePagesLocked(GuestAddress, TotalSize, SmcRanges, SmcOverflowed, Guard);
        }
#endif
        CopySucceeded = true;
      } else {
        // Without an enabled guest map, user pointers retain the legacy identity
        // mapping and both ranges must lie in Wasm linear memory.
        if (WafexValidateUserRange(Dest, Size) != 0 || WafexValidateUserRange(Src, Size) != 0) {
          return EFAULT;
        }
        std::memcpy(Dest, Src, Size);
        FEXCore::CPU::MarkFrameDirtyRange(Frame, GuestAddress, Size);
        return 0;
      }
    }

    if (CopySucceeded) {
#if defined(ARCHITECTURE_wasm64)
      if (SmcRangeCount != 0) {
        if (SmcOverflowed) {
          FEXCore::CPU::WafexInvalidateCodeRange(Frame, GuestAddress & ~FEXCore::CPU::WasmMemoryPageMask,
                                                   static_cast<uint64_t>(Size) + FEXCore::CPU::WasmMemoryPageSize);
        } else {
          for (size_t i = 0; i < SmcRangeCount; ++i) {
            FEXCore::CPU::WafexInvalidateCodeRange(Frame, SmcRanges[i].Base, SmcRanges[i].Length);
          }
        }
      }
#endif
      return 0;
    }

#if defined(ARCHITECTURE_wasm64) && WAFEX_SOFTWARE_MAPPINGS
    if (!NeedsGrowth || !FEXCore::CPU::TryGrowWasmUserCopyStack(Frame, FaultAddress, IsWrite)) {
      return EFAULT;
    }
#else
    return EFAULT;
#endif
  }
}
} // namespace

namespace FEXCore::CPU {
int ValidateWasmCopyFromGuestRange(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size) noexcept {
  if (Size == 0) {
    return 0;
  }

  WasmGuestMemoryReadGuard Guard;
  return ValidateGuestRangeLocked(Frame, Address, Size, WasmGuestAddressSpace::Read, Guard, nullptr, true);
}

int ValidateWasmCopyToGuestRange(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size) noexcept {
  if (Size == 0) {
    return 0;
  }

  WasmGuestMemoryReadGuard Guard;
  return ValidateGuestRangeLocked(Frame, Address, Size, WasmGuestAddressSpace::Write, Guard, nullptr, false, true);
}
} // namespace FEXCore::CPU

extern "C" FEX_DEFAULT_VISIBILITY int
WafexValidateGuestRange(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size, uint32_t RequiredProtection) {
  if (Size == 0) {
    return 0;
  }

  FEXCore::CPU::WasmGuestMemoryReadGuard Guard;
  return ValidateGuestRangeLocked(Frame, Address, Size, RequiredProtection, Guard);
}

extern "C" FEX_DEFAULT_VISIBILITY int
WafexPrepareGuestRangeForIO(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size,
                              uint32_t RequiredProtection) noexcept {
  if (Size == 0) {
    return 0;
  }

#if defined(ARCHITECTURE_wasm64) && WAFEX_SOFTWARE_MAPPINGS
  for (;;) {
    bool NeedsGrowth = false;
    uint64_t FaultAddress {};
    {
      FEXCore::CPU::WasmGuestMemoryReadGuard Guard;
      bool UsesAddressSpace = false;
      const int GuestRangeError = ValidateGuestRangeLocked(Frame, Address, Size, RequiredProtection, Guard, &UsesAddressSpace);
      if (GuestRangeError == 0) {
        return 0;
      }

      if (!UsesAddressSpace || Frame == nullptr || Frame->WasmAddressSpace == nullptr) {
        return GuestRangeError;
      }

      const auto Check = Frame->WasmAddressSpace->CheckLocked(Address, static_cast<uint64_t>(Size), RequiredProtection, Guard);
      if (Check.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::Unmapped) {
        return EFAULT;
      }
      NeedsGrowth = true;
      FaultAddress = Check.Address;
    }

    if (!NeedsGrowth || !FEXCore::CPU::TryGrowWasmUserCopyStack(
                          Frame, FaultAddress, (RequiredProtection & FEXCore::CPU::WasmGuestAddressSpace::Write) != 0)) {
      return EFAULT;
    }
  }
#else
  FEXCore::CPU::WasmGuestMemoryGuard Guard;
  return ValidateGuestRangeLocked(Frame, Address, Size, RequiredProtection, Guard);
#endif
}

extern "C" int WafexValidateUserRange(const void* Pointer, std::size_t Size) {
  if (Size == 0) {
    return 0;
  }
  return IsInLinearMemory(Pointer, Size, __builtin_wasm_memory_size(0)) ? 0 : EFAULT;
}

extern "C" FEX_DEFAULT_VISIBILITY int Wasm64CopyFromUser(void* Dest, const void* Src, std::size_t Size) {
  return CopyUserMemory(Dest, Src, Size, GuestBufferDirection::FromGuest);
}

extern "C" FEX_DEFAULT_VISIBILITY int Wasm64CopyToUser(void* Dest, const void* Src, std::size_t Size) {
  return CopyUserMemory(Dest, Src, Size, GuestBufferDirection::ToGuest);
}
