// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestSharedMemoryMapping.h"

#include "FEXWasm/GuestAddressSpace.h"
#include "FEXWasm/HostSyscall.h"
#include "Interface/Context/Context.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/SyscallsVMATracking.h"

#include <FEXCore/Utils/SignalScopeGuards.h>
#include <FEXCore/Utils/LogManager.h>

#include <algorithm>
#include <asm/shmbuf.h>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace FEX::HLE {
namespace {
constexpr std::uint64_t GuestPageSize = 4096;
constexpr std::uint64_t GuestPageMask = GuestPageSize - 1;
constexpr std::uint32_t GuestProtectionMask = FEXCore::CPU::WasmGuestAddressSpace::Read |
                                               FEXCore::CPU::WasmGuestAddressSpace::Write |
                                               FEXCore::CPU::WasmGuestAddressSpace::Execute;

static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(long) == sizeof(std::uint64_t));
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));
static_assert(sizeof(struct shmid64_ds) == 112);
static_assert(offsetof(struct shmid64_ds, shm_segsz) == 48);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t HostErrorResult() noexcept {
  const int Error = errno;
  return ErrorResult(Error != 0 ? Error : EIO);
}

bool IsError(std::uint64_t Result) noexcept {
  return static_cast<std::int64_t>(Result) < 0;
}

struct HostAttachment final {
  explicit HostAttachment(void* Address) noexcept
    : Address {Address} {}

  ~HostAttachment() noexcept {
    const int SavedErrno = errno;
    (void)::shmdt(Address);
    errno = SavedErrno;
  }

  HostAttachment(const HostAttachment&) = delete;
  HostAttachment& operator=(const HostAttachment&) = delete;

  void* Address;
};

bool RoundGuestLength(std::uint64_t Length, std::uint64_t& RoundedLength) noexcept {
  if (Length == 0 || Length > std::numeric_limits<std::uint64_t>::max() - GuestPageMask) {
    return false;
  }
  RoundedLength = (Length + GuestPageMask) & ~GuestPageMask;
  return RoundedLength != 0;
}

bool RangeEnd(std::uint64_t Base, std::uint64_t Length, std::uint64_t& End) noexcept {
  if (Length > std::numeric_limits<std::uint64_t>::max() - Base) {
    return false;
  }
  End = Base + Length;
  return true;
}

struct GuestRange {
  std::uint64_t Begin;
  std::uint64_t End;
};

int FindGuestAddress(const SyscallHandler* Handler,
                     const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Mappings,
                     std::uint64_t Length, std::uint64_t AddressLimit, std::uint64_t AddressFloor,
                     std::uint64_t& GuestAddress) noexcept {
  if (Length == 0 || AddressLimit <= AddressFloor || Length > AddressLimit - AddressFloor) {
    return -ENOMEM;
  }

  try {
    std::vector<GuestRange> Occupied;
    Occupied.reserve(Handler->VMATracking.VMAs.size() + Mappings.size());
    for (const auto& [Base, VMA] : Handler->VMATracking.VMAs) {
      std::uint64_t End {};
      if (!RangeEnd(Base, VMA.Length, End)) {
        return -EFAULT;
      }
      const std::uint64_t BeginInRange = std::max(Base, AddressFloor);
      const std::uint64_t EndInRange = std::min(End, AddressLimit);
      if (BeginInRange < EndInRange) {
        Occupied.push_back({BeginInRange, EndInRange});
      }
    }
    for (const auto& Mapping : Mappings) {
      std::uint64_t End {};
      if (!RangeEnd(Mapping.Base, Mapping.Length, End)) {
        return -EFAULT;
      }
      const std::uint64_t BeginInRange = std::max(Mapping.Base, AddressFloor);
      const std::uint64_t EndInRange = std::min(End, AddressLimit);
      if (BeginInRange < EndInRange) {
        Occupied.push_back({BeginInRange, EndInRange});
      }
    }

    std::sort(Occupied.begin(), Occupied.end(), [](const GuestRange& Left, const GuestRange& Right) {
      return Left.Begin < Right.Begin || (Left.Begin == Right.Begin && Left.End < Right.End);
    });

    std::uint64_t Candidate = (AddressLimit - Length) & ~GuestPageMask;
    for (auto It = Occupied.rbegin(); It != Occupied.rend(); ++It) {
      std::uint64_t CandidateEnd {};
      if (!RangeEnd(Candidate, Length, CandidateEnd)) {
        return -ENOMEM;
      }
      if (It->Begin >= CandidateEnd || It->End <= Candidate) {
        continue;
      }
      if (It->Begin < AddressFloor + Length) {
        return -ENOMEM;
      }
      Candidate = std::max(AddressFloor, (It->Begin - Length) & ~GuestPageMask);
    }

    if (Candidate < AddressFloor || Candidate >= AddressLimit || Length > AddressLimit - Candidate) {
      return -ENOMEM;
    }
    GuestAddress = Candidate;
    return 0;
  } catch (const std::bad_alloc&) {
    return -ENOMEM;
  } catch (const std::length_error&) {
    return -ENOMEM;
  }
}

