// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestIO.h"
#include "wafex/GuestIOBounce.h"

#include "Tools/LinuxEmulation/AuxiliaryFileMappingScope.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestMappingSync.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Tools/LinuxEmulation/GuestFileReadSync.h"
#include "Tools/LinuxEmulation/GuestFileMutation.h"
#include "Interface/Core/Runtime/GuestMemory.h"
#include "Tools/LinuxEmulation/SharedFileCodeInvalidation.h"
#include "Interface/Core/Runtime/SharedFileBacking.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdlib>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <sys/uio.h>
#include <type_traits>
#include <unistd.h>
#include <vector>

namespace FEX::HLE {
std::uint64_t WafexUnpositionedWriteStableFile(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, int StableFD,
                                                std::uint64_t Length, GuestFilePositionedWriteOperation Operation,
                                                void* Opaque);
} // namespace FEX::HLE

namespace {
// The x86 guest uses 4 KiB pages. read/write first reject counts which
// overflow ssize_t, then clamp to MAX_RW_COUNT = INT_MAX & PAGE_MASK.
constexpr uint64_t GuestPageSize = 4096;
constexpr uint64_t GuestMaxRWCount = static_cast<uint64_t>(INT_MAX) & ~(GuestPageSize - 1);
constexpr uint64_t GuestMaxSSIZE = static_cast<uint64_t>(std::numeric_limits<ssize_t>::max());
static_assert(sizeof(off_t) == sizeof(int64_t));

using BounceBuffer = FEX::HLE::GuestIOBounceBuffer;

constexpr std::size_t kThreadLocalBounceCap = 1024 * 1024;

struct ThreadLocalBounceSlot {
  std::byte* Base {};
  std::size_t Capacity {};
  std::size_t Alignment {};
  bool InUse {};

  ~ThreadLocalBounceSlot() noexcept {
    std::free(Base);
  }
};

struct ThreadLocalBounceLease {
  bool* InUseFlag {};

  ThreadLocalBounceLease() noexcept = default;
  ~ThreadLocalBounceLease() noexcept {
    if (InUseFlag != nullptr) {
      *InUseFlag = false;
    }
  }

  ThreadLocalBounceLease(const ThreadLocalBounceLease&) = delete;
  ThreadLocalBounceLease& operator=(const ThreadLocalBounceLease&) = delete;

  void Bind(bool* Flag) noexcept {
    InUseFlag = Flag;
    *InUseFlag = true;
  }
};

std::byte* TryAcquireThreadLocalBounce(std::size_t Amount, std::size_t Offset, std::size_t Alignment,
                                       ThreadLocalBounceLease& Lease) noexcept {
  if (Amount == 0 || Amount > kThreadLocalBounceCap || Offset > kThreadLocalBounceCap - Amount) {
    return nullptr;
  }
  const std::size_t RequiredSize = Amount + Offset;
  thread_local ThreadLocalBounceSlot Slot {};
  if (Slot.InUse) {
    return nullptr;
  }

  const std::size_t EffectiveAlignment = std::max<std::size_t>(Alignment, alignof(std::max_align_t));
  if (!std::has_single_bit(EffectiveAlignment) || EffectiveAlignment < sizeof(void*)) {
    return nullptr;
  }

  if (Slot.Base == nullptr || Slot.Capacity < RequiredSize || Slot.Alignment < EffectiveAlignment) {
    void* NewBase {};
    if (::posix_memalign(&NewBase, EffectiveAlignment, RequiredSize) != 0) {
      return nullptr;
    }
    std::free(Slot.Base);
    Slot.Base = static_cast<std::byte*>(NewBase);
    Slot.Capacity = RequiredSize;
    Slot.Alignment = EffectiveAlignment;
  }

  Lease.Bind(&Slot.InUse);
  return Slot.Base + Offset;
}

struct ScopedHostFD {
  explicit ScopedHostFD(int FD) noexcept
    : FD {FD} {}

  ~ScopedHostFD() noexcept {
    if (FD >= 0) {
      const int SavedErrno = errno;
      (void)::close(FD);
      errno = SavedErrno;
    }
  }

  ScopedHostFD(const ScopedHostFD&) = delete;
  ScopedHostFD& operator=(const ScopedHostFD&) = delete;

