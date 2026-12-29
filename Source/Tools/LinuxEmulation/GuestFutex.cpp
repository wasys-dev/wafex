// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestFutex.h"

#include "Interface/Core/Runtime/GuestBacking.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "wafex/GuestFutexValidation.h"
#include "Tools/LinuxEmulation/GuestMappingSync.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/SignalScopeGuards.h>
#include <FEXHeaderUtils/Syscalls.h>

#include <atomic>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <linux/futex.h>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace {
struct alignas(8) KernelTimespec64 {
  int64_t Seconds;
  int64_t Nanoseconds;
};

struct KernelTimespec32 {
  int32_t Seconds;
  int32_t Nanoseconds;
};

enum class FutexTimeoutLayout : uint8_t {
  Time32,
  Time64,
};

struct WaitGroup {
  alignas(4) uint32_t HostWord {};
  // Accessed while FutexQueueMutex is held. UINT32_MAX means no entry has
  // selected this group yet.
  uint32_t SelectedIndex {std::numeric_limits<uint32_t>::max()};
};

enum class FutexKeyKind : uint8_t {
  PrivateAddress,
  SharedPrivateAddress,
  SharedAnonymousBacking,
  SharedFile,
};

struct FutexKey {
  FutexKeyKind Kind {FutexKeyKind::PrivateAddress};
  // Needed for private guest-address keys. Shared keys use their backing or
  // stable file identity so mappings of the same object can alias.
  uint64_t AddressSpaceIdentity {};
  uint64_t GuestAddress {};
  uint64_t Device {};
  uint64_t Inode {};
  uint64_t FileOffset {};
  uint64_t BackingAddress {};
  // Keep the backing alive for the lifetime of a queued shared waiter. File
  // keys compare the stable file identity and offset; anonymous keys compare
  // the backing address, whose allocation cannot be reused while retained.
  std::shared_ptr<const FEXCore::CPU::WasmGuestFileSource> FileSourceOwner {};
  std::shared_ptr<void> BackingOwner {};
};

struct Waiter {
  WaitGroup* Group {};
  uint32_t WaitIndex {};
  uint32_t Bitset {};
  uint64_t GuestAddress {};
  uint32_t ExpectedValue {};
  bool SharedMode {};
  FutexKey Key {};
  Waiter* Next {};
};

struct PIFutexAddressRecord {
  uint64_t AddressSpaceIdentity {};
  uint64_t GuestAddress {};
  uint64_t HostWordAddress {};
  std::weak_ptr<void> BackingOwner {};
  uint32_t ActiveHostCalls {};
  uint32_t ActiveRequeueSources {};
  uint32_t ActiveRequeueTargets {};
  uint32_t ActiveRequeueOperations {};
  bool Established {};
  PIFutexAddressRecord* Next {};
};

struct PIRequeueWaitRegistration {
  uint64_t AddressSpaceIdentity {};
  uint64_t SourceGuestAddress {};
  uint64_t TargetGuestAddress {};
  uint64_t SourceHostWordAddress {};
  uint64_t TargetHostWordAddress {};
  std::weak_ptr<void> SourceBackingOwner {};
  std::weak_ptr<void> TargetBackingOwner {};
  PIFutexAddressRecord* SourceRecord {};
  PIFutexAddressRecord* TargetRecord {};
  PIRequeueWaitRegistration* Next {};
};

struct FutexWaitvEntry {
  uint64_t Value;
  uint64_t GuestAddress;
  uint32_t Flags;
  uint32_t Reserved;
};

constexpr uint32_t Futex2SizeMask = 0x03;
constexpr uint32_t Futex2Numa = 0x04;
constexpr uint32_t Futex2Mpol = 0x08;
constexpr uint32_t Futex2Private = FUTEX_PRIVATE_FLAG;
constexpr uint32_t Futex2ValidMask = Futex2SizeMask | Futex2Numa | Futex2Mpol | Futex2Private;
constexpr uint32_t Futex2Size32 = 0x02;
constexpr uint32_t Futex2UnsupportedModes = Futex2Numa | Futex2Mpol;

struct Futex2FlagInfo {
  bool SharedMode {};
  bool UnsupportedMode {};
};

static_assert(sizeof(void*) == sizeof(uint64_t));
static_assert(sizeof(long) == sizeof(uint64_t));
static_assert(sizeof(std::size_t) == sizeof(uint64_t));
static_assert(sizeof(KernelTimespec64) == 16);
static_assert(alignof(KernelTimespec64) == 8);
static_assert(sizeof(KernelTimespec32) == 8);
static_assert(offsetof(KernelTimespec32, Seconds) == 0);
static_assert(offsetof(KernelTimespec32, Nanoseconds) == 4);
static_assert(sizeof(FutexWaitvEntry) == 24);
static_assert(offsetof(FutexWaitvEntry, Value) == 0);
static_assert(offsetof(FutexWaitvEntry, GuestAddress) == 8);
static_assert(offsetof(FutexWaitvEntry, Flags) == 16);
static_assert(offsetof(FutexWaitvEntry, Reserved) == 20);
static_assert(sizeof(uint32_t) == 4);
static_assert(alignof(Waiter) >= alignof(uint32_t));
static_assert(std::atomic_ref<uint32_t>::is_always_lock_free);
static_assert(std::endian::native == std::endian::little);

int ValidateFutex2FlagsAndValue(uint32_t Flags, uint64_t Value, Futex2FlagInfo& Info) noexcept {
  if ((Flags & ~Futex2ValidMask) != 0 || (Flags & Futex2SizeMask) != Futex2Size32 || Value > std::numeric_limits<uint32_t>::max()) {
    return EINVAL;
  }
  Info.SharedMode = (Flags & Futex2Private) == 0;
  Info.UnsupportedMode = (Flags & Futex2UnsupportedModes) != 0;
  return 0;
}

std::mutex FutexQueueMutex;
Waiter* FutexWaiters {};
PIFutexAddressRecord* PIFutexAddresses {};
PIRequeueWaitRegistration* PIRequeueWaiters {};
std::atomic<uint32_t> ActiveFutexWaiters {0};
std::atomic<uint32_t> ActivePIFutexRecords {0};

bool SameBackingOwner(const std::weak_ptr<void>& WeakOwner, const std::shared_ptr<void>& Owner) noexcept {
  const std::shared_ptr<void> Existing = WeakOwner.lock();
  return Existing && !Existing.owner_before(Owner) && !Owner.owner_before(Existing);
}

void RemovePIFutexAddressLocked(PIFutexAddressRecord* Record) noexcept {
  PIFutexAddressRecord** Link = &PIFutexAddresses;
  while (*Link != nullptr) {
    if (*Link == Record) {
      *Link = Record->Next;
      ActivePIFutexRecords.fetch_sub(1, std::memory_order_release);
      delete Record;
      return;
    }
    Link = &(*Link)->Next;
  }
}

void PruneExpiredPIFutexAddressesLocked() noexcept {
  PIFutexAddressRecord** Link = &PIFutexAddresses;
  while (*Link != nullptr) {
    PIFutexAddressRecord* Record = *Link;
    if (Record->ActiveHostCalls == 0 && Record->BackingOwner.expired()) {
      *Link = Record->Next;
      ActivePIFutexRecords.fetch_sub(1, std::memory_order_release);
      delete Record;
      continue;
    }
    Link = &Record->Next;
  }
}

PIFutexAddressRecord* FindPIFutexAddressLocked(uint64_t AddressSpaceIdentity, uint64_t GuestAddress,
                                               const std::shared_ptr<void>& BackingOwner,
                                               uint64_t HostWordAddress) noexcept {
  PruneExpiredPIFutexAddressesLocked();
  for (PIFutexAddressRecord* Record = PIFutexAddresses; Record != nullptr; Record = Record->Next) {
    if (Record->AddressSpaceIdentity == AddressSpaceIdentity && Record->GuestAddress == GuestAddress &&
        Record->HostWordAddress == HostWordAddress &&
        SameBackingOwner(Record->BackingOwner, BackingOwner)) {
      return Record;
    }
  }
  return nullptr;
}

bool HasNormalWaiterLocked(uint64_t AddressSpaceIdentity, uint64_t GuestAddress) noexcept {
  for (Waiter* Entry = FutexWaiters; Entry != nullptr; Entry = Entry->Next) {
    if (Entry->Key.Kind == FutexKeyKind::PrivateAddress && Entry->Key.AddressSpaceIdentity == AddressSpaceIdentity &&
        Entry->Key.GuestAddress == GuestAddress) {
      return true;
    }
  }
  return false;
}

int BeginPIFutexHostCallLocked(uint64_t AddressSpaceIdentity, uint64_t GuestAddress, const std::shared_ptr<void>& BackingOwner,
                               uint64_t HostWordAddress,
                               PIFutexAddressRecord*& Record) noexcept {
  PruneExpiredPIFutexAddressesLocked();
  Record = FindPIFutexAddressLocked(AddressSpaceIdentity, GuestAddress, BackingOwner, HostWordAddress);
  if (Record != nullptr) {
    if (Record->ActiveHostCalls == std::numeric_limits<uint32_t>::max()) {
      Record = nullptr;
      return EAGAIN;
    }
    ++Record->ActiveHostCalls;
    return 0;
  }

  Record = new (std::nothrow) PIFutexAddressRecord {};
  if (Record == nullptr) {
    return ENOMEM;
  }
  Record->AddressSpaceIdentity = AddressSpaceIdentity;
  Record->GuestAddress = GuestAddress;
  Record->HostWordAddress = HostWordAddress;
  Record->BackingOwner = BackingOwner;
  Record->ActiveHostCalls = 1;
  Record->Next = PIFutexAddresses;
  PIFutexAddresses = Record;
  ActivePIFutexRecords.fetch_add(1, std::memory_order_seq_cst);
  return 0;
}

void FinishPIFutexHostCallLocked(PIFutexAddressRecord* Record, uint32_t WordAfterCall, bool Establish) noexcept {
  if (Record == nullptr || Record->ActiveHostCalls == 0) {
    __builtin_trap();
  }
  --Record->ActiveHostCalls;
  if (Establish) {
    Record->Established = true;
  }

  if (Record->ActiveHostCalls == 0 && WordAfterCall == 0) {
    RemovePIFutexAddressLocked(Record);
    return;
  }
  if (Record->ActiveHostCalls == 0 && !Record->Established) {
    RemovePIFutexAddressLocked(Record);
  }
}

void EndPIFutexHostCallLocked(PIFutexAddressRecord* Record, uint32_t Operation, long Result, uint32_t WordAfterCall) noexcept {
  const uint32_t Command = Operation & static_cast<uint32_t>(FUTEX_CMD_MASK);
  const bool LockAcquired = (Command == FUTEX_LOCK_PI || Command == FUTEX_TRYLOCK_PI || Command == FUTEX_LOCK_PI2) && Result == 0;
  const bool UnlockHandedOff = Command == FUTEX_UNLOCK_PI && Result == 0 && WordAfterCall != 0;
  FinishPIFutexHostCallLocked(Record, WordAfterCall, LockAcquired || UnlockHandedOff);
}

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-static_cast<int64_t>(Error));
}

int ValidateNumericFutexAddress(uint64_t GuestAddress) noexcept {
  return FEX::HLE::ValidateGuestFutexAddress(GuestAddress, FEX::HLE::SyscallHandler::TASK_MAX_64BIT);
}

bool GetAddressSpaceIdentity(FEXCore::Core::CpuStateFrame* Frame, uint64_t& Identity) noexcept {
#if defined(ARCHITECTURE_wasm64)
  if (Frame->WasmAddressSpace == nullptr) {
    return false;
  }
  Identity = Frame->WasmAddressSpace->GetIdentity();
  return Identity != 0;
#else
  (void)Frame;
  (void)Identity;
  return false;
#endif
}

FutexKey MakeAddressFutexKey(uint64_t AddressSpaceIdentity, uint64_t GuestAddress, bool SharedMode) noexcept {
  FutexKey Key {};
  Key.Kind = SharedMode ? FutexKeyKind::SharedPrivateAddress : FutexKeyKind::PrivateAddress;
  Key.AddressSpaceIdentity = AddressSpaceIdentity;
  Key.GuestAddress = GuestAddress;
  return Key;
}

