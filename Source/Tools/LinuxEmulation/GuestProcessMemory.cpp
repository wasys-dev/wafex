// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "Tools/LinuxEmulation/GuestProcessMemory.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/ThreadManager.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

namespace {
constexpr uint64_t GuestPageSize = 4096;
constexpr uint64_t GuestPageMask = GuestPageSize - 1;
constexpr uint64_t GuestIovMax = 1024;
constexpr uint64_t GuestMaxRWCount = static_cast<uint64_t>(INT_MAX) & ~GuestPageMask;
constexpr std::size_t FastIovCount = 8;
static_assert(IOV_MAX == GuestIovMax);
static_assert(sizeof(struct iovec) == 16);

struct GuestIOVectorEntry {
  uint64_t Base;
  uint64_t Length;
};
static_assert(sizeof(GuestIOVectorEntry) == 16);

struct FreeEntries {
  void operator()(GuestIOVectorEntry* Entries) const noexcept {
    std::free(Entries);
  }
};
using EntryAllocation = std::unique_ptr<GuestIOVectorEntry, FreeEntries>;

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

bool IsNumericallyValidGuestRange(uint64_t Base, uint64_t Length, uint32_t GuestAddressBits) noexcept {
  if (GuestAddressBits == 32) {
    constexpr uint64_t GuestAddressLimit = uint64_t {1} << 32;
    return Base < GuestAddressLimit && Length <= GuestAddressLimit - Base;
  }

  constexpr uint64_t TaskMaximum = FEX::HLE::SyscallHandler::TASK_MAX_64BIT;
  return Base <= TaskMaximum && Length <= TaskMaximum - Base;
}

bool TryAdd(uint64_t Base, uint64_t Offset, uint64_t& Result) noexcept {
  if (Offset > std::numeric_limits<uint64_t>::max() - Base) {
    return false;
  }
  Result = Base + Offset;
  return Result <= UINTPTR_MAX;
}

bool TryAddGuestAddress(uint64_t Base, uint64_t Offset, uint64_t& Result, uint32_t GuestAddressBits) noexcept {
  if (!TryAdd(Base, Offset, Result)) {
    return false;
  }
  return GuestAddressBits != 32 || Result < (uint64_t {1} << 32);
}

int ReadGuestIovecs(uint64_t GuestIov, uint64_t Count, GuestIOVectorEntry* Entries, uint32_t IovWordSize, uint32_t GuestAddressBits) noexcept {
  if (Count > GuestIovMax) {
    return EINVAL;
  }
  if (Count == 0) {
    return 0;
  }

  const uint64_t IovEntrySize = 2 * IovWordSize;
  const uint64_t DescriptorBytes = Count * IovEntrySize;
  if (GuestIov == 0 || !IsNumericallyValidGuestRange(GuestIov, DescriptorBytes, GuestAddressBits) || GuestIov > UINTPTR_MAX) {
    return EFAULT;
  }

  if (Count <= FastIovCount) {
    std::array<GuestIOVectorEntry, FastIovCount> Batch64;
    if (IovWordSize == sizeof(uint64_t)) {
      if (Wasm64CopyFromUser(Batch64.data(), reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestIov)),
                              static_cast<size_t>(DescriptorBytes)) == 0) {
        for (uint64_t Index = 0; Index < Count; ++Index) {
          if (std::bit_cast<int64_t>(Batch64[Index].Length) < 0) {
            return EINVAL;
          }
          Entries[Index] = Batch64[Index];
        }
        return 0;
      }
    } else {
      struct GuestIOVec32 {
        uint32_t Base;
        uint32_t Length;
      };
      std::array<GuestIOVec32, FastIovCount> Batch32;
      if (Wasm64CopyFromUser(Batch32.data(), reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestIov)),
                              static_cast<size_t>(DescriptorBytes)) == 0) {
        for (uint64_t Index = 0; Index < Count; ++Index) {
          if (std::bit_cast<int32_t>(Batch32[Index].Length) < 0) {
            return EINVAL;
          }
          Entries[Index] = {Batch32[Index].Base, Batch32[Index].Length};
        }
        return 0;
      }
    }
  }

  for (uint64_t Index = 0; Index < Count; ++Index) {
    const uint64_t Descriptor = GuestIov + Index * IovEntrySize;
    uint64_t RawLength {};
    const auto* GuestLength = reinterpret_cast<const void*>(static_cast<uintptr_t>(Descriptor + IovWordSize));
    if (IovWordSize == sizeof(uint64_t)) {
      if (Wasm64CopyFromUser(&RawLength, GuestLength, sizeof(uint64_t)) != 0) {
        return EFAULT;
      }
      if (std::bit_cast<int64_t>(RawLength) < 0) {
        return EINVAL;
      }
    } else {
      uint32_t RawLength32 {};
      if (Wasm64CopyFromUser(&RawLength32, GuestLength, sizeof(RawLength32)) != 0) {
        return EFAULT;
      }
      if (std::bit_cast<int32_t>(RawLength32) < 0) {
        return EINVAL;
      }
      RawLength = RawLength32;
    }

    uint64_t Base {};
    const auto* GuestBase = reinterpret_cast<const void*>(static_cast<uintptr_t>(Descriptor));
    if (IovWordSize == sizeof(uint64_t)) {
      if (Wasm64CopyFromUser(&Base, GuestBase, sizeof(uint64_t)) != 0) {
        return EFAULT;
      }
    } else {
      uint32_t Base32 {};
      if (Wasm64CopyFromUser(&Base32, GuestBase, sizeof(Base32)) != 0) {
        return EFAULT;
      }
      Base = Base32;
    }
    Entries[Index] = {Base, RawLength};
  }
  return 0;
}