  int Get() const noexcept {
    return FD;
  }

private:
  int FD;
};

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

int HostFD(uint64_t FD) noexcept {
  return static_cast<int>(std::bit_cast<int32_t>(static_cast<uint32_t>(FD)));
}

int DuplicateHostFD(int FD) noexcept {
  int DuplicatedFD;
  do {
    errno = 0;
    DuplicatedFD = ::fcntl(FD, F_DUPFD_CLOEXEC, 0);
  } while (DuplicatedFD < 0 && errno == EINTR);
  return DuplicatedFD;
}

constexpr std::size_t kNonRegularFdModeCacheSize = 1024;
std::array<std::atomic<uint32_t>, kNonRegularFdModeCacheSize> CachedNonRegularFdModes {};

uint32_t TryGetCachedFdMode(int FD) noexcept {
  if (FD < 0 || static_cast<std::size_t>(FD) >= kNonRegularFdModeCacheSize) {
    return 0;
  }
  return CachedNonRegularFdModes[static_cast<std::size_t>(FD)].load(std::memory_order_acquire);
}

uint32_t TryGetCachedNonRegularFdMode(int FD) noexcept {
  const uint32_t Mode = TryGetCachedFdMode(FD);
  return (Mode != 0 && !S_ISREG(Mode)) ? Mode : 0;
}

void RecordFdMode(int FD, mode_t Mode) noexcept {
  if (FD < 0 || static_cast<std::size_t>(FD) >= kNonRegularFdModeCacheSize || Mode == 0) {
    return;
  }
  CachedNonRegularFdModes[static_cast<std::size_t>(FD)].store(static_cast<uint32_t>(Mode), std::memory_order_release);
}

int DuplicateWritableRegularFileFD(int FD, bool* OutDirectIO = nullptr, mode_t* OutNonRegularMode = nullptr) noexcept {
  if (OutDirectIO != nullptr) {
    *OutDirectIO = false;
  }
  if (OutNonRegularMode != nullptr) {
    *OutNonRegularMode = 0;
  }
  struct stat OriginalStatus {};
  if (FD < 0 || ::fstat(FD, &OriginalStatus) != 0) {
    return -1;
  }
  if (!S_ISREG(OriginalStatus.st_mode)) {
    if (OutNonRegularMode != nullptr) {
      *OutNonRegularMode = OriginalStatus.st_mode;
    }
    return -1;
  }

  errno = 0;
  const int OriginalFlags = ::fcntl(FD, F_GETFL);
  if (OriginalFlags < 0) {
    return -1;
  }
#ifdef O_PATH
  if ((OriginalFlags & O_PATH) != 0) {
    return -1;
  }
#endif
  if ((OriginalFlags & O_ACCMODE) == O_RDONLY) {
    return -1;
  }

  const int DuplicatedFD = DuplicateHostFD(FD);
  if (DuplicatedFD < 0) {
    return -1;
  }

  struct stat StableStatus {};
  errno = 0;
  const int StableFlags = ::fcntl(DuplicatedFD, F_GETFL);
  const bool StableFile = ::fstat(DuplicatedFD, &StableStatus) == 0 && S_ISREG(StableStatus.st_mode) &&
                          StableStatus.st_dev == OriginalStatus.st_dev && StableStatus.st_ino == OriginalStatus.st_ino;
  const bool StableWritable = StableFlags >= 0
#ifdef O_PATH
                              && (StableFlags & O_PATH) == 0
#endif
                              && (StableFlags & O_ACCMODE) != O_RDONLY;
  if (!StableFile || !StableWritable) {
    const int SavedErrno = errno;
    (void)::close(DuplicatedFD);
    errno = SavedErrno;
    return -1;
  }
  if (OutDirectIO != nullptr) {
#ifdef O_DIRECT
    *OutDirectIO = (StableFlags & O_DIRECT) != 0;
#else
    *OutDirectIO = false;
#endif
  }
  return DuplicatedFD;
}

bool GetGuestIOAmount(uint64_t Count, std::size_t& Amount) noexcept {
  if (Count > GuestMaxSSIZE) {
    return false;
  }

  Amount = static_cast<std::size_t>(Count > GuestMaxRWCount ? GuestMaxRWCount : Count);
  return true;
}

bool IsIdentityGuestMemory(FEXCore::Core::CpuStateFrame* Frame) noexcept {
  // A non-null address-space owner may be activated concurrently. Keep using
  // the bounce path for it even before permissions have been published.
  return Frame->WasmAddressSpace == nullptr;
}

bool IsValidIdentityRange(uint64_t Address, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  return Address <= UINTPTR_MAX && WafexValidateUserRange(reinterpret_cast<const void*>(static_cast<uintptr_t>(Address)), Size) == 0;
}

bool IsUnmappedGrowDownGuestRange(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size,
                                 uint32_t Protection) noexcept {
#if defined(ARCHITECTURE_wasm64) && WAFEX_SOFTWARE_MAPPINGS
  if (Frame == nullptr || Frame->WasmAddressSpace == nullptr) {
    return false;
  }

  auto* AddressSpace = Frame->WasmAddressSpace;
  uint64_t FaultAddress {};
  {
    FEXCore::CPU::WasmGuestMemoryGuard Guard;
    if (!AddressSpace->PermissionsEnabledLocked(Guard)) {
      return false;
    }

    const auto Check = AddressSpace->CheckLocked(Address, static_cast<uint64_t>(Size), Protection, Guard);
    if (Check.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::Unmapped) {
      return false;
    }
    FaultAddress = Check.Address;
  }

  // Distinguish an eligible grow-down VMA from an arbitrary unmapped hole
  // before doing the FD checks. This avoids changing the old EFAULT ordering
  // for pointers which cannot be grown at all.
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings;
  bool PermissionsEnabled = false;
  if (AddressSpace->CaptureMappings(Mappings, &PermissionsEnabled) != 0 || !PermissionsEnabled) {
    return false;
  }
  const auto Stack = std::upper_bound(Mappings.begin(), Mappings.end(), FaultAddress,
                                      [](uint64_t Value, const auto& Mapping) { return Value < Mapping.Base; });
  if (Stack == Mappings.end()) {
    return false;
  }

  return Stack->Base > FaultAddress && Stack->GrowDown && !Stack->Shared && !Stack->BusError && !Stack->FileSource &&
         FEXCore::CPU::WasmGuestAddressSpace::HasEffectiveProtection(Stack->Protection, Protection);
#else
  static_cast<void>(Frame);
  static_cast<void>(Address);
  static_cast<void>(Size);
  static_cast<void>(Protection);
  return false;
#endif
}

int ValidateFDForGrowDownIO(uint64_t GuestFD, bool IsWrite) noexcept {
  const int Descriptor = HostFD(GuestFD);
  errno = 0;
  const int FileFlags = ::fcntl(Descriptor, F_GETFL);
  if (FileFlags < 0) {
    return errno != 0 ? errno : EIO;
  }

#ifdef O_PATH
  if ((FileFlags & O_PATH) != 0) {
    return EBADF;
  }
#endif

  const int AccessMode = FileFlags & O_ACCMODE;
  if ((!IsWrite && AccessMode == O_WRONLY) || (IsWrite && AccessMode == O_RDONLY)) {
    return EBADF;
  }

  struct stat FileInfo {};
  if (::fstat(Descriptor, &FileInfo) == 0 && S_ISDIR(FileInfo.st_mode)) {
    return EISDIR;
  }
  return 0;
}

#ifdef O_DIRECT
bool IsDirectIOFile(int FD) noexcept {
  // F_DUPFD stable descriptors share this open-file-description flag. A concurrent
  // F_SETFL can still race after this snapshot; leave the flag untouched and let
  // the real file operation decide whether its buffer is suitably aligned.
  const int FileFlags = ::fcntl(FD, F_GETFL);
  if (FileFlags < 0 || (FileFlags & O_DIRECT) == 0) {
    return false;
  }

  struct stat FileInfo {};
  return ::fstat(FD, &FileInfo) == 0 && (S_ISREG(FileInfo.st_mode) || S_ISBLK(FileInfo.st_mode));
}
#endif

std::byte* AllocateBounceBuffer(std::size_t Amount, uint64_t GuestAddress, int FD, std::byte* Dummy,
                                std::byte* StackBuffer, std::size_t StackCapacity,
                                BounceBuffer& Allocation, ThreadLocalBounceLease& Lease,
                                const bool* KnownDirectIO = nullptr) noexcept {
  if (Amount == 0) {
    return Dummy;
  }

#ifdef O_DIRECT
  static const int CachedHostPageSize = []() noexcept -> int {
    const int Value = ::getpagesize();
    return Value > 0 ? Value : 0;
  }();
  const int HostPageSize = CachedHostPageSize > 0 ? CachedHostPageSize : ::getpagesize();
  if (HostPageSize > 0) {
    const std::size_t Alignment = static_cast<std::size_t>(HostPageSize);
    if (StackBuffer != nullptr && std::has_single_bit(Alignment) && Alignment >= sizeof(void*)) {
      // Match the guest's low bits even when the host page is larger than
      // the alignment of the stack buffer. Subtraction wraps modulo a page.
      const std::size_t Offset = static_cast<std::size_t>((GuestAddress - reinterpret_cast<uintptr_t>(StackBuffer)) & (Alignment - 1));
      if (Offset <= StackCapacity && Amount <= StackCapacity - Offset) {
        return StackBuffer + Offset;
      }
      // An aligned lease works for either value of O_DIRECT. Avoid a separate
      // F_GETFL on short transfers without caching mutable descriptor flags.
      // Reentry or allocation failure still uses the normal descriptor probe.
      if (KnownDirectIO == nullptr && Amount <= StackCapacity) {
        const auto PageOffset = static_cast<std::size_t>(GuestAddress & (Alignment - 1));
        if (std::byte* Reused = TryAcquireThreadLocalBounce(Amount, PageOffset, Alignment, Lease)) {
          return Reused;
        }
      }
    }
  }

  const bool DirectIO = KnownDirectIO != nullptr ? *KnownDirectIO : IsDirectIOFile(FD);
  if (DirectIO) {
    if (HostPageSize <= 0) {
      return nullptr;
    }
    const std::size_t Alignment = static_cast<std::size_t>(HostPageSize);
    if (!std::has_single_bit(Alignment) || Alignment < sizeof(void*)) {
      return nullptr;
    }

    const std::size_t Offset = static_cast<std::size_t>(GuestAddress % Alignment);
    if (Offset > std::numeric_limits<std::size_t>::max() - Amount) {
      return nullptr;
    }
    if (std::byte* Reused = TryAcquireThreadLocalBounce(Amount, Offset, Alignment, Lease)) {
      return Reused;
    }

    void* Base {};
    // The base is host-page aligned; retain the guest address's low bits
    // so O_DIRECT alignment checks see the same pointer alignment.
    const std::size_t AllocationSize = Amount + Offset;
    if (::posix_memalign(&Base, Alignment, AllocationSize) != 0) {
      return nullptr;
    }
    Allocation.reset(static_cast<std::byte*>(Base));
    return Allocation.get() + Offset;
  }
#endif

  if (StackBuffer == nullptr || Amount > StackCapacity) {
    if (std::byte* Reused = TryAcquireThreadLocalBounce(Amount, 0, alignof(std::max_align_t), Lease)) {
      return Reused;
    }
  }
  return FEX::HLE::SelectGuestIOBounceBuffer(Amount, Dummy, StackBuffer, StackCapacity, Allocation);
}

template<typename HostRead>
uint64_t GuestRead(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t Address, uint64_t Count, HostRead&& HostReadOperation,
                   bool SynchronizeRegularFileSource = true, FEX::HLE::GuestReadFileClassification* OutClassification = nullptr) {
  if (OutClassification != nullptr) {
    *OutClassification = {};
  }
  if (!Frame) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  if (Count > GuestMaxSSIZE) {
    return ErrorResult(EINVAL);
  }

  if (IsIdentityGuestMemory(Frame)) {
    if (!IsValidIdentityRange(Address, static_cast<std::size_t>(Count))) {
      return ErrorResult(EFAULT);
    }
    errno = 0;
    const ssize_t Result =
      HostReadOperation(HostFD(FD), reinterpret_cast<void*>(static_cast<uintptr_t>(Address)), static_cast<std::size_t>(Count));
    if (Result < 0) {
      const int HostError = errno;
      return ErrorResult(HostError != 0 ? HostError : EIO);
    }
    return static_cast<uint64_t>(Result);
  }

  std::size_t Amount {};
  if (!GetGuestIOAmount(Count, Amount)) {
    return ErrorResult(EINVAL);
  }
  if (Amount != 0 && (Address > UINTPTR_MAX || FEXCore::CPU::ValidateWasmCopyToGuestRange(Frame, Address, Amount) != 0)) {
    if (Address > UINTPTR_MAX ||
        !IsUnmappedGrowDownGuestRange(Frame, Address, Amount, FEXCore::CPU::WasmGuestAddressSpace::Write)) {
      return ErrorResult(EFAULT);
    }
    const int DescriptorError = ValidateFDForGrowDownIO(FD, false);
    if (DescriptorError != 0) {
      return ErrorResult(DescriptorError);
    }
    if (WafexPrepareGuestRangeForIO(Frame, Address, Amount, FEXCore::CPU::WasmGuestAddressSpace::Write) != 0) {
      return ErrorResult(EFAULT);
    }
  }

  int StableFD = -1;
  bool BorrowedStableFD = false;
  FEX::HLE::GuestReadFileClassification Classification {};
  if (SynchronizeRegularFileSource) {
    const std::uint64_t SyncResult = FEX::HLE::WafexPrepareRegularFileReadSync(
      Frame, FEX::HLE::_SyscallHandler, HostFD(FD), static_cast<std::uint64_t>(Amount), StableFD, BorrowedStableFD, &Classification);
    if (SyncResult != 0) {
      return SyncResult;
    }
    if (OutClassification != nullptr) {
      *OutClassification = Classification;
    }
  }
  ScopedHostFD StableSource {BorrowedStableFD ? -1 : StableFD};

  // No memory-map guard is held while read can block. A concurrent remap can
  // invalidate this preflight before the later copy, in which case read bytes
  // may already have been consumed when Wasm64CopyToUser reports EFAULT.
  const int ReadFD = StableFD >= 0 ? StableFD : HostFD(FD);
  if (BorrowedStableFD && FEX::HLE::WafexBorrowedReadFDIsStale(ReadFD)) {
    return ErrorResult(ESTALE);
  }

  // Use the selected stable descriptor for O_DIRECT, after the read sync has
  // established which descriptor will service the operation.
  std::byte DummyBuffer {};
  alignas(4096) std::byte StackBuffer[FEX::HLE::kGuestIOStackBounceSize];
  BounceBuffer AllocatedBuffer {nullptr};
  ThreadLocalBounceLease BounceLease {};
  std::byte* Buffer = AllocateBounceBuffer(Amount, Address, ReadFD, &DummyBuffer, StackBuffer, sizeof(StackBuffer), AllocatedBuffer,
                                           BounceLease, Classification.HasDirectIO ? &Classification.IsDirectIO : nullptr);
  if (!Buffer) {
    return ErrorResult(ENOMEM);
  }
  errno = 0;
  const ssize_t Result = HostReadOperation(ReadFD, Buffer, Amount);
  if (Result < 0) {
    const int HostError = errno;
    return ErrorResult(HostError != 0 ? HostError : EIO);
  }
  if (static_cast<uint64_t>(Result) > Amount) {
    return ErrorResult(EIO);
  }
  if (Result != 0 &&
      (Address == 0 || Address > UINTPTR_MAX || static_cast<std::size_t>(Result) > UINTPTR_MAX - Address ||
       Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(Address)), Buffer, static_cast<std::size_t>(Result)) != 0)) {
    return ErrorResult(EFAULT);
  }
  return static_cast<uint64_t>(Result);
}