int ResolveFutexKeyLocked(FEXCore::Core::CpuStateFrame* Frame, uint64_t AddressSpaceIdentity, uint64_t GuestAddress, bool SharedMode,
                          const FEXCore::CPU::WasmGuestMemoryGuard& MemoryGuard, FutexKey& Key) noexcept {
  if (!SharedMode) {
    Key = MakeAddressFutexKey(AddressSpaceIdentity, GuestAddress, false);
    return 0;
  }

#if defined(ARCHITECTURE_wasm64)
  auto* AddressSpace = Frame->WasmAddressSpace;
  if (AddressSpace == nullptr) {
    return EOPNOTSUPP;
  }
  const auto Mapping = AddressSpace->CheckFutexMappingLocked(GuestAddress, MemoryGuard);
  if (Mapping.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None) {
    return EFAULT;
  }

  Key = {};
  Key.AddressSpaceIdentity = AddressSpaceIdentity;
  if (!Mapping.Shared) {
    // Preserve the existing non-private key namespace for private VMAs.
    Key.Kind = FutexKeyKind::SharedPrivateAddress;
    Key.GuestAddress = GuestAddress;
    return 0;
  }

  if (!Mapping.FileSource) {
    if (!Mapping.BackingOwner) {
      // Identity/special mappings without a retained backing have no stable
      // address identity for shared futex aliasing.
      return EOPNOTSUPP;
    }
    Key.Kind = FutexKeyKind::SharedAnonymousBacking;
    Key.BackingAddress = Mapping.BackingAddress;
    // Keep the backing alive while a waiter is queued. That prevents the host
    // address from being freed and reused for an unrelated mapping.
    Key.BackingOwner = Mapping.BackingOwner;
    return 0;
  }

  if (!Mapping.FileSource->IsRegularFile() || !Mapping.BackingOwner) {
    // Special files do not have a stable same-backing key in this
    // process-local futex implementation.
    return EOPNOTSUPP;
  }
  if (Mapping.FileOffset > std::numeric_limits<uint64_t>::max() - (sizeof(uint32_t) - 1)) {
    return EFAULT;
  }
  Key.Kind = FutexKeyKind::SharedFile;
  Key.Device = Mapping.FileSource->GetDevice();
  Key.Inode = Mapping.FileSource->GetInode();
  Key.FileOffset = Mapping.FileOffset;
  Key.FileSourceOwner = Mapping.FileSource;
  Key.BackingOwner = Mapping.BackingOwner;
  return 0;
#else
  (void)Frame;
  (void)AddressSpaceIdentity;
  (void)GuestAddress;
  (void)MemoryGuard;
  (void)Key;
  return EOPNOTSUPP;
#endif
}

bool SameFutexKey(const FutexKey& Left, const FutexKey& Right) noexcept {
  if (Left.Kind != Right.Kind) {
    return false;
  }
  switch (Left.Kind) {
  case FutexKeyKind::PrivateAddress:
  case FutexKeyKind::SharedPrivateAddress:
    return Left.AddressSpaceIdentity == Right.AddressSpaceIdentity && Left.GuestAddress == Right.GuestAddress;
  case FutexKeyKind::SharedAnonymousBacking: return Left.BackingAddress == Right.BackingAddress;
  case FutexKeyKind::SharedFile: return Left.Device == Right.Device && Left.Inode == Right.Inode && Left.FileOffset == Right.FileOffset;
  }
  return false;
}

#if defined(ARCHITECTURE_wasm64)
} // namespace
namespace FEX::HLE {
void WafexFlushDeferredHostSignalMask();
}
namespace {
#endif

void FlushDeferredHostSignalMask() {
#if defined(ARCHITECTURE_wasm64)
  FEX::HLE::WafexFlushDeferredHostSignalMask();
#endif
}

long CallHostFutexRaw(uint32_t* HostWord, uint32_t Operation, uint32_t Value, long Argument4, uint32_t* HostWord2,
                      uint32_t Value3) noexcept {
  const uint32_t Cmd = Operation & FUTEX_CMD_MASK;
  if (Cmd == FUTEX_WAIT || Cmd == FUTEX_WAIT_BITSET || Cmd == FUTEX_LOCK_PI || Cmd == FUTEX_WAIT_REQUEUE_PI
#ifdef FUTEX_LOCK_PI2
      || Cmd == FUTEX_LOCK_PI2
#endif
  ) {
    FlushDeferredHostSignalMask();
  }
  const long HostAddress = static_cast<long>(reinterpret_cast<uintptr_t>(HostWord));
  const long HostAddress2 = static_cast<long>(reinterpret_cast<uintptr_t>(HostWord2));
  errno = 0;
  const long Result = ::syscall(static_cast<long>(SYS_futex), HostAddress, static_cast<long>(Operation), static_cast<long>(Value),
                                Argument4, HostAddress2, static_cast<long>(Value3));
  if (Result == -1) {
    return -static_cast<long>(errno != 0 ? errno : EIO);
  }
  return Result;
}

long CallHostFutex(uint32_t* HostWord, uint32_t Operation, uint32_t Value, const KernelTimespec64* Timeout, uint32_t Value3) noexcept {
  const long TimeoutAddress = static_cast<long>(reinterpret_cast<uintptr_t>(Timeout));
  return CallHostFutexRaw(HostWord, Operation, Value, TimeoutAddress, nullptr, Value3);
}

void StoreHostWord(WaitGroup& Group, uint32_t Value) noexcept {
  std::atomic_ref<uint32_t>(Group.HostWord).store(Value, std::memory_order_release);
}

void WakeHostWaiterLocked(WaitGroup& Group) noexcept {
  // The state store also handles a guest wake that wins before host wait begins.
  StoreHostWord(Group, 1);
  long Result;
  do {
    Result = CallHostFutex(&Group.HostWord, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, nullptr, FUTEX_BITSET_MATCH_ANY);
  } while (Result == -EINTR);
  if (Result < 0) {
    __builtin_trap();
  }
}

void RemoveGroupWaitersLocked(WaitGroup* Group) noexcept {
  Waiter** Link = &FutexWaiters;
  while (*Link != nullptr) {
    Waiter* Entry = *Link;
    if (Entry->Group == Group) {
      *Link = Entry->Next;
      Entry->Next = nullptr;
      ActiveFutexWaiters.fetch_sub(1, std::memory_order_release);
      continue;
    }
    Link = &(*Link)->Next;
  }
}

void WakeGroupLocked(WaitGroup* Group, uint32_t SelectedIndex) noexcept {
  // A group can have several waitv entries linked at once, but represents one
  // sleeping thread. Select one entry and wake/remove the complete group.
  if (Group->SelectedIndex != std::numeric_limits<uint32_t>::max()) {
    RemoveGroupWaitersLocked(Group);
    return;
  }
  Group->SelectedIndex = SelectedIndex;
  WakeHostWaiterLocked(*Group);
  RemoveGroupWaitersLocked(Group);
}

uint32_t EffectiveWakeLimit(uint32_t Count) noexcept {
  const int32_t SignedCount = std::bit_cast<int32_t>(Count);
  // Linux's traditional futex wake path treats a non-positive signed count as
  // one after it has found a matching waiter; preserve that kernel behavior.
  return SignedCount > 0 ? static_cast<uint32_t>(SignedCount) : 1;
}

uint64_t WakeWaitersLocked(const FutexKey& Key, uint32_t Count, uint32_t Bitset) {
  const uint32_t WakeLimit = EffectiveWakeLimit(Count);
  uint32_t WokenCount {};
  Waiter** Link = &FutexWaiters;
  while (*Link != nullptr && WokenCount < WakeLimit) {
    Waiter* Entry = *Link;
    if (!SameFutexKey(Entry->Key, Key) || (Entry->Bitset & Bitset) == 0) {
      Link = &Entry->Next;
      continue;
    }

    WakeGroupLocked(Entry->Group, Entry->WaitIndex);
    // Removing every entry of a waitv group can invalidate Link when the
    // current link points into another entry in the same group. Restart from
    // the list head after the group has been detached.
    Link = &FutexWaiters;
    ++WokenCount;
  }
  return WokenCount;
}

template<typename GuardT>
int GetFutexWordPointerLocked(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, bool SharedMode,
                              const GuardT& MemoryGuard, uint32_t RequiredProtection, uint32_t*& HostAddress) noexcept {
#if defined(ARCHITECTURE_wasm64)
  auto* AddressSpace = Frame->WasmAddressSpace;
  if (AddressSpace == nullptr) {
    return EOPNOTSUPP;
  }

  if (!AddressSpace->PermissionsEnabledLocked(MemoryGuard)) {
    // Before a software address-space snapshot is installed, the guest uses
    // the identity mapping. Keep this legacy path bounds checked and avoid
    // passing it through the mapping tree (which intentionally has no VMA).
    if (SharedMode) {
      return EFAULT;
    }
    auto* IdentityAddress = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(GuestAddress));
    if (WafexValidateUserRange(IdentityAddress, sizeof(uint32_t)) != 0) {
      return EFAULT;
    }
    HostAddress = IdentityAddress;
    return 0;
  }

  const auto Translation = AddressSpace->TranslateLocked(GuestAddress, sizeof(uint32_t), RequiredProtection, MemoryGuard);
  if (Translation.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None || Translation.Length < sizeof(uint32_t) ||
      Translation.HostAddress > UINTPTR_MAX) {
    return EFAULT;
  }
  const auto* HostBytes = reinterpret_cast<const void*>(static_cast<uintptr_t>(Translation.HostAddress));
  if (WafexValidateUserRange(HostBytes, sizeof(uint32_t)) != 0) {
    return EFAULT;
  }
  HostAddress = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(Translation.HostAddress));
  return 0;
#else
  (void)Frame;
  (void)GuestAddress;
  (void)SharedMode;
  (void)MemoryGuard;
  (void)HostAddress;
  return EOPNOTSUPP;
#endif
}

template<typename GuardT>
int ReadFutexWordLocked(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, bool SharedMode, uint32_t& Value,
                        const GuardT& MemoryGuard) noexcept {
  uint32_t* HostAddress {};
  const int Error =
    GetFutexWordPointerLocked(Frame, GuestAddress, SharedMode, MemoryGuard, FEXCore::CPU::WasmGuestAddressSpace::Read, HostAddress);
  if (Error != 0) {
    return Error;
  }
  std::memcpy(&Value, HostAddress, sizeof(Value));
  return 0;
}

struct PIFutexWord {
  uint32_t* HostAddress {};
  std::shared_ptr<void> BackingOwner {};
};

int ResolvePrivatePIFutexWordLocked(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress,
                                    uint32_t RequiredProtection, const FEXCore::CPU::WasmGuestMemoryGuard& MemoryGuard,
                                    PIFutexWord& Word) noexcept {
#if defined(ARCHITECTURE_wasm64)
  auto* AddressSpace = Frame->WasmAddressSpace;
  if (AddressSpace == nullptr || !AddressSpace->PermissionsEnabledLocked(MemoryGuard)) {
    return EOPNOTSUPP;
  }

  uint32_t* HostAddress {};
  const int PointerError = GetFutexWordPointerLocked(Frame, GuestAddress, false, MemoryGuard,
                                                      RequiredProtection, HostAddress);
  if (PointerError != 0) {
    return PointerError;
  }

  const auto Mapping = AddressSpace->CheckFutexMappingLocked(GuestAddress, MemoryGuard);
  if (Mapping.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None) {
    return EFAULT;
  }
  if (Mapping.Shared || Mapping.FileSource || !Mapping.BackingOwner) {
    // The first PI bridge only supports ordinary private anonymous mappings.
    return EOPNOTSUPP;
  }
  const uint64_t HostAddressValue = reinterpret_cast<uintptr_t>(HostAddress);
  if ((HostAddressValue & (alignof(uint32_t) - 1)) != 0) {
    return EINVAL;
  }
  if (Mapping.BackingAddress != HostAddressValue) {
    // Keep the metadata identity used for PI registration tied to the exact
    // word address passed to the host kernel.
    return EOPNOTSUPP;
  }
  if (AddressSpace->HasOtherFutexAliasLocked(GuestAddress, HostAddressValue, sizeof(uint32_t), MemoryGuard)) {
    return EOPNOTSUPP;
  }

  Word.HostAddress = HostAddress;
  Word.BackingOwner = Mapping.BackingOwner;
  return 0;
#else
  (void)Frame;
  (void)GuestAddress;
  (void)RequiredProtection;
  (void)MemoryGuard;
  (void)Word;
  return EOPNOTSUPP;
#endif
}