bool IsSupportedPID(FEXCore::Core::CpuStateFrame* Frame, int32_t PID) {
  if (Frame == nullptr || Frame->Thread == nullptr || PID <= 0) {
    return false;
  }

  auto* CurrentThread = FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame);
  if (CurrentThread == nullptr) {
    return false;
  }
  const uint32_t CurrentPID = CurrentThread->ThreadInfo.PID;
  if (CurrentPID == 0 || Frame->Thread->CTX == nullptr) {
    return false;
  }

  // process_vm_* names the process by its TGID; its own address space is the
  // caller's Context-owned guest address space.
  if (static_cast<uint32_t>(PID) == CurrentPID) {
    return true;
  }

  // Linux also accepts a thread ID. Only permit it when ThreadManager still
  // tracks that guest thread in this same FEX Context. The returned metadata
  // is value-only and remains safe to inspect after its lock is released.
  FEX::HLE::WasmThreadMetadata Target {};
  if (FEX::HLE::_SyscallHandler == nullptr || !FEX::HLE::_SyscallHandler->TM.GetWasmThreadMetadata(static_cast<uint32_t>(PID), Target)) {
    return false;
  }
  return Target.TID == static_cast<uint32_t>(PID) && Target.PID == CurrentPID && Target.ContextIdentity == Frame->Thread->CTX;
}

uint64_t FaultOrPrefix(uint64_t Transferred) noexcept {
  return Transferred == 0 ? ErrorResult(EFAULT) : Transferred;
}