template<typename HostRead>
uint64_t GuestPread(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t Address, uint64_t Count, int64_t Offset,
                    HostRead&& HostReadOperation) {
  if (!Frame) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  if (Count > GuestMaxSSIZE) {
    return ErrorResult(EINVAL);
  }

  if (IsIdentityGuestMemory(Frame)) {
    return GuestRead(Frame, FD, Address, Count, HostReadOperation, false);
  }

  std::size_t Amount {};
  if (!GetGuestIOAmount(Count, Amount)) {
    return ErrorResult(EINVAL);
  }

  struct stat FileInfo {};
  const int Descriptor = HostFD(FD);
  if (::fstat(Descriptor, &FileInfo) != 0 || !S_ISREG(FileInfo.st_mode)) {
    // Keep existing preflight and copyout behavior for non-regular files and
    // descriptors that cannot be classified by fstat.
    return GuestRead(Frame, FD, Address, Count, HostReadOperation, false);
  }

  int StableFD = -1;
  bool BorrowedStableFD = false;
  FEX::HLE::GuestReadFileClassification Classification {};
  const std::uint64_t SyncResult = FEX::HLE::WafexPreparePreadInputSync(
    Frame, FEX::HLE::_SyscallHandler, Descriptor, Offset, static_cast<std::uint64_t>(Amount), StableFD, BorrowedStableFD, &Classification,
    &FileInfo);
  if (SyncResult != 0) {
    return SyncResult;
  }
  ScopedHostFD StableSource {BorrowedStableFD ? -1 : StableFD};

  // pread does not change the open file description offset. Let it determine
  // EOF, short reads, and FD/offset errors before checking a possibly partial
  // guest output range.
  const int ReadFD = StableFD >= 0 ? StableFD : Descriptor;
  if (BorrowedStableFD && FEX::HLE::WafexBorrowedReadFDIsStale(ReadFD)) {
    return ErrorResult(ESTALE);
  }

  // Use the selected stable descriptor for O_DIRECT, after the read sync has
  // established which descriptor will service the operation.
  std::byte DummyBuffer {};
  alignas(4096) std::byte StackBuffer[FEX::HLE::kGuestIOStackBounceSize];
  BounceBuffer AllocatedBuffer {nullptr};
  ThreadLocalBounceLease BounceLease {};
  std::byte* Buffer = AllocateBounceBuffer(Amount, Address, ReadFD, &DummyBuffer, StackBuffer, sizeof(StackBuffer), AllocatedBuffer,
                                           BounceLease, Classification.HasDirectIO ? &Classification.IsDirectIO : nullptr);
  if (!Buffer) {
    return ErrorResult(ENOMEM);
  }
  errno = 0;
  const ssize_t Result = HostReadOperation(ReadFD, Buffer, Amount);
  if (Result < 0) {
    const int HostError = errno;
    return ErrorResult(HostError != 0 ? HostError : EIO);
  }
  if (static_cast<uint64_t>(Result) > Amount) {
    return ErrorResult(EIO);
  }

  const std::size_t ResultSize = static_cast<std::size_t>(Result);
  if (ResultSize > 0 && Address != 0 && Address <= UINTPTR_MAX && ResultSize <= UINTPTR_MAX - Address &&
      Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(Address)), Buffer, ResultSize) == 0) {
    return static_cast<uint64_t>(ResultSize);
  }

  std::size_t Copied = 0;
  while (Copied < ResultSize) {
    if (Address > UINT64_MAX - Copied) {
      return Copied == 0 ? ErrorResult(EFAULT) : static_cast<uint64_t>(Copied);
    }
    const uint64_t GuestAddress = Address + Copied;
    if (GuestAddress == 0 || GuestAddress > UINTPTR_MAX) {
      return Copied == 0 ? ErrorResult(EFAULT) : static_cast<uint64_t>(Copied);
    }

    const std::size_t BytesToPageEnd = GuestPageSize - (GuestAddress & (GuestPageSize - 1));
    const std::size_t Chunk = std::min(ResultSize - Copied, BytesToPageEnd);
    if (Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestAddress)), Buffer + Copied, Chunk) != 0) {
      return Copied == 0 ? ErrorResult(EFAULT) : static_cast<uint64_t>(Copied);
    }
    Copied += Chunk;
  }

  return static_cast<uint64_t>(Copied);
}