bool CanRegisterRequeueSource(const PIFutexAddressRecord* Record) noexcept {
  return Record == nullptr || (!Record->Established && Record->ActiveRequeueTargets == 0 &&
                               Record->ActiveHostCalls == Record->ActiveRequeueSources + Record->ActiveRequeueOperations &&
                               Record->ActiveRequeueSources != std::numeric_limits<uint32_t>::max());
}

bool CanRegisterRequeueTarget(const PIFutexAddressRecord* Record) noexcept {
  return Record == nullptr || (Record->ActiveRequeueSources == 0 &&
                               Record->ActiveRequeueTargets != std::numeric_limits<uint32_t>::max());
}

int BeginPIRequeueWaitLocked(uint64_t AddressSpaceIdentity, uint64_t SourceGuestAddress, const PIFutexWord& SourceWord,
                             uint64_t TargetGuestAddress, const PIFutexWord& TargetWord,
                             PIRequeueWaitRegistration*& Registration) noexcept {
  Registration = nullptr;
  if (HasNormalWaiterLocked(AddressSpaceIdentity, SourceGuestAddress) ||
      HasNormalWaiterLocked(AddressSpaceIdentity, TargetGuestAddress)) {
    return EINVAL;
  }

  PIFutexAddressRecord* ExistingSource =
    FindPIFutexAddressLocked(AddressSpaceIdentity, SourceGuestAddress, SourceWord.BackingOwner,
                             reinterpret_cast<uintptr_t>(SourceWord.HostAddress));
  PIFutexAddressRecord* ExistingTarget =
    FindPIFutexAddressLocked(AddressSpaceIdentity, TargetGuestAddress, TargetWord.BackingOwner,
                             reinterpret_cast<uintptr_t>(TargetWord.HostAddress));
  if (!CanRegisterRequeueSource(ExistingSource) || !CanRegisterRequeueTarget(ExistingTarget)) {
    return EOPNOTSUPP;
  }

  auto* NewRegistration = new (std::nothrow) PIRequeueWaitRegistration {};
  if (NewRegistration == nullptr) {
    return ENOMEM;
  }

  PIFutexAddressRecord* SourceRecord {};
  int Error = BeginPIFutexHostCallLocked(AddressSpaceIdentity, SourceGuestAddress, SourceWord.BackingOwner,
                                         reinterpret_cast<uintptr_t>(SourceWord.HostAddress), SourceRecord);
  if (Error != 0) {
    delete NewRegistration;
    return Error;
  }

  PIFutexAddressRecord* TargetRecord {};
  Error = BeginPIFutexHostCallLocked(AddressSpaceIdentity, TargetGuestAddress, TargetWord.BackingOwner,
                                     reinterpret_cast<uintptr_t>(TargetWord.HostAddress), TargetRecord);
  if (Error != 0) {
    const uint32_t SourceValue = __atomic_load_n(SourceWord.HostAddress, __ATOMIC_ACQUIRE);
    FinishPIFutexHostCallLocked(SourceRecord, SourceValue, false);
    delete NewRegistration;
    return Error;
  }

  if (SourceRecord->ActiveRequeueSources == std::numeric_limits<uint32_t>::max() ||
      TargetRecord->ActiveRequeueTargets == std::numeric_limits<uint32_t>::max()) {
    const uint32_t SourceValue = __atomic_load_n(SourceWord.HostAddress, __ATOMIC_ACQUIRE);
    const uint32_t TargetValue = __atomic_load_n(TargetWord.HostAddress, __ATOMIC_ACQUIRE);
    FinishPIFutexHostCallLocked(SourceRecord, SourceValue, false);
    FinishPIFutexHostCallLocked(TargetRecord, TargetValue, false);
    delete NewRegistration;
    return EAGAIN;
  }

  NewRegistration->AddressSpaceIdentity = AddressSpaceIdentity;
  NewRegistration->SourceGuestAddress = SourceGuestAddress;
  NewRegistration->TargetGuestAddress = TargetGuestAddress;
  NewRegistration->SourceHostWordAddress = reinterpret_cast<uintptr_t>(SourceWord.HostAddress);
  NewRegistration->TargetHostWordAddress = reinterpret_cast<uintptr_t>(TargetWord.HostAddress);
  NewRegistration->SourceBackingOwner = SourceWord.BackingOwner;
  NewRegistration->TargetBackingOwner = TargetWord.BackingOwner;
  NewRegistration->SourceRecord = SourceRecord;
  NewRegistration->TargetRecord = TargetRecord;
  ++SourceRecord->ActiveRequeueSources;
  ++TargetRecord->ActiveRequeueTargets;
  NewRegistration->Next = PIRequeueWaiters;
  PIRequeueWaiters = NewRegistration;
  Registration = NewRegistration;
  return 0;
}

void RemovePIRequeueWaitRegistrationLocked(PIRequeueWaitRegistration* Registration) noexcept {
  PIRequeueWaitRegistration** Link = &PIRequeueWaiters;
  while (*Link != nullptr) {
    if (*Link == Registration) {
      *Link = Registration->Next;
      return;
    }
    Link = &(*Link)->Next;
  }
  __builtin_trap();
}

void EndPIRequeueWaitLocked(PIRequeueWaitRegistration* Registration, long Result, uint32_t SourceWordAfter,
                            uint32_t TargetWordAfter) noexcept {
  if (Registration == nullptr || Registration->SourceRecord == nullptr || Registration->TargetRecord == nullptr ||
      Registration->SourceRecord->ActiveRequeueSources == 0 || Registration->TargetRecord->ActiveRequeueTargets == 0) {
    __builtin_trap();
  }
  PIFutexAddressRecord* SourceRecord = Registration->SourceRecord;
  PIFutexAddressRecord* TargetRecord = Registration->TargetRecord;
  RemovePIRequeueWaitRegistrationLocked(Registration);
  --SourceRecord->ActiveRequeueSources;
  --TargetRecord->ActiveRequeueTargets;

  // The source registration only tracks the host wait queue. It never means
  // that this thread owns an rtmutex at the source address.
  FinishPIFutexHostCallLocked(SourceRecord, SourceWordAfter, false);
  const bool AcquiredTarget = Result == 0 && TargetWordAfter != 0;
  FinishPIFutexHostCallLocked(TargetRecord, TargetWordAfter, AcquiredTarget);
  delete Registration;
}

bool PIRequeueMappingsStillMatchLocked(uint64_t AddressSpaceIdentity, uint64_t SourceGuestAddress,
                                       const PIFutexWord& SourceWord, uint64_t TargetGuestAddress,
                                       const PIFutexWord& TargetWord) noexcept {
  const uint64_t SourceHostWordAddress = reinterpret_cast<uintptr_t>(SourceWord.HostAddress);
  const uint64_t TargetHostWordAddress = reinterpret_cast<uintptr_t>(TargetWord.HostAddress);
  for (PIRequeueWaitRegistration* Entry = PIRequeueWaiters; Entry != nullptr; Entry = Entry->Next) {
    if (Entry->AddressSpaceIdentity != AddressSpaceIdentity || Entry->SourceGuestAddress != SourceGuestAddress) {
      continue;
    }

    // The host's private futex key is based on the translated word address.
    // Reusing the same guest VA for a different backing cannot reach the old
    // host wait queue, so do not issue a requeue against the replacement.
    if (Entry->SourceHostWordAddress != SourceHostWordAddress ||
        !SameBackingOwner(Entry->SourceBackingOwner, SourceWord.BackingOwner)) {
      return false;
    }
    if (Entry->TargetGuestAddress == TargetGuestAddress &&
        (Entry->TargetHostWordAddress != TargetHostWordAddress ||
         !SameBackingOwner(Entry->TargetBackingOwner, TargetWord.BackingOwner))) {
      return false;
    }
  }
  return true;
}

bool CanRunPIRequeueOperation(const PIFutexAddressRecord* SourceRecord,
                              const PIFutexAddressRecord* TargetRecord) noexcept {
  return (SourceRecord == nullptr || SourceRecord->ActiveRequeueTargets == 0) &&
         (TargetRecord == nullptr || TargetRecord->ActiveRequeueSources == 0);
}

int CheckPIRegistrationForWaitLocked(FEXCore::Core::CpuStateFrame* Frame, uint64_t AddressSpaceIdentity, uint64_t GuestAddress,
                                     uint32_t GuestValue, const FEXCore::CPU::WasmGuestMemoryGuard& MemoryGuard) noexcept {
  if (PIFutexAddresses == nullptr) {
    return 0;
  }
#if defined(ARCHITECTURE_wasm64)
  auto* AddressSpace = Frame->WasmAddressSpace;
  if (AddressSpace == nullptr || !AddressSpace->PermissionsEnabledLocked(MemoryGuard)) {
    return 0;
  }
  const auto Mapping = AddressSpace->CheckFutexMappingLocked(GuestAddress, MemoryGuard);
  if (Mapping.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None || Mapping.Shared || Mapping.FileSource ||
      !Mapping.BackingOwner) {
    return 0;
  }

  uint32_t* HostWord {};
  const int PointerError =
    GetFutexWordPointerLocked(Frame, GuestAddress, false, MemoryGuard, FEXCore::CPU::WasmGuestAddressSpace::Read, HostWord);
  if (PointerError != 0 || reinterpret_cast<uintptr_t>(HostWord) != Mapping.BackingAddress) {
    return 0;
  }

  PIFutexAddressRecord* Record =
    FindPIFutexAddressLocked(AddressSpaceIdentity, GuestAddress, Mapping.BackingOwner, Mapping.BackingAddress);
  if (Record == nullptr) {
    return 0;
  }
  if (Record->ActiveHostCalls == 0 && GuestValue == 0) {
    // Once an uncontended PI unlock has made the word zero, ordinary futex
    // operations may use the address again.
    RemovePIFutexAddressLocked(Record);
    return 0;
  }
  return EOPNOTSUPP;
#else
  (void)Frame;
  (void)AddressSpaceIdentity;
  (void)GuestAddress;
  (void)GuestValue;
  (void)MemoryGuard;
  return 0;
#endif
}

int CheckPIQueueOperationLocked(FEXCore::Core::CpuStateFrame* Frame, uint64_t AddressSpaceIdentity, uint64_t GuestAddress,
                                bool Mutation, const FEXCore::CPU::WasmGuestMemoryGuard& MemoryGuard) noexcept {
  if (PIFutexAddresses == nullptr) {
    return 0;
  }
#if defined(ARCHITECTURE_wasm64)
  auto* AddressSpace = Frame->WasmAddressSpace;
  if (AddressSpace == nullptr || !AddressSpace->PermissionsEnabledLocked(MemoryGuard)) {
    return 0;
  }
  const auto Mapping = AddressSpace->CheckFutexMappingLocked(GuestAddress, MemoryGuard);
  if (Mapping.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None || Mapping.Shared || Mapping.FileSource ||
      !Mapping.BackingOwner) {
    // Private wake/requeue operations retain their numeric-address behavior
    // when the current address cannot safely be translated.
    return 0;
  }

  uint32_t* HostWord {};
  const int PointerError =
    GetFutexWordPointerLocked(Frame, GuestAddress, false, MemoryGuard, FEXCore::CPU::WasmGuestAddressSpace::Read, HostWord);
  if (PointerError != 0) {
    return 0;
  }
  const uint64_t HostWordAddress = reinterpret_cast<uintptr_t>(HostWord);
  if (HostWordAddress != Mapping.BackingAddress) {
    return 0;
  }

  PIFutexAddressRecord* Record = FindPIFutexAddressLocked(AddressSpaceIdentity, GuestAddress,
                                                          Mapping.BackingOwner, HostWordAddress);
  if (Record == nullptr) {
    return 0;
  }
  if (Record->ActiveHostCalls != 0) {
    // A host PI waiter is in the kernel's PI queue, which the emulated
    // userspace queue cannot wake, requeue, or atomically modify.
    return EINVAL;
  }
  if (__atomic_load_n(HostWord, __ATOMIC_ACQUIRE) == 0) {
    // A PI mutex can be released entirely by a userspace fast path. Retire
    // that PI-only state once the exact mapped word is visibly unlocked.
    RemovePIFutexAddressLocked(Record);
    return 0;
  }
  return Mutation && Record->Established ? EOPNOTSUPP : 0;
#else
  (void)Frame;
  (void)AddressSpaceIdentity;
  (void)GuestAddress;
  (void)Mutation;
  (void)MemoryGuard;
  return 0;
#endif
}