std::uint64_t QuerySegmentLength(std::int32_t ShmID, std::uint64_t& Length) noexcept {
  struct shmid64_ds Information {};
  errno = 0;
  const long Result = FEXWasm::HostSyscall(SYS_shmctl, ShmID, IPC_STAT, static_cast<long>(reinterpret_cast<std::uintptr_t>(&Information)));
  if (Result == -1) {
    return HostErrorResult();
  }
  Length = static_cast<std::uint64_t>(Information.shm_segsz);
  return 0;
}

bool SameOwner(const std::shared_ptr<void>& Left, const std::shared_ptr<void>& Right) noexcept {
  return Left && Right && !Left.owner_before(Right) && !Right.owner_before(Left);
}

bool FindDetachVMA(const VMATracking::VMATracking& Tracking, std::uint64_t GuestAddress,
                   VMATracking::VMATracking::VMACIterator& Found) noexcept {
  auto Entry = Tracking.VMAs.lower_bound(GuestAddress);
  for (; Entry != Tracking.VMAs.end(); ++Entry) {
    if (Entry->second.Base < GuestAddress) {
      return false;
    }
    if (Entry->second.Base - GuestAddress == Entry->second.Offset && Entry->second.Resource &&
        Entry->second.Resource->Iterator->first.dev == VMATracking::SpecialDev::SHM) {
      Found = Entry;
      return true;
    }
  }
  return false;
}

bool Overlaps(const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Mappings,
              std::uint64_t Base, std::uint64_t Length) noexcept {
  std::uint64_t End {};
  if (!RangeEnd(Base, Length, End)) {
    return true;
  }
  return std::any_of(Mappings.begin(), Mappings.end(), [Base, End](const auto& Mapping) {
    std::uint64_t MappingEnd {};
    if (!RangeEnd(Mapping.Base, Mapping.Length, MappingEnd)) {
      return true;
    }
    return Base < MappingEnd && Mapping.Base < End;
  });
}

bool OverlapsVMA(const VMATracking::VMATracking& Tracking, std::uint64_t Base, std::uint64_t Length) noexcept {
  std::uint64_t End {};
  if (!RangeEnd(Base, Length, End)) {
    return true;
  }
  for (const auto& [VmaBase, VMA] : Tracking.VMAs) {
    std::uint64_t VMAEnd {};
    if (!RangeEnd(VmaBase, VMA.Length, VMAEnd)) {
      return true;
    }
    if (Base < VMAEnd && VmaBase < End) {
      return true;
    }
  }
  return false;
}
} // namespace