template<typename HostWrite>
uint64_t GuestWrite(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t Address, uint64_t Count, HostWrite&& HostWriteOperation,
                    const struct stat* PreStatus = nullptr) {
  if (!Frame) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  if (Count > GuestMaxSSIZE) {
    return ErrorResult(EINVAL);
  }

  if (IsIdentityGuestMemory(Frame)) {
    if (!IsValidIdentityRange(Address, static_cast<std::size_t>(Count))) {
      return ErrorResult(EFAULT);
    }
    errno = 0;
    const ssize_t Result =
      HostWriteOperation(HostFD(FD), reinterpret_cast<const void*>(static_cast<uintptr_t>(Address)), static_cast<std::size_t>(Count));
    if (Result < 0) {
      const int HostError = errno;
      return ErrorResult(HostError != 0 ? HostError : EIO);
    }
    return static_cast<uint64_t>(Result);
  }

  std::size_t Amount {};
  if (!GetGuestIOAmount(Count, Amount)) {
    return ErrorResult(EINVAL);
  }
  alignas(4096) std::byte StackBuffer[FEX::HLE::kGuestIOStackBounceSize];
  bool CopiedToStack = false;
  if (Amount != 0) {
    if (Amount <= sizeof(StackBuffer) && Address != 0 && Address <= UINTPTR_MAX && Amount <= UINTPTR_MAX - Address &&
        Wasm64CopyFromUser(StackBuffer, reinterpret_cast<const void*>(static_cast<uintptr_t>(Address)), Amount) == 0) {
      CopiedToStack = true;
    } else if (Address == 0 || Address > UINTPTR_MAX || Amount > UINTPTR_MAX - Address ||
               FEXCore::CPU::ValidateWasmCopyFromGuestRange(Frame, Address, Amount) != 0) {
      if (Address > UINTPTR_MAX ||
          !IsUnmappedGrowDownGuestRange(Frame, Address, Amount, FEXCore::CPU::WasmGuestAddressSpace::Read)) {
        return ErrorResult(EFAULT);
      }
      const int DescriptorError = ValidateFDForGrowDownIO(FD, true);
      if (DescriptorError != 0) {
        return ErrorResult(DescriptorError);
      }
      if (WafexPrepareGuestRangeForIO(Frame, Address, Amount, FEXCore::CPU::WasmGuestAddressSpace::Read) != 0) {
        return ErrorResult(EFAULT);
      }
    }
  }

  const int Descriptor = HostFD(FD);
  // Resolve the regular-file duplicate before choosing the bounce-buffer
  // alignment so the allocator sees the descriptor used by the write.
  const bool PreStatusNonRegular = PreStatus != nullptr && !S_ISREG(PreStatus->st_mode);
  bool HasKnownDirectIO = PreStatusNonRegular && !FEX::HLE::ShouldProbeDirectIOForMode(PreStatus->st_mode);
  bool KnownDirectIO = false;
  int DuplicatedFD = -1;
  if (!PreStatusNonRegular && Amount != 0 && Frame->WasmAddressSpace != nullptr) {
    bool NeedRegularFileSync = true;
    if (FEX::HLE::WasmAuxiliaryFileMappingScope::Current() == nullptr) {
      struct stat Status {};
      if (::fstat(Descriptor, &Status) == 0) {
        if (!S_ISREG(Status.st_mode)) {
          RecordFdMode(Descriptor, Status.st_mode);
          if (!FEX::HLE::ShouldProbeDirectIOForMode(Status.st_mode)) {
            HasKnownDirectIO = true;
            KnownDirectIO = false;
          }
          NeedRegularFileSync = false;
        } else {
          FEXCore::CPU::WasmGuestMemoryGuard Guard;
          if (!Frame->WasmAddressSpace->HasRegularFileMappingForInodeLocked(static_cast<uint64_t>(Status.st_dev),
                                                                           static_cast<uint64_t>(Status.st_ino), Guard)) {
            NeedRegularFileSync = false;
          }
        }
      }
    }
    if (NeedRegularFileSync) {
      bool DuplicatedDirectIO = false;
      mode_t NonRegularMode = 0;
      DuplicatedFD = DuplicateWritableRegularFileFD(Descriptor, &DuplicatedDirectIO, &NonRegularMode);
      if (DuplicatedFD >= 0) {
        HasKnownDirectIO = true;
        KnownDirectIO = DuplicatedDirectIO;
      } else if (NonRegularMode != 0) {
        RecordFdMode(Descriptor, NonRegularMode);
        if (!FEX::HLE::ShouldProbeDirectIOForMode(NonRegularMode)) {
          HasKnownDirectIO = true;
          KnownDirectIO = false;
        }
      }
    }
  }
  ScopedHostFD StableFD {DuplicatedFD};
  const int WriteFD = DuplicatedFD >= 0 ? DuplicatedFD : Descriptor;

  std::byte DummyBuffer {};
  BounceBuffer AllocatedBuffer {nullptr};
  ThreadLocalBounceLease BounceLease {};
  std::byte* Buffer = AllocateBounceBuffer(Amount, Address, WriteFD, &DummyBuffer, StackBuffer, sizeof(StackBuffer), AllocatedBuffer,
                                           BounceLease, HasKnownDirectIO ? &KnownDirectIO : nullptr);
  if (!Buffer) {
    return ErrorResult(ENOMEM);
  }
  if (Amount != 0) {
    if (CopiedToStack) {
      if (Buffer != StackBuffer) {
        std::memmove(Buffer, StackBuffer, Amount);
      }
    } else if (Address == 0 || Address > UINTPTR_MAX || Amount > UINTPTR_MAX - Address ||
               Wasm64CopyFromUser(Buffer, reinterpret_cast<const void*>(static_cast<uintptr_t>(Address)), Amount) != 0) {
      return ErrorResult(EFAULT);
    }
  }

  if (DuplicatedFD >= 0) {
    auto* Handler = FEX::HLE::_SyscallHandler;
    if (Handler != nullptr && Frame->Thread != nullptr) {
      struct WriteContext {
        std::remove_reference_t<HostWrite>* HostOperation;
        const std::byte* Buffer;
        std::size_t Amount;
      } Context {&HostWriteOperation, Buffer, Amount};
      const auto InvokeWrite = [](int StableDescriptor, void* Opaque) noexcept -> ssize_t {
        auto* Context = static_cast<WriteContext*>(Opaque);
        return (*Context->HostOperation)(StableDescriptor, Context->Buffer, Context->Amount);
      };
      return FEX::HLE::WafexUnpositionedWriteStableFile(Frame, Handler, StableFD.Get(), Amount, InvokeWrite, &Context);
    }

    errno = 0;
    const ssize_t StableResult = HostWriteOperation(StableFD.Get(), Buffer, Amount);
    if (StableResult < 0) {
      return ErrorResult(errno != 0 ? errno : EIO);
    }
    if (static_cast<uint64_t>(StableResult) > Amount) {
      return ErrorResult(EIO);
    }
    return static_cast<uint64_t>(StableResult);
  }

  errno = 0;
  const ssize_t Result = HostWriteOperation(Descriptor, Buffer, Amount);
  if (Result < 0) {
    return ErrorResult(errno != 0 ? errno : EIO);
  }
  if (static_cast<uint64_t>(Result) > Amount) {
    return ErrorResult(EIO);
  }
  return static_cast<uint64_t>(Result);
}