uint64_t WakeGuestWaiters(FEXCore::Core::CpuStateFrame* Frame, uint64_t AddressSpaceIdentity, uint64_t GuestAddress, bool SharedMode,
                          uint32_t Count, uint32_t Bitset, bool StrictCount = false) {
  if (!SharedMode && ActiveFutexWaiters.load(std::memory_order_seq_cst) == 0 &&
      ActivePIFutexRecords.load(std::memory_order_seq_cst) == 0) {
    return 0;
  }
  auto QueueGuard = FEXCore::GuardSignalDeferringSectionWithFallback(FutexQueueMutex, Frame->Thread);
  FutexKey Key {};
  if (SharedMode) {
#if defined(ARCHITECTURE_wasm64)
    {
      FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
      const int KeyError = ResolveFutexKeyLocked(Frame, AddressSpaceIdentity, GuestAddress, SharedMode, MemoryGuard, Key);
      if (KeyError != 0) {
        return ErrorResult(KeyError);
      }
    }
#else
    return ErrorResult(EOPNOTSUPP);
#endif
  } else {
    Key = MakeAddressFutexKey(AddressSpaceIdentity, GuestAddress, false);
  }
  if (StrictCount && std::bit_cast<int32_t>(Count) == 0) {
    return 0;
  }
  int PIError {};
  if (PIFutexAddresses != nullptr) {
    FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
    PIError = CheckPIQueueOperationLocked(Frame, AddressSpaceIdentity, GuestAddress, false, MemoryGuard);
  }
  if (PIError != 0) {
    return ErrorResult(PIError);
  }
  return WakeWaitersLocked(Key, Count, Bitset);
}

int32_t SignExtendFutexOpArgument(uint32_t Value) noexcept {
  Value &= 0xFFF;
  return (Value & 0x800) != 0 ? static_cast<int32_t>(Value) - 0x1000 : static_cast<int32_t>(Value);
}

uint32_t ApplyFutexWakeOp(uint32_t Operation, uint32_t OldValue, uint32_t Operand) noexcept {
  switch (Operation) {
  case FUTEX_OP_SET: return Operand;
  case FUTEX_OP_ADD: return OldValue + Operand;
  case FUTEX_OP_OR: return OldValue | Operand;
  case FUTEX_OP_ANDN: return OldValue & ~Operand;
  case FUTEX_OP_XOR: return OldValue ^ Operand;
  default: return OldValue;
  }
}

bool CompareFutexWakeOp(uint32_t Comparison, int32_t OldValue, int32_t CompareValue) noexcept {
  switch (Comparison) {
  case FUTEX_OP_CMP_EQ: return OldValue == CompareValue;
  case FUTEX_OP_CMP_NE: return OldValue != CompareValue;
  case FUTEX_OP_CMP_LT: return OldValue < CompareValue;
  case FUTEX_OP_CMP_LE: return OldValue <= CompareValue;
  case FUTEX_OP_CMP_GT: return OldValue > CompareValue;
  case FUTEX_OP_CMP_GE: return OldValue >= CompareValue;
  default: return false;
  }
}

uint64_t RunWakeOp(FEXCore::Core::CpuStateFrame* Frame, uint64_t AddressSpaceIdentity, uint64_t GuestAddress1, uint64_t GuestAddress2,
                   uint32_t Operation, uint32_t WakeCount1Raw, uint64_t WakeCount2Raw, uint32_t EncodedOperation) {
  const int Address1Error = ValidateNumericFutexAddress(GuestAddress1);
  if (Address1Error != 0) {
    return ErrorResult(Address1Error);
  }
  const int Address2Error = ValidateNumericFutexAddress(GuestAddress2);
  if (Address2Error != 0) {
    return ErrorResult(Address2Error);
  }

  const bool SharedMode = (Operation & FUTEX_PRIVATE_FLAG) == 0;
  auto QueueGuard = FEXCore::GuardSignalDeferringSectionWithFallback(FutexQueueMutex, Frame->Thread);
  FutexKey Key1 {};
  FutexKey Key2 {};
  uint32_t OldValue {};
  uint32_t CompareCode {};
  int32_t CompareArgument {};
  {
    // Linux derives both futex keys before decoding the operation. Private
    // keys require only numeric access_ok validation; they do not require a
    // mapped VMA. Shared-mode keys are checked against the software map here.
    // The second word is translated only after an operation code is known to
    // be valid, matching x86 arch_futex_atomic_op_inuser's ENOSYS fast path.
    FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
    const int Address1KeyError = ResolveFutexKeyLocked(Frame, AddressSpaceIdentity, GuestAddress1, SharedMode, MemoryGuard, Key1);
    if (Address1KeyError != 0) {
      return ErrorResult(Address1KeyError);
    }
    const int Address2KeyError = ResolveFutexKeyLocked(Frame, AddressSpaceIdentity, GuestAddress2, SharedMode, MemoryGuard, Key2);
    if (Address2KeyError != 0) {
      return ErrorResult(Address2KeyError);
    }
    if (SharedMode) {
      auto* AddressSpace = Frame->WasmAddressSpace;
      if (AddressSpace == nullptr) {
        return ErrorResult(EOPNOTSUPP);
      }
      const auto Access = AddressSpace->CheckLocked(GuestAddress2, sizeof(uint32_t), FEXCore::CPU::WasmGuestAddressSpace::Write, MemoryGuard);
      if (Access.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None) {
        return ErrorResult(EFAULT);
      }
    }

    const uint32_t OpCode = (EncodedOperation >> 28) & 0x7;
    CompareCode = (EncodedOperation >> 24) & 0xF;
    const int32_t SignedOperand = SignExtendFutexOpArgument((EncodedOperation >> 12) & 0xFFF);
    CompareArgument = SignExtendFutexOpArgument(EncodedOperation & 0xFFF);
    if (OpCode > FUTEX_OP_XOR) {
      // The kernel returns ENOSYS for an unknown operation after both futex
      // keys have been acquired, without modifying uaddr2.
      return ErrorResult(ENOSYS);
    }

    uint32_t Operand = std::bit_cast<uint32_t>(SignedOperand);
    if ((EncodedOperation & (uint32_t {FUTEX_OP_OPARG_SHIFT} << 28)) != 0) {
      // Linux masks an out-of-range signed shift count with 31, then forms
      // 1u << count. Unsigned arithmetic keeps shift 31 well-defined here.
      Operand = uint32_t {1} << (static_cast<uint32_t>(SignedOperand) & 31);
    }

    uint32_t* Address2Host {};
    const int Address2PointerError =
      GetFutexWordPointerLocked(Frame, GuestAddress2, SharedMode, MemoryGuard, FEXCore::CPU::WasmGuestAddressSpace::Write, Address2Host);
    if (Address2PointerError != 0) {
      return ErrorResult(Address2PointerError);
    }
    const int Address1PIError =
      CheckPIQueueOperationLocked(Frame, AddressSpaceIdentity, GuestAddress1, true, MemoryGuard);
    if (Address1PIError != 0) {
      return ErrorResult(Address1PIError);
    }
    const int Address2PIError =
      CheckPIQueueOperationLocked(Frame, AddressSpaceIdentity, GuestAddress2, true, MemoryGuard);
    if (Address2PIError != 0) {
      return ErrorResult(Address2PIError);
    }
    std::memcpy(&OldValue, Address2Host, sizeof(OldValue));
    const uint32_t NewValue = ApplyFutexWakeOp(OpCode, OldValue, Operand);
    auto* AddressSpace = Frame->WasmAddressSpace;
    const bool AddressSpacePermissionsEnabled =
      AddressSpace != nullptr && AddressSpace->PermissionsEnabledLocked(MemoryGuard);
    if (AddressSpacePermissionsEnabled) {
      AddressSpace->MarkPrivateFileCowLocked(GuestAddress2, sizeof(NewValue), MemoryGuard);
    }
    std::memcpy(Address2Host, &NewValue, sizeof(NewValue));
    if (AddressSpacePermissionsEnabled) {
      AddressSpace->MarkSharedFileWriteLocked(GuestAddress2, sizeof(NewValue), MemoryGuard);
    }
  }

  if (CompareCode > FUTEX_OP_CMP_GE) {
    // Per futex_atomic_op_inuser(), a bad comparison code is diagnosed after
    // the valid atomic operation has already modified uaddr2.
    return ErrorResult(ENOSYS);
  }

  const bool ShouldWakeSecond = CompareFutexWakeOp(CompareCode, std::bit_cast<int32_t>(OldValue), CompareArgument);
  const uint64_t WokenFirst = WakeWaitersLocked(Key1, WakeCount1Raw, FUTEX_BITSET_MATCH_ANY);
  const uint64_t WokenSecond = ShouldWakeSecond ? WakeWaitersLocked(Key2, static_cast<uint32_t>(WakeCount2Raw), FUTEX_BITSET_MATCH_ANY) : 0;
  return WokenFirst + WokenSecond;
}

uint64_t RunRequeue(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestSource, uint64_t GuestDestination, uint32_t Operation,
                    uint32_t WakeCountRaw, uint64_t RequeueCountRaw, uint32_t CompareValue) {
  const int32_t WakeCount = std::bit_cast<int32_t>(WakeCountRaw);
  const int32_t RequeueCount = std::bit_cast<int32_t>(static_cast<uint32_t>(RequeueCountRaw));
  if (WakeCount < 0 || RequeueCount < 0) {
    return ErrorResult(EINVAL);
  }

  const int SourceAddressError = ValidateNumericFutexAddress(GuestSource);
  if (SourceAddressError != 0) {
    return ErrorResult(SourceAddressError);
  }
  const int DestinationAddressError = ValidateNumericFutexAddress(GuestDestination);
  if (DestinationAddressError != 0) {
    return ErrorResult(DestinationAddressError);
  }

  uint64_t AddressSpaceIdentity {};
  if (!GetAddressSpaceIdentity(Frame, AddressSpaceIdentity)) {
    return ErrorResult(EOPNOTSUPP);
  }
  const uint32_t Command = Operation & static_cast<uint32_t>(FUTEX_CMD_MASK);
  const bool CompareSource = Command == FUTEX_CMP_REQUEUE;
  const bool SharedMode = (Operation & FUTEX_PRIVATE_FLAG) == 0;

  auto QueueGuard = FEXCore::GuardSignalDeferringSectionWithFallback(FutexQueueMutex, Frame->Thread);
  FutexKey SourceKey {};
  FutexKey DestinationKey {};
  {
    FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
    const int SourceKeyError = ResolveFutexKeyLocked(Frame, AddressSpaceIdentity, GuestSource, SharedMode, MemoryGuard, SourceKey);
    if (SourceKeyError != 0) {
      return ErrorResult(SourceKeyError);
    }
    const int DestinationKeyError = ResolveFutexKeyLocked(Frame, AddressSpaceIdentity, GuestDestination, SharedMode, MemoryGuard, DestinationKey);
    if (DestinationKeyError != 0) {
      return ErrorResult(DestinationKeyError);
    }
    if (CompareSource) {
      uint32_t CurrentValue {};
      const int ReadError = ReadFutexWordLocked(Frame, GuestSource, SharedMode, CurrentValue, MemoryGuard);
      if (ReadError != 0) {
        return ErrorResult(ReadError);
      }
      if (CurrentValue != CompareValue) {
        return ErrorResult(EAGAIN);
      }
    }
  }

  if (PIFutexAddresses != nullptr) {
    FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
    const int SourcePIError =
      CheckPIQueueOperationLocked(Frame, AddressSpaceIdentity, GuestSource, true, MemoryGuard);
    if (SourcePIError != 0) {
      return ErrorResult(SourcePIError);
    }
    const int DestinationPIError =
      CheckPIQueueOperationLocked(Frame, AddressSpaceIdentity, GuestDestination, true, MemoryGuard);
    if (DestinationPIError != 0) {
      return ErrorResult(DestinationPIError);
    }
  }

  const uint64_t TotalLimit = static_cast<uint64_t>(WakeCount) + static_cast<uint64_t>(RequeueCount);
  uint64_t WokenCount {};
  uint64_t RequeuedCount {};
  Waiter** Link = &FutexWaiters;
  while (*Link != nullptr && WokenCount + RequeuedCount < TotalLimit) {
    Waiter* Entry = *Link;
    if (!SameFutexKey(Entry->Key, SourceKey)) {
      Link = &Entry->Next;
      continue;
    }

    if (WokenCount < static_cast<uint64_t>(WakeCount)) {
      WakeGroupLocked(Entry->Group, Entry->WaitIndex);
      ++WokenCount;
      Link = &FutexWaiters;
      continue;
    }

    Entry->Key = DestinationKey;
    Entry->GuestAddress = GuestDestination;
    ++RequeuedCount;
    Link = &Entry->Next;
  }

  return WokenCount + RequeuedCount;
}