std::uint64_t WasmAttachGuestSharedMemory(FEXCore::Context::Context* Context, SyscallHandler* Handler,
                                         FEXCore::Core::InternalThreadState* Thread, std::int32_t ShmID,
                                         std::uint64_t GuestAddress, std::int32_t Flags,
                                         std::uint64_t GuestAddressLimit) {
  if (Context == nullptr || Handler == nullptr) {
    return ErrorResult(EINVAL);
  }
  if (ShmID < 0) {
    return ErrorResult(EINVAL);
  }

  const std::uint64_t AddressLimit = GuestAddressLimit == 0 ? SyscallHandler::TASK_MAX_64BIT : GuestAddressLimit;
  const std::uint64_t AddressFloor = GuestAddressLimit == 0 ? 0 : 0x1'0000;
  if (AddressLimit <= AddressFloor) {
    return ErrorResult(EINVAL);
  }

  const bool HasGuestAddress = GuestAddress != 0;
  const bool Remap = (Flags & SHM_REMAP) != 0;

  // This matches do_shmat's guest-address validation, using x86-64's 4 KiB
  // SHMLBA. The actual host shmat below always receives nullptr.
  if (HasGuestAddress) {
    if ((GuestAddress & GuestPageMask) != 0) {
      if ((Flags & SHM_RND) == 0) {
        return ErrorResult(EINVAL);
      }
      GuestAddress &= ~GuestPageMask;
      if (GuestAddress == 0 && Remap) {
        return ErrorResult(EINVAL);
      }
    }
    if (GuestAddress < AddressFloor || GuestAddress >= AddressLimit) {
      return ErrorResult(ENOMEM);
    }
  } else if (Remap) {
    return ErrorResult(EINVAL);
  }

  std::uint64_t SegmentSize {};
  void* HostAddress {};
  std::shared_ptr<HostAttachment> HostOwner;
  std::uint64_t RoundedLength {};
  std::uint64_t GuestBase {};
  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
  // Pin old non-identity owners across snapshot publication. The snapshot
  // retirement may otherwise run a host shmdt deleter while the VMA mutex is
  // still held during SHM_REMAP.
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> ExistingMappings;
  bool PendingResourceDeletion {};
  auto* ContextImpl = static_cast<FEXCore::Context::ContextImpl*>(Context);
  auto& AddressSpace = ContextImpl->GetWasmAddressSpace();

  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);
    const int CaptureResult = AddressSpace.CaptureMappings(ExistingMappings);
    if (CaptureResult != 0) {
      return ErrorResult(-CaptureResult);
    }

    // Keep host and guest placement independent. Only strip flags that are
    // meaningful for the guest address, while leaving unknown bits for the
    // real host kernel to accept or reject.
    const int HostFlags = Flags & ~(SHM_RND | SHM_REMAP);
    errno = 0;
    HostAddress = ::shmat(ShmID, nullptr, HostFlags);
    if (HostAddress == reinterpret_cast<void*>(-1)) {
      return HostErrorResult();
    }

    try {
      HostOwner = std::make_shared<HostAttachment>(HostAddress);
    } catch (const std::bad_alloc&) {
      // No owner was created, so release the host attachment directly.
      const int SavedErrno = errno;
      (void)::shmdt(HostAddress);
      errno = SavedErrno;
      return ErrorResult(ENOMEM);
    }

    const std::uint64_t StatResult = QuerySegmentLength(ShmID, SegmentSize);
    if (IsError(StatResult)) {
      return StatResult;
    }
    if (!RoundGuestLength(SegmentSize, RoundedLength)) {
      return ErrorResult(EINVAL);
    }
    if (RoundedLength > AddressLimit - AddressFloor) {
      return ErrorResult(ENOMEM);
    }

    if (HasGuestAddress) {
      GuestBase = GuestAddress;
    } else {
      const int AllocationResult = FindGuestAddress(Handler, ExistingMappings, RoundedLength, AddressLimit,
                                                    AddressFloor, GuestBase);
      if (AllocationResult != 0) {
        return ErrorResult(-AllocationResult);
      }
    }
    if (GuestBase < AddressFloor || GuestBase >= AddressLimit || RoundedLength > AddressLimit - GuestBase) {
      return ErrorResult(ENOMEM);
    }
    if (!Remap && (Overlaps(ExistingMappings, GuestBase, RoundedLength) ||
                   OverlapsVMA(Handler->VMATracking, GuestBase, RoundedLength))) {
      return ErrorResult(EINVAL);
    }

    std::uint32_t Protection = FEXCore::CPU::WasmGuestAddressSpace::Read;
    if ((Flags & SHM_RDONLY) == 0) {
      Protection |= FEXCore::CPU::WasmGuestAddressSpace::Write;
    }
    if ((Flags & SHM_EXEC) != 0) {
      Protection |= FEXCore::CPU::WasmGuestAddressSpace::Execute;
    }
    const bool Replace = Remap;
    const std::uint32_t MaximumProtection = Protection;
    const std::shared_ptr<void> BackingOwner {HostOwner};
    const std::uint64_t HostBase = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(HostAddress));
    const int PrepareResult = AddressSpace.PrepareMapBacking(GuestBase, HostBase, RoundedLength, Protection, Replace, Prepared,
                                                            BackingOwner, MaximumProtection, true);
    if (PrepareResult != 0) {
      // Linux reports an occupied fixed address without SHM_REMAP as EINVAL.
      if (PrepareResult == -EEXIST && !Replace) {
        return ErrorResult(EINVAL);
      }
      return ErrorResult(PrepareResult < 0 ? -PrepareResult : EIO);
    }

    Handler->TrackShmat(Thread, ShmID, GuestBase, Flags, RoundedLength);
    PendingResourceDeletion = Handler->VMATracking.HasPendingResourceDeletions();
    const int PublishResult = AddressSpace.PublishMappings(std::move(Prepared));
    if (PublishResult != 0) {
      ERROR_AND_DIE_FMT("Wasm shared-memory attach lost its prepared address-space owner");
    }
  }

  Handler->InvalidateCodeRangeIfNecessary(Thread, GuestBase, RoundedLength, PendingResourceDeletion);
  return GuestBase;
}