uint64_t GuestProcessVM(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint64_t LocalIov, uint64_t LocalIovCount, uint64_t RemoteIov,
                        uint64_t RemoteIovCount, uint64_t Flags, bool IsWrite, uint32_t IovWordSize, uint32_t GuestAddressBits) {
  if (Frame == nullptr || Frame->Thread == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // process_vm_rw checks flags before importing either vector.
  if (Flags != 0) {
    return ErrorResult(EINVAL);
  }
  if (LocalIovCount > GuestIovMax) {
    return ErrorResult(EINVAL);
  }

  std::array<GuestIOVectorEntry, FastIovCount> LocalStack {};
  EntryAllocation LocalAllocation {nullptr};
  GuestIOVectorEntry* LocalEntries = LocalStack.data();
  if (LocalIovCount > LocalStack.size()) {
    LocalAllocation.reset(static_cast<GuestIOVectorEntry*>(std::malloc(static_cast<std::size_t>(LocalIovCount) * sizeof(GuestIOVectorEntry))));
    if (!LocalAllocation) {
      return ErrorResult(ENOMEM);
    }
    LocalEntries = LocalAllocation.get();
  }

  const int LocalReadError = ReadGuestIovecs(LocalIov, LocalIovCount, LocalEntries, IovWordSize, GuestAddressBits);
  if (LocalReadError != 0) {
    return ErrorResult(LocalReadError);
  }

  uint64_t LocalTotal = 0;
  if (LocalIovCount == 1) {
    // import_iovec's one-segment fast path caps before access_ok.
    const uint64_t SelectedLength = std::min(LocalEntries[0].Length, GuestMaxRWCount);
    if (!IsNumericallyValidGuestRange(LocalEntries[0].Base, SelectedLength, GuestAddressBits)) {
      return ErrorResult(EFAULT);
    }
    LocalEntries[0].Length = SelectedLength;
    LocalTotal = SelectedLength;
  } else {
    // For multiple segments import_iovec checks each complete numeric range
    // before capping the cumulative transfer size.
    for (uint64_t Index = 0; Index < LocalIovCount; ++Index) {
      auto& Entry = LocalEntries[Index];
      if (!IsNumericallyValidGuestRange(Entry.Base, Entry.Length, GuestAddressBits)) {
        return ErrorResult(EFAULT);
      }
      const uint64_t SelectedLength = std::min(Entry.Length, GuestMaxRWCount - LocalTotal);
      Entry.Length = SelectedLength;
      LocalTotal += SelectedLength;
    }
  }

  // A zero local iterator skips remote vector import and task lookup in Linux.
  if (LocalTotal == 0) {
    return 0;
  }
  if (RemoteIovCount > GuestIovMax) {
    return ErrorResult(EINVAL);
  }

  std::array<GuestIOVectorEntry, FastIovCount> RemoteStack {};
  EntryAllocation RemoteAllocation {nullptr};
  GuestIOVectorEntry* RemoteEntries = RemoteStack.data();
  if (RemoteIovCount > RemoteStack.size()) {
    RemoteAllocation.reset(static_cast<GuestIOVectorEntry*>(std::malloc(static_cast<std::size_t>(RemoteIovCount) * sizeof(GuestIOVectorEntry))));
    if (!RemoteAllocation) {
      return ErrorResult(ENOMEM);
    }
    RemoteEntries = RemoteAllocation.get();
  }

  const int RemoteReadError = ReadGuestIovecs(RemoteIov, RemoteIovCount, RemoteEntries, IovWordSize, GuestAddressBits);
  if (RemoteReadError != 0) {
    return ErrorResult(RemoteReadError);
  }

  bool HasRemoteBytes = false;
  for (uint64_t Index = 0; Index < RemoteIovCount; ++Index) {
    HasRemoteBytes |= RemoteEntries[Index].Length != 0;
  }
  // process_vm_rw_core does this fast path before finding the target task.
  if (!HasRemoteBytes) {
    return 0;
  }
  if (!IsSupportedPID(Frame, PID)) {
    return ErrorResult(EOPNOTSUPP);
  }

  std::array<std::byte, GuestPageSize> BounceBuffer {};
  uint64_t LocalIndex = 0;
  uint64_t LocalOffset = 0;
  uint64_t LocalRemaining = LocalTotal;
  uint64_t Transferred = 0;

  for (uint64_t RemoteIndex = 0; RemoteIndex < RemoteIovCount && LocalRemaining != 0; ++RemoteIndex) {
    uint64_t RemoteOffset = 0;
    const auto& RemoteEntry = RemoteEntries[RemoteIndex];

    while (RemoteOffset < RemoteEntry.Length && LocalRemaining != 0) {
      while (LocalIndex < LocalIovCount && LocalOffset >= LocalEntries[LocalIndex].Length) {
        ++LocalIndex;
        LocalOffset = 0;
      }
      if (LocalIndex == LocalIovCount) {
        break;
      }

      const auto& LocalEntry = LocalEntries[LocalIndex];
      uint64_t LocalAddress {};
      uint64_t RemoteAddress {};
      if (!TryAddGuestAddress(LocalEntry.Base, LocalOffset, LocalAddress, GuestAddressBits) ||
          !TryAddGuestAddress(RemoteEntry.Base, RemoteOffset, RemoteAddress, GuestAddressBits)) {
        return FaultOrPrefix(Transferred);
      }

      uint64_t Chunk = std::min<uint64_t>(BounceBuffer.size(), LocalEntry.Length - LocalOffset);
      Chunk = std::min(Chunk, RemoteEntry.Length - RemoteOffset);
      Chunk = std::min(Chunk, LocalRemaining);
      Chunk = std::min(Chunk, GuestPageSize - (LocalAddress & GuestPageMask));
      Chunk = std::min(Chunk, GuestPageSize - (RemoteAddress & GuestPageMask));
      Chunk = std::min(Chunk, std::numeric_limits<uint64_t>::max() - RemoteAddress);
      if (Chunk == 0) {
        return FaultOrPrefix(Transferred);
      }

      const uint64_t SourceAddress = IsWrite ? LocalAddress : RemoteAddress;
      const uint64_t DestinationAddress = IsWrite ? RemoteAddress : LocalAddress;
      if (Wasm64CopyFromUser(BounceBuffer.data(), reinterpret_cast<const void*>(static_cast<uintptr_t>(SourceAddress)),
                              static_cast<std::size_t>(Chunk)) != 0) {
        return FaultOrPrefix(Transferred);
      }
      if (Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(DestinationAddress)), BounceBuffer.data(),
                            static_cast<std::size_t>(Chunk)) != 0) {
        return FaultOrPrefix(Transferred);
      }

      LocalOffset += Chunk;
      RemoteOffset += Chunk;
      LocalRemaining -= Chunk;
      Transferred += Chunk;
    }
  }

  return Transferred;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestProcessVMReadv(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint64_t LocalIov,
                                                                      uint64_t LocalIovCount, uint64_t RemoteIov, uint64_t RemoteIovCount,
                                                                      uint64_t Flags) {
  return GuestProcessVM(Frame, PID, LocalIov, LocalIovCount, RemoteIov, RemoteIovCount, Flags, false, sizeof(uint64_t), 64);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestProcessVMWritev(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint64_t LocalIov,
                                                                       uint64_t LocalIovCount, uint64_t RemoteIov, uint64_t RemoteIovCount,
                                                                       uint64_t Flags) {
  return GuestProcessVM(Frame, PID, LocalIov, LocalIovCount, RemoteIov, RemoteIovCount, Flags, true, sizeof(uint64_t), 64);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestProcessVMReadv32(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint64_t LocalIov,
                                                                        uint32_t LocalIovCount, uint64_t RemoteIov, uint32_t RemoteIovCount,
                                                                        uint32_t Flags) {
  return GuestProcessVM(Frame, PID, LocalIov, LocalIovCount, RemoteIov, RemoteIovCount, Flags, false, sizeof(uint32_t), 32);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestProcessVMWritev32(FEXCore::Core::CpuStateFrame* Frame, int32_t PID,
                                                                         uint64_t LocalIov, uint32_t LocalIovCount, uint64_t RemoteIov,
                                                                         uint32_t RemoteIovCount, uint32_t Flags) {
  return GuestProcessVM(Frame, PID, LocalIov, LocalIovCount, RemoteIov, RemoteIovCount, Flags, true, sizeof(uint32_t), 32);
}