constexpr int64_t NanosecondsPerSecond = 1'000'000'000;
constexpr int64_t MaximumKtimeSeconds = std::numeric_limits<int64_t>::max() / NanosecondsPerSecond;
constexpr int64_t MaximumKtimeNanoseconds = std::numeric_limits<int64_t>::max() % NanosecondsPerSecond;

bool IsValidTimespec(const KernelTimespec64& Value) noexcept {
  return FEX::HLE::IsValidGuestFutexTimespec(Value.Seconds, Value.Nanoseconds);
}

bool CopyTimeoutFromGuest(uint64_t GuestTimeout, void* HostTimeout, size_t Size) noexcept {
  if (GuestTimeout == 0 || GuestTimeout > UINTPTR_MAX || Size > UINTPTR_MAX - GuestTimeout) {
    return false;
  }
  return Wasm64CopyFromUser(HostTimeout, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestTimeout)), Size) == 0;
}

int AddRelativeTimeoutToMonotonic(KernelTimespec64& Timeout) noexcept {
  if (Timeout.Seconds == 0 && Timeout.Nanoseconds == 0) {
    return 0;
  }
  struct timespec Now {};
  errno = 0;
  if (::clock_gettime(CLOCK_MONOTONIC, &Now) != 0) {
    return errno != 0 ? errno : EIO;
  }
  if (Now.tv_sec < 0 || Now.tv_nsec < 0 || Now.tv_nsec >= NanosecondsPerSecond) {
    return EIO;
  }

  const uint64_t NowSeconds = static_cast<uint64_t>(Now.tv_sec);
  const uint64_t RelativeSeconds = static_cast<uint64_t>(Timeout.Seconds);
  if (NowSeconds > static_cast<uint64_t>(MaximumKtimeSeconds) || RelativeSeconds > static_cast<uint64_t>(MaximumKtimeSeconds) - NowSeconds) {
    Timeout = {MaximumKtimeSeconds, MaximumKtimeNanoseconds};
    return 0;
  }

  uint64_t Seconds = NowSeconds + RelativeSeconds;
  uint64_t Nanoseconds = static_cast<uint64_t>(Now.tv_nsec) + static_cast<uint64_t>(Timeout.Nanoseconds);
  if (Nanoseconds >= static_cast<uint64_t>(NanosecondsPerSecond)) {
    Nanoseconds -= NanosecondsPerSecond;
    ++Seconds;
  }
  if (Seconds > static_cast<uint64_t>(MaximumKtimeSeconds) ||
      (Seconds == static_cast<uint64_t>(MaximumKtimeSeconds) && Nanoseconds > static_cast<uint64_t>(MaximumKtimeNanoseconds))) {
    Timeout = {MaximumKtimeSeconds, MaximumKtimeNanoseconds};
    return 0;
  }
  Timeout = {static_cast<int64_t>(Seconds), static_cast<int64_t>(Nanoseconds)};
  return 0;
}

uint64_t RunWaitPrepared(FEXCore::Core::CpuStateFrame* Frame, uint64_t AddressSpaceIdentity, uint64_t GuestAddress, bool SharedMode,
                         uint32_t ExpectedValue, uint32_t WaiterBitset, const KernelTimespec64* TimeoutPointer, bool RealtimeClock) {
  if (WaiterBitset == 0) {
    return ErrorResult(EINVAL);
  }

  const int AddressError = ValidateNumericFutexAddress(GuestAddress);
  if (AddressError != 0) {
    return ErrorResult(AddressError);
  }

  if (!SharedMode) {
    // Fast-fail contended private FUTEX_WAIT (-EAGAIN) without acquiring
    // FutexQueueMutex or bouncing ActiveFutexWaiters across threads.
    FEXCore::CPU::WasmGuestMemoryReadGuard MemoryGuard;
    uint32_t GuestValue {};
    const int ReadError = ReadFutexWordLocked(Frame, GuestAddress, false, GuestValue, MemoryGuard);
    if (ReadError != 0) {
      return ErrorResult(ReadError);
    }
    if (GuestValue != ExpectedValue) {
      return ErrorResult(EAGAIN);
    }
  }

  WaitGroup Group {};
  Waiter Entry {};
  Entry.Group = &Group;
  Entry.WaitIndex = 0;
  Entry.Bitset = WaiterBitset;
  Entry.GuestAddress = GuestAddress;
  Entry.ExpectedValue = ExpectedValue;
  Entry.SharedMode = SharedMode;

  {
    // Hold the queue mutex and memory guard across address classification,
    // value comparison, and enqueue so a wake cannot pass between them. The
    // memory guard is released before this entry blocks in the host futex.
    auto QueueGuard = FEXCore::GuardSignalDeferringSectionWithFallback(FutexQueueMutex, Frame->Thread);
    FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
    struct ActiveWaiterReservation {
      uint32_t Count;
      bool Committed {false};
      explicit ActiveWaiterReservation(uint32_t C) noexcept : Count {C} {
        ActiveFutexWaiters.fetch_add(Count, std::memory_order_seq_cst);
      }
      ~ActiveWaiterReservation() noexcept {
        if (!Committed) {
          ActiveFutexWaiters.fetch_sub(Count, std::memory_order_release);
        }
      }
    } WaiterReservation {1};
    FutexKey Key {};
    const int KeyError = ResolveFutexKeyLocked(Frame, AddressSpaceIdentity, GuestAddress, SharedMode, MemoryGuard, Key);
    if (KeyError != 0) {
      return ErrorResult(KeyError);
    }
    uint32_t GuestValue {};
    const int ReadError = ReadFutexWordLocked(Frame, GuestAddress, SharedMode, GuestValue, MemoryGuard);
    if (ReadError != 0) {
      return ErrorResult(ReadError);
    }
    if (GuestValue != ExpectedValue) {
      return ErrorResult(EAGAIN);
    }
    const int PIError = CheckPIRegistrationForWaitLocked(Frame, AddressSpaceIdentity, GuestAddress, GuestValue, MemoryGuard);
    if (PIError != 0) {
      return ErrorResult(PIError);
    }
    Entry.Key = std::move(Key);
    Entry.Next = FutexWaiters;
    FutexWaiters = &Entry;
    WaiterReservation.Committed = true;
  }

  // Both guest WAIT flavors become one host absolute-time wait. WAIT used a
  // monotonic deadline above; WAIT_BITSET preserves its guest-selected clock.
  uint32_t HostOperation = FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG;
  if (RealtimeClock) {
    HostOperation |= FUTEX_CLOCK_REALTIME;
  }
  // A legacy WAIT is a one-entry wait group. Preserve its result convention:
  // successful/spurious host wake returns zero, while timeout/signal errno is
  // passed through.
  for (;;) {
    const long WaitResult = CallHostFutex(&Group.HostWord, HostOperation, 0, TimeoutPointer, FUTEX_BITSET_MATCH_ANY);
    if (SharedMode) {
      WafexRefreshSmallSharedMappingsIfDue(Frame, 32'000'000ULL);
    }
    auto QueueGuard = FEXCore::GuardSignalDeferringSectionWithFallback(FutexQueueMutex, Frame->Thread);
    if (Group.SelectedIndex != std::numeric_limits<uint32_t>::max()) {
      return 0;
    }
    if (WaitResult >= 0) {
      RemoveGroupWaitersLocked(&Group);
      return 0;
    }
    RemoveGroupWaitersLocked(&Group);
    return static_cast<uint64_t>(WaitResult);
  }
}

uint64_t RunWait(FEXCore::Core::CpuStateFrame* Frame, uint64_t AddressSpaceIdentity, uint64_t GuestAddress, bool SharedMode,
                 uint32_t Operation, uint32_t ExpectedValue, uint64_t GuestTimeout, uint32_t GuestBitset, FutexTimeoutLayout TimeoutFormat) {
  const uint32_t Command = Operation & static_cast<uint32_t>(FUTEX_CMD_MASK);
  const bool IsBitsetWait = Command == FUTEX_WAIT_BITSET;
  const uint32_t WaiterBitset = IsBitsetWait ? GuestBitset : FUTEX_BITSET_MATCH_ANY;

  KernelTimespec64 Timeout {};
  const KernelTimespec64* TimeoutPointer {};
  if (GuestTimeout != 0) {
    if (TimeoutFormat == FutexTimeoutLayout::Time32) {
      KernelTimespec32 GuestTimeout32 {};
      if (!CopyTimeoutFromGuest(GuestTimeout, &GuestTimeout32, sizeof(GuestTimeout32))) {
        return ErrorResult(EFAULT);
      }
      Timeout.Seconds = GuestTimeout32.Seconds;
      Timeout.Nanoseconds = GuestTimeout32.Nanoseconds;
    } else {
      if (!CopyTimeoutFromGuest(GuestTimeout, &Timeout, sizeof(Timeout))) {
        return ErrorResult(EFAULT);
      }
    }
    if (!IsValidTimespec(Timeout)) {
      return ErrorResult(EINVAL);
    }
    if (!IsBitsetWait) {
      // Snapshot the relative deadline before queue lookup and memory access,
      // matching futex_init_timeout ordering and avoiding lock-delay resets.
      const int ClockError = AddRelativeTimeoutToMonotonic(Timeout);
      if (ClockError != 0) {
        return ErrorResult(ClockError);
      }
    }
    TimeoutPointer = &Timeout;
  }

  return RunWaitPrepared(Frame, AddressSpaceIdentity, GuestAddress, SharedMode, ExpectedValue, WaiterBitset, TimeoutPointer,
                         IsBitsetWait && (Operation & FUTEX_CLOCK_REALTIME) != 0);
}