std::uint64_t WasmDetachGuestSharedMemory(FEXCore::Context::Context* Context, SyscallHandler* Handler,
                                         FEXCore::Core::InternalThreadState* Thread, std::uint64_t GuestAddress) {
  if (Context == nullptr || Handler == nullptr || GuestAddress == 0 || (GuestAddress & GuestPageMask) != 0) {
    return ErrorResult(EINVAL);
  }

  auto* ContextImpl = static_cast<FEXCore::Context::ContextImpl*>(Context);
  auto& AddressSpace = ContextImpl->GetWasmAddressSpace();
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> CurrentMappings;
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> RemainingMappings;
  std::shared_ptr<void> AttachmentOwner;
  std::uint64_t Length {};
  bool PendingResourceDeletion {};
  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;

  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Handler->VMATracking.Mutex, Thread);
    VMATracking::VMATracking::VMACIterator VMAIt;
    if (!FindDetachVMA(Handler->VMATracking, GuestAddress, VMAIt)) {
      return ErrorResult(EINVAL);
    }

    const int CaptureResult = AddressSpace.CaptureMappings(CurrentMappings);
    if (CaptureResult != 0) {
      return ErrorResult(-CaptureResult);
    }

    const std::uint64_t VMAAddress = VMAIt->second.Base;
    auto MappingIt = std::find_if(CurrentMappings.begin(), CurrentMappings.end(), [VMAAddress](const auto& Mapping) {
      return Mapping.Base <= VMAAddress && VMAAddress - Mapping.Base < Mapping.Length;
    });
    if (MappingIt == CurrentMappings.end() || !MappingIt->BackingOwner) {
      return ErrorResult(EINVAL);
    }
    AttachmentOwner = MappingIt->BackingOwner;

    try {
      RemainingMappings.reserve(CurrentMappings.size());
      for (const auto& Mapping : CurrentMappings) {
        if (!SameOwner(Mapping.BackingOwner, AttachmentOwner)) {
          RemainingMappings.push_back(Mapping);
        }
      }
    } catch (const std::bad_alloc&) {
      return ErrorResult(ENOMEM);
    } catch (const std::length_error&) {
      return ErrorResult(ENOMEM);
    }

    const int PrepareResult = AddressSpace.PrepareMappings(RemainingMappings, Prepared);
    if (PrepareResult != 0) {
      return ErrorResult(-PrepareResult);
    }

    Length = Handler->TrackShmdt(Thread, GuestAddress);
    if (Length == 0) {
      return ErrorResult(EINVAL);
    }
    PendingResourceDeletion = Handler->VMATracking.HasPendingResourceDeletions();
    const int PublishResult = AddressSpace.PublishMappings(std::move(Prepared));
    if (PublishResult != 0) {
      ERROR_AND_DIE_FMT("Wasm shared-memory detach lost its prepared address-space owner");
    }
  }

  Handler->InvalidateCodeRangeIfNecessary(Thread, GuestAddress, Length, PendingResourceDeletion);
  // CurrentMappings and AttachmentOwner keep host backing alive until after
  // tracking publication and code invalidation. Their destruction then invokes
  // the attachment's custom shmdt deleter when no readers retain old snapshots.
  return 0;
}
} // namespace FEX::HLE