template<typename HostWrite>
uint64_t GuestPwrite(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t Address, uint64_t Count, int64_t Offset,
                     HostWrite&& HostWriteOperation) {
  if (!Frame) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  if (Count > GuestMaxSSIZE) {
    return ErrorResult(EINVAL);
  }

  if (IsIdentityGuestMemory(Frame)) {
    return GuestWrite(Frame, FD, Address, Count, HostWriteOperation);
  }

  std::size_t Amount {};
  if (!GetGuestIOAmount(Count, Amount)) {
    return ErrorResult(EINVAL);
  }
  if (Amount == 0) {
    std::byte DummyBuffer {};
    errno = 0;
    const ssize_t Result = HostWriteOperation(HostFD(FD), &DummyBuffer, 0);
    if (Result < 0) {
      const int HostError = errno;
      return ErrorResult(HostError != 0 ? HostError : EIO);
    }
    return Result == 0 ? 0 : ErrorResult(EIO);
  }

  const int GuestDescriptor = HostFD(FD);
  const bool BorrowOriginalFD = FEX::HLE::WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(GuestDescriptor);
  if (!BorrowOriginalFD) {
    struct stat PreStatus {};
    if (::fstat(GuestDescriptor, &PreStatus) == 0 && !S_ISREG(PreStatus.st_mode)) {
      return GuestWrite(Frame, FD, Address, Count, HostWriteOperation);
    }
  }
  int DuplicatedFD = -1;
  int StableDescriptor = GuestDescriptor;
  if (!BorrowOriginalFD) {
    DuplicatedFD = DuplicateHostFD(GuestDescriptor);
    if (DuplicatedFD < 0) {
      return ErrorResult(errno != 0 ? errno : EIO);
    }
    StableDescriptor = DuplicatedFD;
  }
  ScopedHostFD StableFD {DuplicatedFD};

  struct stat FileInfo {};
  errno = 0;
  if (::fstat(StableDescriptor, &FileInfo) != 0) {
    return ErrorResult(errno != 0 ? errno : EIO);
  }
  if (BorrowOriginalFD && !FEX::HLE::WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(GuestDescriptor)) {
    return ErrorResult(ESTALE);
  }
  if (!S_ISREG(FileInfo.st_mode)) {
    if (BorrowOriginalFD) {
      return ErrorResult(ESTALE);
    }
    // Do not hold the VMA mutex over a potentially long non-regular write.
    return GuestWrite(Frame, static_cast<uint64_t>(StableDescriptor), Address, Count, HostWriteOperation);
  }

  alignas(4096) std::byte StackBuffer[FEX::HLE::kGuestIOStackBounceSize];
  bool CopiedToStack = false;
  if (Amount != 0) {
    if (Amount <= sizeof(StackBuffer)) {
      if (Address == 0 || Address > UINTPTR_MAX || Amount > UINTPTR_MAX - Address ||
          Wasm64CopyFromUser(StackBuffer, reinterpret_cast<const void*>(static_cast<uintptr_t>(Address)), Amount) != 0) {
        return ErrorResult(EFAULT);
      }
      CopiedToStack = true;
    } else if (Address == 0 || Address > UINTPTR_MAX || Amount > UINTPTR_MAX - Address ||
               FEXCore::CPU::ValidateWasmCopyFromGuestRange(Frame, Address, Amount) != 0) {
      return ErrorResult(EFAULT);
    }
  }

  std::byte DummyBuffer {};
  BounceBuffer AllocatedBuffer {nullptr};
  ThreadLocalBounceLease BounceLease {};
  std::byte* Buffer =
    AllocateBounceBuffer(Amount, Address, StableDescriptor, &DummyBuffer, StackBuffer, sizeof(StackBuffer), AllocatedBuffer, BounceLease);
  if (!Buffer) {
    return ErrorResult(ENOMEM);
  }
  if (CopiedToStack) {
    if (Buffer != StackBuffer) {
      std::memmove(Buffer, StackBuffer, Amount);
    }
  } else if (Wasm64CopyFromUser(Buffer, reinterpret_cast<const void*>(static_cast<uintptr_t>(Address)), Amount) != 0) {
    return ErrorResult(EFAULT);
  }
  if (BorrowOriginalFD && !FEX::HLE::WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(GuestDescriptor)) {
    return ErrorResult(ESTALE);
  }

  auto* Handler = FEX::HLE::_SyscallHandler;
  if (Handler == nullptr) {
    return ErrorResult(EIO);
  }

  struct WriteContext {
    std::remove_reference_t<HostWrite>* HostOperation;
    const std::byte* Buffer;
    std::size_t Amount;
    bool BorrowOriginalFD;
  } Context {&HostWriteOperation, Buffer, Amount, BorrowOriginalFD};
  const auto InvokeWrite = [](int HostFDValue, void* Opaque) noexcept -> ssize_t {
    auto* Context = static_cast<WriteContext*>(Opaque);
    if (Context->BorrowOriginalFD && !FEX::HLE::WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(HostFDValue)) {
      errno = ESTALE;
      return -1;
    }
    return (*Context->HostOperation)(HostFDValue, Context->Buffer, Context->Amount);
  };
  const FEX::HLE::GuestFilePositionedWrite Write {
    Offset >= 0 ? static_cast<std::uint64_t>(Offset) : 0, Amount, std::span<const std::byte> {Buffer, Amount}, Offset >= 0,
    false, false,
  };
  return FEX::HLE::WafexPositionedWriteStableFile(Frame, Handler, StableDescriptor, Write, InvokeWrite, &Context);
}
bool MayHaveSharedFileMappings(FEXCore::Core::CpuStateFrame* Frame) noexcept {
#if defined(ARCHITECTURE_wasm64) && WAFEX_SOFTWARE_MAPPINGS
  if (Frame == nullptr || Frame->WasmAddressSpace == nullptr) {
    return false;
  }
  return Frame->WasmAddressSpace->PermissionsEnabledFast() &&
         Frame->WasmAddressSpace->HasSharedFileMappingsFast();
#else
  static_cast<void>(Frame);
  return false;
#endif
}
bool NeedsSharedWriteSyncForIpcSend(FEXCore::Core::CpuStateFrame* Frame) noexcept {
#if defined(ARCHITECTURE_wasm64) && WAFEX_SOFTWARE_MAPPINGS
  if (Frame == nullptr || Frame->WasmAddressSpace == nullptr) {
    return false;
  }
  auto& AddressSpace = *Frame->WasmAddressSpace;
  return AddressSpace.PermissionsEnabledFast() &&
         AddressSpace.HasSharedFileMappingsFast() &&
         (AddressSpace.HasDirtySharedFileChunksFast() || AddressSpace.HasWritableAuxiliaryBackingsFast());
#else
  static_cast<void>(Frame);
  return false;
#endif
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY void WafexInvalidateFdModeCache(int FD) noexcept {
  if (FD >= 0 && static_cast<std::size_t>(FD) < kNonRegularFdModeCacheSize) {
    CachedNonRegularFdModes[static_cast<std::size_t>(FD)].store(0, std::memory_order_release);
  }
}

extern "C" FEX_DEFAULT_VISIBILITY void WafexClearFdModeCache() noexcept {
  for (auto& Slot : CachedNonRegularFdModes) {
    Slot.store(0, std::memory_order_release);
  }
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestRead(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t Buffer, uint64_t Count) {
  const int Descriptor = HostFD(FD);
  const uint32_t RawMode = TryGetCachedFdMode(Descriptor);
  const uint32_t CachedMode = (RawMode != 0 && !S_ISREG(RawMode)) ? RawMode : 0;
  FEX::HLE::GuestReadFileClassification Classification {};
  const uint64_t Res = GuestRead(
    Frame, FD, Buffer, Count,
    [](int HostFDValue, void* HostBuffer, std::size_t Amount) { return ::read(HostFDValue, HostBuffer, Amount); },
    CachedMode == 0, CachedMode == 0 ? &Classification : nullptr);
  if (Res == ErrorResult(EBADF) && RawMode != 0) {
    WafexInvalidateFdModeCache(Descriptor);
  }
  uint32_t KnownMode = RawMode;
  if (KnownMode == 0 && Classification.HasMode) {
    RecordFdMode(Descriptor, Classification.Mode);
    KnownMode = static_cast<uint32_t>(Classification.Mode);
  } else if (KnownMode == 0 && static_cast<int64_t>(Res) >= 0) {
    struct stat St {};
    if (::fstat(Descriptor, &St) == 0) {
      RecordFdMode(Descriptor, St.st_mode);
      KnownMode = static_cast<uint32_t>(St.st_mode);
    }
  }
  if (static_cast<int64_t>(Res) >= 0 && Count != 0 && MayHaveSharedFileMappings(Frame)) {
    bool IsIpcFD = false;
    if (KnownMode != 0) {
      IsIpcFD = FEX::HLE::IsGuestIpcMode(static_cast<mode_t>(KnownMode));
    } else {
      struct stat St {};
      if (::fstat(Descriptor, &St) == 0) {
        RecordFdMode(Descriptor, St.st_mode);
        IsIpcFD = FEX::HLE::IsGuestIpcMode(St.st_mode);
      }
    }
    if (IsIpcFD) {
      WafexRefreshSharedMappingsAfterIpcRecv(Frame);
    }
  }
  return Res;
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestWrite(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t Buffer, uint64_t Count) {
  const int Descriptor = HostFD(FD);
  const uint32_t RawMode = TryGetCachedFdMode(Descriptor);
  const uint32_t CachedMode = (RawMode != 0 && !S_ISREG(RawMode)) ? RawMode : 0;
  struct stat St {};
  bool HavePreStatus = false;
  if (CachedMode != 0) {
    St.st_mode = static_cast<mode_t>(CachedMode);
    HavePreStatus = true;
    if (Count != 0 && NeedsSharedWriteSyncForIpcSend(Frame) && FEX::HLE::IsGuestIpcMode(St.st_mode)) {
      WafexSyncSharedMappingsForIpcSend(Frame);
    }
  } else if (Count != 0 && NeedsSharedWriteSyncForIpcSend(Frame) && ::fstat(Descriptor, &St) == 0) {
    HavePreStatus = true;
    RecordFdMode(Descriptor, St.st_mode);
    if (FEX::HLE::IsGuestIpcMode(St.st_mode)) {
      WafexSyncSharedMappingsForIpcSend(Frame);
    }
  }
  const uint64_t Res = GuestWrite(
    Frame, FD, Buffer, Count,
    [](int HostFDValue, const void* HostBuffer, std::size_t Amount) { return ::write(HostFDValue, HostBuffer, Amount); },
    HavePreStatus ? &St : nullptr);
  if (Res == ErrorResult(EBADF) && RawMode != 0) {
    WafexInvalidateFdModeCache(Descriptor);
  } else if (RawMode == 0 && !HavePreStatus && static_cast<int64_t>(Res) >= 0 && ::fstat(Descriptor, &St) == 0) {
    RecordFdMode(Descriptor, St.st_mode);
  }
  return Res;
}

extern "C" FEX_DEFAULT_VISIBILITY uint32_t WafexGetFastNonRegularFdMode(FEXCore::Core::CpuStateFrame* Frame, int FD) noexcept {
  if (MayHaveSharedFileMappings(Frame)) {
    return 0;
  }
  return TryGetCachedNonRegularFdMode(FD);
}

FEX_DEFAULT_VISIBILITY std::atomic<uint32_t>* WafexGetFdModeCacheTable() noexcept {
  return CachedNonRegularFdModes.data();
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestPread(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t Buffer,
                                                             uint64_t Count, int64_t Offset) {
  return GuestPread(Frame, FD, Buffer, Count, Offset, [Offset](int HostFDValue, void* HostBuffer, std::size_t Amount) {
    return ::pread64(HostFDValue, HostBuffer, Amount, static_cast<off64_t>(Offset));
  });
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestPwrite(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t Buffer,
                                                              uint64_t Count, int64_t Offset) {
  return GuestPwrite(Frame, FD, Buffer, Count, Offset, [Offset](int HostFDValue, const void* HostBuffer, std::size_t Amount) {
    return ::pwrite64(HostFDValue, HostBuffer, Amount, static_cast<off64_t>(Offset));
  });
}