uint64_t RunPIFutex(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, uint32_t Operation, uint32_t Value,
                    uint64_t GuestTimeout, uint32_t Value3, FutexTimeoutLayout TimeoutFormat) {
  const uint32_t Command = Operation & static_cast<uint32_t>(FUTEX_CMD_MASK);
  const bool HasTimeout = Command == FUTEX_LOCK_PI || Command == FUTEX_LOCK_PI2;

  KernelTimespec64 Timeout {};
  const KernelTimespec64* TimeoutPointer {};
  if (HasTimeout && GuestTimeout != 0) {
    if (TimeoutFormat == FutexTimeoutLayout::Time32) {
      KernelTimespec32 GuestTimeout32 {};
      if (Wasm64CopyFromUser(&GuestTimeout32, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestTimeout)), sizeof(GuestTimeout32)) != 0) {
        return ErrorResult(EFAULT);
      }
      Timeout.Seconds = GuestTimeout32.Seconds;
      Timeout.Nanoseconds = GuestTimeout32.Nanoseconds;
    } else if (Wasm64CopyFromUser(&Timeout, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestTimeout)), sizeof(Timeout)) != 0) {
      return ErrorResult(EFAULT);
    }
    if (!IsValidTimespec(Timeout)) {
      return ErrorResult(EINVAL);
    }
    TimeoutPointer = &Timeout;
  }

  // futex_init_timeout() runs before do_futex() validates the clock flag. Keep
  // that ordering while allowing CLOCK_REALTIME only for LOCK_PI2.
  if ((Operation & FUTEX_CLOCK_REALTIME) != 0 && Command != FUTEX_LOCK_PI2) {
    return ErrorResult(ENOSYS);
  }
  // The first bridge is intentionally limited to private guest futexes. Do
  // not silently map a process-shared guest key onto a host address key.
  if ((Operation & FUTEX_PRIVATE_FLAG) == 0) {
    return ErrorResult(EOPNOTSUPP);
  }

  const int AddressError = ValidateNumericFutexAddress(GuestAddress);
  if (AddressError != 0) {
    return ErrorResult(AddressError);
  }
  uint64_t AddressSpaceIdentity {};
  if (!GetAddressSpaceIdentity(Frame, AddressSpaceIdentity)) {
    return ErrorResult(EOPNOTSUPP);
  }

  const uint32_t CurrentTID = static_cast<uint32_t>(FHU::Syscalls::gettid());
  if (CurrentTID == 0) {
    return ErrorResult(EOPNOTSUPP);
  }

  PIFutexWord Word {};
  PIFutexAddressRecord* Record {};
  {
    auto QueueGuard = FEXCore::GuardSignalDeferringSectionWithFallback(FutexQueueMutex, Frame->Thread);
    {
      FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
      if (Command == FUTEX_UNLOCK_PI) {
        // Linux reads and checks the owner before resolving a writable futex
        // key. Preserve EPERM for a readable word owned by another task.
        uint32_t* ReadAddress {};
        const int ReadError = GetFutexWordPointerLocked(Frame, GuestAddress, false, MemoryGuard,
                                                        FEXCore::CPU::WasmGuestAddressSpace::Read, ReadAddress);
        if (ReadError != 0) {
          return ErrorResult(ReadError);
        }
        const uint32_t CurrentWord = __atomic_load_n(ReadAddress, __ATOMIC_ACQUIRE);
        if ((CurrentWord & FUTEX_TID_MASK) != CurrentTID) {
          return ErrorResult(EPERM);
        }
      }

      const int WordError = ResolvePrivatePIFutexWordLocked(Frame, GuestAddress, FEXCore::CPU::WasmGuestAddressSpace::Write,
                                                             MemoryGuard, Word);
      if (WordError != 0) {
        return ErrorResult(WordError);
      }

      PIFutexAddressRecord* ExistingRecord =
        FindPIFutexAddressLocked(AddressSpaceIdentity, GuestAddress, Word.BackingOwner,
                                 reinterpret_cast<uintptr_t>(Word.HostAddress));
      if (ExistingRecord != nullptr && ExistingRecord->ActiveRequeueSources != 0) {
        // The source side of WAIT_REQUEUE_PI is not a PI mutex. Do not allow
        // lock/unlock PI operations to create a mixed source queue.
        return ErrorResult(EOPNOTSUPP);
      }

      if (HasNormalWaiterLocked(AddressSpaceIdentity, GuestAddress)) {
        if (Command == FUTEX_LOCK_PI || Command == FUTEX_LOCK_PI2 || Command == FUTEX_TRYLOCK_PI) {
          const uint32_t CurrentWord = __atomic_load_n(Word.HostAddress, __ATOMIC_ACQUIRE);
          if ((CurrentWord & FUTEX_TID_MASK) == CurrentTID) {
            return ErrorResult(EDEADLK);
          }
        }
        return ErrorResult(EINVAL);
      }
    }

    const int RegistrationError = BeginPIFutexHostCallLocked(
      AddressSpaceIdentity, GuestAddress, Word.BackingOwner, reinterpret_cast<uintptr_t>(Word.HostAddress), Record);
    if (RegistrationError != 0) {
      return ErrorResult(RegistrationError);
    }
  }

  // The backing owner keeps the host mapping alive, but neither queue nor
  // memory guard is held while the host kernel may block on its rtmutex.
  const long Result = CallHostFutex(Word.HostAddress, Operation, Value, TimeoutPointer, Value3);
  const uint32_t WordAfterCall = __atomic_load_n(Word.HostAddress, __ATOMIC_ACQUIRE);
  {
    auto QueueGuard = FEXCore::GuardSignalDeferringSectionWithFallback(FutexQueueMutex, Frame->Thread);
    EndPIFutexHostCallLocked(Record, Operation, Result, WordAfterCall);
  }
  return static_cast<uint64_t>(Result);
}

uint64_t RunWaitRequeuePI(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestSource, uint32_t Operation,
                          uint32_t ExpectedValue, uint64_t GuestTimeout, uint64_t GuestTarget,
                          FutexTimeoutLayout TimeoutFormat) {
  KernelTimespec64 Timeout {};
  const KernelTimespec64* TimeoutPointer {};
  if (GuestTimeout != 0) {
    if (TimeoutFormat == FutexTimeoutLayout::Time32) {
      KernelTimespec32 GuestTimeout32 {};
      if (Wasm64CopyFromUser(&GuestTimeout32, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestTimeout)),
                              sizeof(GuestTimeout32)) != 0) {
        return ErrorResult(EFAULT);
      }
      Timeout.Seconds = GuestTimeout32.Seconds;
      Timeout.Nanoseconds = GuestTimeout32.Nanoseconds;
    } else if (Wasm64CopyFromUser(&Timeout, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestTimeout)),
                                  sizeof(Timeout)) != 0) {
      return ErrorResult(EFAULT);
    }
    if (!IsValidTimespec(Timeout)) {
      return ErrorResult(EINVAL);
    }
    // WAIT_REQUEUE_PI takes an absolute deadline. Unlike FUTEX_WAIT, do not
    // add CLOCK_MONOTONIC to the supplied time; CLOCK_REALTIME is selected by
    // the operation flag and is passed through to the host kernel.
    TimeoutPointer = &Timeout;
  }

  // The syscall wrapper copies and validates a supplied timeout before
  // do_futex() checks command-specific flags or addresses.
  if (GuestSource == GuestTarget) {
    return ErrorResult(EINVAL);
  }
  if ((Operation & FUTEX_PRIVATE_FLAG) == 0) {
    return ErrorResult(EOPNOTSUPP);
  }

  const int TargetAddressError = ValidateNumericFutexAddress(GuestTarget);
  if (TargetAddressError != 0) {
    return ErrorResult(TargetAddressError);
  }
  const int SourceAddressError = ValidateNumericFutexAddress(GuestSource);
  if (SourceAddressError != 0) {
    return ErrorResult(SourceAddressError);
  }
  uint64_t AddressSpaceIdentity {};
  if (!GetAddressSpaceIdentity(Frame, AddressSpaceIdentity)) {
    return ErrorResult(EOPNOTSUPP);
  }

  PIFutexWord SourceWord {};
  PIFutexWord TargetWord {};
  PIRequeueWaitRegistration* Registration {};
  {
    auto QueueGuard = FEXCore::GuardSignalDeferringSectionWithFallback(FutexQueueMutex, Frame->Thread);
    {
      FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
      // The Linux implementation resolves the requeue target key before it
      // reads and compares the source futex word.
      const int TargetError = ResolvePrivatePIFutexWordLocked(
        Frame, GuestTarget, FEXCore::CPU::WasmGuestAddressSpace::Write, MemoryGuard, TargetWord);
      if (TargetError != 0) {
        return ErrorResult(TargetError);
      }
      const int SourceError = ResolvePrivatePIFutexWordLocked(
        Frame, GuestSource, FEXCore::CPU::WasmGuestAddressSpace::Read, MemoryGuard, SourceWord);
      if (SourceError != 0) {
        return ErrorResult(SourceError);
      }
      const uint32_t SourceValue = __atomic_load_n(SourceWord.HostAddress, __ATOMIC_ACQUIRE);
      if (SourceValue != ExpectedValue) {
        return ErrorResult(EAGAIN);
      }
    }

    const int RegistrationError = BeginPIRequeueWaitLocked(AddressSpaceIdentity, GuestSource, SourceWord,
                                                            GuestTarget, TargetWord, Registration);
    if (RegistrationError != 0) {
      return ErrorResult(RegistrationError);
    }
  }

  // The local strong backing owners remain live across the blocking kernel
  // call. Neither the software futex queue lock nor the guest-memory guard is
  // held while the host rtmutex queue can sleep.
  const long Result = CallHostFutexRaw(SourceWord.HostAddress, Operation, ExpectedValue,
                                       static_cast<long>(reinterpret_cast<uintptr_t>(TimeoutPointer)),
                                       TargetWord.HostAddress, FUTEX_BITSET_MATCH_ANY);
  const uint32_t SourceWordAfterCall = __atomic_load_n(SourceWord.HostAddress, __ATOMIC_ACQUIRE);
  const uint32_t TargetWordAfterCall = __atomic_load_n(TargetWord.HostAddress, __ATOMIC_ACQUIRE);
  {
    auto QueueGuard = FEXCore::GuardSignalDeferringSectionWithFallback(FutexQueueMutex, Frame->Thread);
    EndPIRequeueWaitLocked(Registration, Result, SourceWordAfterCall, TargetWordAfterCall);
  }
  return static_cast<uint64_t>(Result);
}

uint64_t RunCmpRequeuePI(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestSource, uint64_t GuestTarget,
                         uint32_t Operation, uint32_t WakeCountRaw, uint64_t RequeueCountRaw,
                         uint32_t CompareValue) {
  const int32_t WakeCount = std::bit_cast<int32_t>(WakeCountRaw);
  const int32_t RequeueCount = std::bit_cast<int32_t>(static_cast<uint32_t>(RequeueCountRaw));
  if (WakeCount < 0 || RequeueCount < 0) {
    return ErrorResult(EINVAL);
  }
  if (GuestSource == GuestTarget) {
    return ErrorResult(EINVAL);
  }
  if (WakeCount != 1) {
    return ErrorResult(EINVAL);
  }
  if ((Operation & FUTEX_PRIVATE_FLAG) == 0) {
    return ErrorResult(EOPNOTSUPP);
  }

  const int SourceAddressError = ValidateNumericFutexAddress(GuestSource);
  if (SourceAddressError != 0) {
    return ErrorResult(SourceAddressError);
  }
  const int TargetAddressError = ValidateNumericFutexAddress(GuestTarget);
  if (TargetAddressError != 0) {
    return ErrorResult(TargetAddressError);
  }
  uint64_t AddressSpaceIdentity {};
  if (!GetAddressSpaceIdentity(Frame, AddressSpaceIdentity)) {
    return ErrorResult(EOPNOTSUPP);
  }

  PIFutexWord SourceWord {};
  PIFutexWord TargetWord {};
  PIFutexAddressRecord* SourceRecord {};
  PIFutexAddressRecord* TargetRecord {};
  {
    auto QueueGuard = FEXCore::GuardSignalDeferringSectionWithFallback(FutexQueueMutex, Frame->Thread);
    {
      FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
      // futex_requeue obtains source then target keys before comparing uaddr1.
      const int SourceError = ResolvePrivatePIFutexWordLocked(
        Frame, GuestSource, FEXCore::CPU::WasmGuestAddressSpace::Read, MemoryGuard, SourceWord);
      if (SourceError != 0) {
        return ErrorResult(SourceError);
      }
      const int TargetError = ResolvePrivatePIFutexWordLocked(
        Frame, GuestTarget, FEXCore::CPU::WasmGuestAddressSpace::Write, MemoryGuard, TargetWord);
      if (TargetError != 0) {
        return ErrorResult(TargetError);
      }
      const uint32_t SourceValue = __atomic_load_n(SourceWord.HostAddress, __ATOMIC_ACQUIRE);
      if (SourceValue != CompareValue) {
        return ErrorResult(EAGAIN);
      }
      if (HasNormalWaiterLocked(AddressSpaceIdentity, GuestSource) ||
          HasNormalWaiterLocked(AddressSpaceIdentity, GuestTarget)) {
        // The software queue cannot be requeued into the host rtmutex queue.
        return ErrorResult(EINVAL);
      }
      if (!PIRequeueMappingsStillMatchLocked(AddressSpaceIdentity, GuestSource, SourceWord,
                                             GuestTarget, TargetWord)) {
        return ErrorResult(EINVAL);
      }

      SourceRecord = FindPIFutexAddressLocked(AddressSpaceIdentity, GuestSource, SourceWord.BackingOwner,
                                              reinterpret_cast<uintptr_t>(SourceWord.HostAddress));
      TargetRecord = FindPIFutexAddressLocked(AddressSpaceIdentity, GuestTarget, TargetWord.BackingOwner,
                                              reinterpret_cast<uintptr_t>(TargetWord.HostAddress));
      if (!CanRunPIRequeueOperation(SourceRecord, TargetRecord)) {
        return ErrorResult(EOPNOTSUPP);
      }
    }

    int Error = BeginPIFutexHostCallLocked(AddressSpaceIdentity, GuestSource, SourceWord.BackingOwner,
                                           reinterpret_cast<uintptr_t>(SourceWord.HostAddress), SourceRecord);
    if (Error != 0) {
      return ErrorResult(Error);
    }
    Error = BeginPIFutexHostCallLocked(AddressSpaceIdentity, GuestTarget, TargetWord.BackingOwner,
                                       reinterpret_cast<uintptr_t>(TargetWord.HostAddress), TargetRecord);
    if (Error != 0) {
      const uint32_t SourceValue = __atomic_load_n(SourceWord.HostAddress, __ATOMIC_ACQUIRE);
      FinishPIFutexHostCallLocked(SourceRecord, SourceValue, false);
      return ErrorResult(Error);
    }
    if (SourceRecord->ActiveRequeueOperations == std::numeric_limits<uint32_t>::max() ||
        TargetRecord->ActiveRequeueOperations == std::numeric_limits<uint32_t>::max()) {
      const uint32_t SourceValue = __atomic_load_n(SourceWord.HostAddress, __ATOMIC_ACQUIRE);
      const uint32_t TargetValue = __atomic_load_n(TargetWord.HostAddress, __ATOMIC_ACQUIRE);
      FinishPIFutexHostCallLocked(SourceRecord, SourceValue, false);
      FinishPIFutexHostCallLocked(TargetRecord, TargetValue, false);
      return ErrorResult(EAGAIN);
    }
    ++SourceRecord->ActiveRequeueOperations;
    ++TargetRecord->ActiveRequeueOperations;
  }

  // arg4 is the scalar nr_requeue for CMP_REQUEUE_PI, not a timespec pointer.
  // The kernel owns queue ordering, target-key matching, and rtmutex handoff.
  const long Result = CallHostFutexRaw(SourceWord.HostAddress, Operation, WakeCount,
                                       static_cast<long>(RequeueCount), TargetWord.HostAddress, CompareValue);
  const uint32_t SourceWordAfterCall = __atomic_load_n(SourceWord.HostAddress, __ATOMIC_ACQUIRE);
  const uint32_t TargetWordAfterCall = __atomic_load_n(TargetWord.HostAddress, __ATOMIC_ACQUIRE);
  {
    auto QueueGuard = FEXCore::GuardSignalDeferringSectionWithFallback(FutexQueueMutex, Frame->Thread);
    if (SourceRecord->ActiveRequeueOperations == 0 || TargetRecord->ActiveRequeueOperations == 0) {
      __builtin_trap();
    }
    --SourceRecord->ActiveRequeueOperations;
    --TargetRecord->ActiveRequeueOperations;
    FinishPIFutexHostCallLocked(SourceRecord, SourceWordAfterCall, false);
    const bool TargetHasRequeuePIState = Result > 0 && TargetWordAfterCall != 0;
    FinishPIFutexHostCallLocked(TargetRecord, TargetWordAfterCall, TargetHasRequeuePIState);
  }
  return static_cast<uint64_t>(Result);
}

uint64_t RunFutex(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, uint32_t Operation, uint32_t Value, uint64_t TimeoutOrValue2,
                  uint64_t GuestAddress2, uint32_t Value3, FutexTimeoutLayout TimeoutFormat) {
  if (Frame == nullptr || Frame->Thread == nullptr) {
    return ErrorResult(EFAULT);
  }

  const uint32_t Command = Operation & static_cast<uint32_t>(FUTEX_CMD_MASK);
  const bool IsWait = Command == FUTEX_WAIT || Command == FUTEX_WAIT_BITSET;
  const bool IsWake = Command == FUTEX_WAKE || Command == FUTEX_WAKE_BITSET;
  const bool IsRequeue = Command == FUTEX_REQUEUE || Command == FUTEX_CMP_REQUEUE;
  const bool IsWakeOp = Command == FUTEX_WAKE_OP;
  const bool IsPILock = Command == FUTEX_LOCK_PI || Command == FUTEX_TRYLOCK_PI || Command == FUTEX_LOCK_PI2;
  const bool IsPIUnlock = Command == FUTEX_UNLOCK_PI;
  const bool IsPIOrRequeuePI = IsPILock || IsPIUnlock || Command == FUTEX_WAIT_REQUEUE_PI;
  if (!IsPIOrRequeuePI && !IsWait && !IsWake && !IsRequeue && !IsWakeOp && Command != FUTEX_CMP_REQUEUE_PI) {
    return ErrorResult(EOPNOTSUPP);
  }
  // Linux rejects CLOCK_REALTIME on commands other than WAIT_BITSET with
  // ENOSYS before checking private/shared operation flags. WAIT_REQUEUE_PI is
  // dispatched below because its timeout is absolute and CLOCK_REALTIME is a
  // supported clock selection for that command.
  if (!IsPIOrRequeuePI && (Operation & FUTEX_CLOCK_REALTIME) != 0 && Command != FUTEX_WAIT_BITSET) {
    return ErrorResult(ENOSYS);
  }
  if (IsRequeue) {
    if (const int CountError = FEX::HLE::ValidateGuestFutexRequeueCounts(Value, TimeoutOrValue2); CountError != 0) {
      return ErrorResult(CountError);
    }
    if (const int SourceError = ValidateNumericFutexAddress(GuestAddress); SourceError != 0) {
      return ErrorResult(SourceError);
    }
    if (const int DestError = ValidateNumericFutexAddress(GuestAddress2); DestError != 0) {
      return ErrorResult(DestError);
    }
  } else if (IsWake) {
    if (Command == FUTEX_WAKE_BITSET && Value3 == 0) {
      return ErrorResult(EINVAL);
    }
    if (const int AddressError = ValidateNumericFutexAddress(GuestAddress); AddressError != 0) {
      return ErrorResult(AddressError);
    }
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  if (IsPILock || IsPIUnlock) {
    return RunPIFutex(Frame, GuestAddress, Operation, Value, TimeoutOrValue2, Value3, TimeoutFormat);
  }
  if (Command == FUTEX_WAIT_REQUEUE_PI) {
    return RunWaitRequeuePI(Frame, GuestAddress, Operation, Value, TimeoutOrValue2, GuestAddress2, TimeoutFormat);
  }

  if (Command == FUTEX_CMP_REQUEUE_PI) {
    return RunCmpRequeuePI(Frame, GuestAddress, GuestAddress2, Operation, Value, TimeoutOrValue2, Value3);
  }

  const bool SharedMode = (Operation & FUTEX_PRIVATE_FLAG) == 0;

  if (IsRequeue) {
    return RunRequeue(Frame, GuestAddress, GuestAddress2, Operation, Value, TimeoutOrValue2, Value3);
  }

  uint64_t AddressSpaceIdentity {};
  if (!GetAddressSpaceIdentity(Frame, AddressSpaceIdentity)) {
    return ErrorResult(EOPNOTSUPP);
  }

  if (IsWait) {
    return RunWait(Frame, AddressSpaceIdentity, GuestAddress, SharedMode, Operation, Value, TimeoutOrValue2, Value3, TimeoutFormat);
  }

  if (IsWakeOp) {
    return RunWakeOp(Frame, AddressSpaceIdentity, GuestAddress, GuestAddress2, Operation, Value, TimeoutOrValue2, Value3);
  }

  const uint32_t WakeBitset = Command == FUTEX_WAKE_BITSET ? Value3 : FUTEX_BITSET_MATCH_ANY;
  return WakeGuestWaiters(Frame, AddressSpaceIdentity, GuestAddress, SharedMode, Value, WakeBitset);
}

int PrepareWaitvTimeout(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestTimeout, int32_t ClockID, KernelTimespec64& Timeout,
                        const KernelTimespec64*& TimeoutPointer, bool& RealtimeClock) noexcept {
  TimeoutPointer = nullptr;
  RealtimeClock = false;
  if (GuestTimeout == 0) {
    // As in futex2_setup_timeout(), clockid is ignored without a timeout.
    return 0;
  }
  if (ClockID != CLOCK_MONOTONIC && ClockID != CLOCK_REALTIME) {
    return EINVAL;
  }
  if (!CopyTimeoutFromGuest(GuestTimeout, &Timeout, sizeof(Timeout))) {
    return EFAULT;
  }
  if (!IsValidTimespec(Timeout)) {
    return EINVAL;
  }
  TimeoutPointer = &Timeout;
  RealtimeClock = ClockID == CLOCK_REALTIME;
  (void)Frame;
  return 0;
}

uint64_t
RunWaitv(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestWaiters, uint32_t Count, uint32_t Flags, uint64_t GuestTimeout, int32_t ClockID) {
  constexpr uint32_t Futex2SizeMask = 0x03;
  constexpr uint32_t Futex2Numa = 0x04;
  constexpr uint32_t Futex2Mpol = 0x08;
  constexpr uint32_t Futex2Private = FUTEX_PRIVATE_FLAG;
  constexpr uint32_t Futex2ValidMask = Futex2SizeMask | Futex2Numa | Futex2Mpol | Futex2Private;
  constexpr uint32_t Futex2Size32 = 0x02;
  constexpr uint32_t MaxWaiters = 128;

  // Match sys_futex_waitv's outer argument checks before timeout setup.
  if (Flags != 0) {
    return ErrorResult(EINVAL);
  }
  if (Count == 0 || Count > MaxWaiters || GuestWaiters == 0) {
    return ErrorResult(EINVAL);
  }

  KernelTimespec64 Timeout {};
  const KernelTimespec64* TimeoutPointer {};
  bool RealtimeClock {};
  const int TimeoutError = PrepareWaitvTimeout(Frame, GuestTimeout, ClockID, Timeout, TimeoutPointer, RealtimeClock);
  if (TimeoutError != 0) {
    return ErrorResult(TimeoutError);
  }

  // The kernel allocates its parsed futex_vector only after timeout setup.
  constexpr uint32_t kStackWaitvCount = 8;
  std::array<Waiter, kStackWaitvCount> StackEntries {};
  std::unique_ptr<Waiter[]> HeapEntries {};
  Waiter* Entries = StackEntries.data();
  if (Count > kStackWaitvCount) {
    HeapEntries.reset(new (std::nothrow) Waiter[Count] {});
    if (!HeapEntries) {
      return ErrorResult(ENOMEM);
    }
    Entries = HeapEntries.get();
  }

  bool HasUnsupportedNumaMode {};
  for (uint32_t Index = 0; Index < Count; ++Index) {
    if (Index > (std::numeric_limits<uint64_t>::max() - GuestWaiters) / sizeof(FutexWaitvEntry)) {
      return ErrorResult(EFAULT);
    }
    const uint64_t EntryAddress = GuestWaiters + static_cast<uint64_t>(Index) * sizeof(FutexWaitvEntry);
    FutexWaitvEntry Input {};
    if (Wasm64CopyFromUser(&Input, reinterpret_cast<const void*>(static_cast<uintptr_t>(EntryAddress)), sizeof(Input)) != 0) {
      return ErrorResult(EFAULT);
    }

    // Keep parse errors ahead of mapping/value errors, as futex_parse_waitv
    // parses and validates every element before futex_wait_multiple_setup.
    if ((Input.Flags & ~Futex2ValidMask) != 0 || Input.Reserved != 0) {
      return ErrorResult(EINVAL);
    }
    if ((Input.Flags & Futex2SizeMask) != Futex2Size32 || Input.Value > std::numeric_limits<uint32_t>::max()) {
      return ErrorResult(EINVAL);
    }
    HasUnsupportedNumaMode |= (Input.Flags & (Futex2Numa | Futex2Mpol)) != 0;

    Waiter& Entry = Entries[Index];
    Entry.WaitIndex = Index;
    Entry.Bitset = FUTEX_BITSET_MATCH_ANY;
    Entry.GuestAddress = Input.GuestAddress;
    Entry.ExpectedValue = static_cast<uint32_t>(Input.Value);
    Entry.SharedMode = (Input.Flags & Futex2Private) == 0;
  }

  // FUTEX2 NUMA and MPOL alter both the key width and node metadata. Do not
  // silently treat them as ordinary private futexes.
  if (HasUnsupportedNumaMode) {
    return ErrorResult(EOPNOTSUPP);
  }

  uint64_t AddressSpaceIdentity {};
  if (!GetAddressSpaceIdentity(Frame, AddressSpaceIdentity)) {
    return ErrorResult(EOPNOTSUPP);
  }

  WaitGroup Group {};
  std::array<uint32_t*, MaxWaiters> HostWords {};
  {
    // Key derivation and value checking are kept in one queue/memory critical
    // section. In particular, no nested CopyFromUser occurs while the memory
    // guard is held, and shared/private mixed entries cannot be reclassified
    // between key selection and value load.
    auto QueueGuard = FEXCore::GuardSignalDeferringSectionWithFallback(FutexQueueMutex, Frame->Thread);
    FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
    struct ActiveWaiterReservation {
      uint32_t Count;
      bool Committed {false};
      explicit ActiveWaiterReservation(uint32_t C) noexcept : Count {C} {
        ActiveFutexWaiters.fetch_add(Count, std::memory_order_seq_cst);
      }
      ~ActiveWaiterReservation() noexcept {
        if (!Committed) {
          ActiveFutexWaiters.fetch_sub(Count, std::memory_order_release);
        }
      }
    } WaiterReservation {Count};

    // Linux obtains all keys before reading and queueing values. Preserve that
    // error ordering while also retaining one immutable mapping view.
    for (uint32_t Index = 0; Index < Count; ++Index) {
      Waiter& Entry = Entries[Index];
      const int AddressError = ValidateNumericFutexAddress(Entry.GuestAddress);
      if (AddressError != 0) {
        return ErrorResult(AddressError);
      }
      const int KeyError = ResolveFutexKeyLocked(Frame, AddressSpaceIdentity, Entry.GuestAddress, Entry.SharedMode, MemoryGuard, Entry.Key);
      if (KeyError != 0) {
        return ErrorResult(KeyError);
      }
      const int PointerError = GetFutexWordPointerLocked(Frame, Entry.GuestAddress, Entry.SharedMode, MemoryGuard,
                                                         FEXCore::CPU::WasmGuestAddressSpace::Read, HostWords[Index]);
      if (PointerError != 0) {
        return ErrorResult(PointerError);
      }
    }

    // Compare all words before publishing any entry. The global guest-memory
    // guard prevents a guest store from changing a later element between the
    // comparisons and queue insertion.
    for (uint32_t Index = 0; Index < Count; ++Index) {
      uint32_t CurrentValue {};
      std::memcpy(&CurrentValue, HostWords[Index], sizeof(CurrentValue));
      if (CurrentValue != Entries[Index].ExpectedValue) {
        return ErrorResult(EAGAIN);
      }
    }

    for (uint32_t Index = 0; Index < Count; ++Index) {
      const Waiter& Entry = Entries[Index];
      if (Entry.SharedMode) {
        continue;
      }
      const int PIError = CheckPIRegistrationForWaitLocked(Frame, AddressSpaceIdentity, Entry.GuestAddress, Entry.ExpectedValue, MemoryGuard);
      if (PIError != 0) {
        return ErrorResult(PIError);
      }
    }

    for (uint32_t Index = 0; Index < Count; ++Index) {
      Waiter& Entry = Entries[Index];
      Entry.Group = &Group;
      Entry.Next = FutexWaiters;
      FutexWaiters = &Entry;
    }
    WaiterReservation.Committed = true;
  }

  uint32_t HostOperation = FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG;
  if (RealtimeClock) {
    HostOperation |= FUTEX_CLOCK_REALTIME;
  }

  bool HasSharedEntry = false;
  for (uint32_t Index = 0; Index < Count; ++Index) {
    if (Entries[Index].SharedMode) {
      HasSharedEntry = true;
      break;
    }
  }

  for (;;) {
    const long WaitResult = CallHostFutex(&Group.HostWord, HostOperation, 0, TimeoutPointer, FUTEX_BITSET_MATCH_ANY);
    if (HasSharedEntry) {
      WafexRefreshSmallSharedMappingsIfDue(Frame, 32'000'000ULL);
    }
    auto QueueGuard = FEXCore::GuardSignalDeferringSectionWithFallback(FutexQueueMutex, Frame->Thread);
    if (Group.SelectedIndex != std::numeric_limits<uint32_t>::max()) {
      return Group.SelectedIndex;
    }
    if (WaitResult >= 0) {
      // A host spurious wake does not select a guest waitv entry. Keep the
      // complete group registered and resume waiting against the same deadline.
      continue;
    }
    RemoveGroupWaitersLocked(&Group);
    return static_cast<uint64_t>(WaitResult);
  }
}

uint64_t RunFutex2Wait(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, uint64_t Value, uint64_t Mask, uint32_t Flags,
                       uint64_t GuestTimeout, int32_t ClockID) {
  Futex2FlagInfo FlagInfo {};
  const int FlagsError = ValidateFutex2FlagsAndValue(Flags, Value, FlagInfo);
  if (FlagsError != 0 || Mask > std::numeric_limits<uint32_t>::max()) {
    return ErrorResult(FlagsError != 0 ? FlagsError : EINVAL);
  }

  KernelTimespec64 Timeout {};
  const KernelTimespec64* TimeoutPointer {};
  bool RealtimeClock {};
  const int TimeoutError = PrepareWaitvTimeout(Frame, GuestTimeout, ClockID, Timeout, TimeoutPointer, RealtimeClock);
  if (TimeoutError != 0) {
    return ErrorResult(TimeoutError);
  }
  // futex_wait validates a zero bitset after timeout setup and before key
  // acquisition, matching FUTEX_WAIT_BITSET.
  if (Mask == 0) {
    return ErrorResult(EINVAL);
  }
  if (FlagInfo.UnsupportedMode) {
    return ErrorResult(EOPNOTSUPP);
  }

  uint64_t AddressSpaceIdentity {};
  if (!GetAddressSpaceIdentity(Frame, AddressSpaceIdentity)) {
    return ErrorResult(EOPNOTSUPP);
  }
  return RunWaitPrepared(Frame, AddressSpaceIdentity, GuestAddress, FlagInfo.SharedMode, static_cast<uint32_t>(Value),
                         static_cast<uint32_t>(Mask), TimeoutPointer, RealtimeClock);
}

uint64_t RunFutex2Wake(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, uint64_t Mask, int32_t WakeCount, uint32_t Flags) {
  Futex2FlagInfo FlagInfo {};
  const int FlagsError = ValidateFutex2FlagsAndValue(Flags, Mask, FlagInfo);
  if (FlagsError != 0) {
    return ErrorResult(FlagsError);
  }
  // The futex2 wake path is strict for nr == 0, but still validates bitset
  // and derives the address key before returning zero.
  if (Mask == 0) {
    return ErrorResult(EINVAL);
  }
  if (FlagInfo.UnsupportedMode) {
    return ErrorResult(EOPNOTSUPP);
  }

  uint64_t AddressSpaceIdentity {};
  if (!GetAddressSpaceIdentity(Frame, AddressSpaceIdentity)) {
    return ErrorResult(EOPNOTSUPP);
  }
  const int AddressError = ValidateNumericFutexAddress(GuestAddress);
  if (AddressError != 0) {
    return ErrorResult(AddressError);
  }
  return WakeGuestWaiters(Frame, AddressSpaceIdentity, GuestAddress, FlagInfo.SharedMode, std::bit_cast<uint32_t>(WakeCount),
                          static_cast<uint32_t>(Mask), true);
}

int CopyAndValidateFutex2RequeueEntry(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestWaiters, uint32_t Index, FutexWaitvEntry& Entry,
                                      Futex2FlagInfo& FlagInfo) noexcept {
  if (Index > (std::numeric_limits<uint64_t>::max() - GuestWaiters) / sizeof(FutexWaitvEntry)) {
    return EFAULT;
  }
  const uint64_t EntryAddress = GuestWaiters + static_cast<uint64_t>(Index) * sizeof(FutexWaitvEntry);
  if (Wasm64CopyFromUser(&Entry, reinterpret_cast<const void*>(static_cast<uintptr_t>(EntryAddress)), sizeof(Entry)) != 0) {
    return EFAULT;
  }
  if (Entry.Reserved != 0) {
    return EINVAL;
  }
  return ValidateFutex2FlagsAndValue(Entry.Flags, Entry.Value, FlagInfo);
}

uint64_t RunFutex2Requeue(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestWaiters, uint32_t Flags, int32_t WakeCount, int32_t RequeueCount) {
  if (Flags != 0 || GuestWaiters == 0) {
    return ErrorResult(EINVAL);
  }

  FutexWaitvEntry Source {};
  FutexWaitvEntry Destination {};
  Futex2FlagInfo SourceFlags {};
  Futex2FlagInfo DestinationFlags {};
  int Error = CopyAndValidateFutex2RequeueEntry(Frame, GuestWaiters, 0, Source, SourceFlags);
  if (Error != 0) {
    return ErrorResult(Error);
  }
  Error = CopyAndValidateFutex2RequeueEntry(Frame, GuestWaiters, 1, Destination, DestinationFlags);
  if (Error != 0) {
    return ErrorResult(Error);
  }
  if (Source.Flags != Destination.Flags) {
    return ErrorResult(EINVAL);
  }
  if (SourceFlags.UnsupportedMode || DestinationFlags.UnsupportedMode) {
    return ErrorResult(EOPNOTSUPP);
  }

  const uint32_t FutexOperation = FUTEX_CMP_REQUEUE | (SourceFlags.SharedMode ? 0U : static_cast<uint32_t>(FUTEX_PRIVATE_FLAG));
  return RunRequeue(Frame, Source.GuestAddress, Destination.GuestAddress, FutexOperation, std::bit_cast<uint32_t>(WakeCount),
                    static_cast<uint64_t>(std::bit_cast<uint32_t>(RequeueCount)), static_cast<uint32_t>(Source.Value));
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestFutex(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, uint32_t Operation,
                                                             uint32_t Value, uint64_t TimeoutOrValue2, uint64_t GuestAddress2, uint32_t Value3) {
  return RunFutex(Frame, GuestAddress, Operation, Value, TimeoutOrValue2, GuestAddress2, Value3, FutexTimeoutLayout::Time64);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestFutex32(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, uint32_t Operation,
                                                               uint32_t Value, uint64_t TimeoutOrValue2, uint64_t GuestAddress2, uint32_t Value3) {
  return RunFutex(Frame, GuestAddress, Operation, Value, TimeoutOrValue2, GuestAddress2, Value3, FutexTimeoutLayout::Time32);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestFutexWaitv64(
  FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestWaiters, uint32_t Count, uint32_t Flags, uint64_t GuestTimeout, int32_t ClockID) {
  if (Frame == nullptr || Frame->Thread == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return RunWaitv(Frame, GuestWaiters, Count, Flags, GuestTimeout, ClockID);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestFutex2Wait64(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, uint64_t Value,
                                                                    uint64_t Mask, uint32_t Flags, uint64_t GuestTimeout, int32_t ClockID) {
  if (Frame == nullptr || Frame->Thread == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return RunFutex2Wait(Frame, GuestAddress, Value, Mask, Flags, GuestTimeout, ClockID);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestFutex2Wake64(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress,
                                                                    uint64_t Mask, int32_t WakeCount, uint32_t Flags) {
  if (Frame == nullptr || Frame->Thread == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return RunFutex2Wake(Frame, GuestAddress, Mask, WakeCount, Flags);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestFutex2Requeue64(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestWaiters,
                                                                       uint32_t Flags, int32_t WakeCount, int32_t RequeueCount) {
  if (Frame == nullptr || Frame->Thread == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return RunFutex2Requeue(Frame, GuestWaiters, Flags, WakeCount, RequeueCount);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexWakeGuestPrivateFutex(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, uint32_t Count) {
  if (Frame == nullptr || Frame->Thread == nullptr) {
    return ErrorResult(EFAULT);
  }

  uint64_t AddressSpaceIdentity {};
  if (!GetAddressSpaceIdentity(Frame, AddressSpaceIdentity)) {
    return ErrorResult(EOPNOTSUPP);
  }
  const int AddressError = ValidateNumericFutexAddress(GuestAddress);
  if (AddressError != 0) {
    return ErrorResult(AddressError);
  }
  return WakeGuestWaiters(Frame, AddressSpaceIdentity, GuestAddress, false, Count, FUTEX_BITSET_MATCH_ANY);
}
