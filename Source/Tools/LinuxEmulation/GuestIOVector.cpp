// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "Tools/LinuxEmulation/GuestIOVector.h"
#include "wafex/GuestIOBounce.h"
#include "wafex/GuestIOVectorValidation.h"

#include "Tools/LinuxEmulation/AuxiliaryFileMappingScope.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Tools/LinuxEmulation/GuestFileReadSync.h"
#include "Tools/LinuxEmulation/GuestFileMutation.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include "LinuxSyscalls/Syscalls.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <fcntl.h>
#include <unistd.h>

namespace FEX::HLE {
std::uint64_t WafexUnpositionedWriteStableFile(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, int StableFD,
                                                std::uint64_t Length, GuestFilePositionedWriteOperation Operation,
                                                void* Opaque);
} // namespace FEX::HLE

namespace {
constexpr uint32_t GuestIovMax = IOV_MAX;
static_assert(GuestIovMax == 1024, "guest vector I/O follows Linux UIO_MAXIOV");
constexpr uint64_t GuestPageSize = 4096;
constexpr uint64_t GuestMaxRWCount = static_cast<uint64_t>(INT_MAX) & ~(GuestPageSize - 1);
constexpr uint32_t RWFAppendFlag = 1U << 4;
constexpr uint32_t RWFNoAppendFlag = 1U << 5;
static_assert(sizeof(off_t) == sizeof(int64_t), "positioned guest vector I/O requires 64-bit host off_t");

struct GuestIOVectorEntry {
  uint64_t Base;
  std::size_t SelectedLength;
};

template<typename T>
struct FreeAllocation {
  void operator()(T* Allocation) const noexcept {
    std::free(Allocation);
  }
};

template<typename T>
using MallocAllocation = std::unique_ptr<T, FreeAllocation<T>>;

using RawGuestDescriptors = MallocAllocation<std::byte>;
using GuestEntries = MallocAllocation<GuestIOVectorEntry>;
using HostIOVectors = MallocAllocation<iovec>;
using PayloadBuffer = MallocAllocation<std::byte>;

struct ScopedHostFD {
  explicit ScopedHostFD(int FD) noexcept
    : FD {FD} {}

  ~ScopedHostFD() noexcept {
    const int SavedErrno = errno;
    if (FD >= 0) {
      (void)::close(FD);
    }
    errno = SavedErrno;
  }

  ScopedHostFD(const ScopedHostFD&) = delete;
  ScopedHostFD& operator=(const ScopedHostFD&) = delete;

  [[nodiscard]] int Get() const noexcept {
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

int DuplicateWritableRegularFileFD(int FD, std::optional<bool>* OutKnownDirectIO = nullptr) noexcept {
  struct stat OriginalStatus {};
  if (FD < 0 || ::fstat(FD, &OriginalStatus) != 0) {
    return -1;
  }
  if (!S_ISREG(OriginalStatus.st_mode)) {
    if (OutKnownDirectIO != nullptr && !FEX::HLE::ShouldProbeDirectIOForMode(OriginalStatus.st_mode)) {
      *OutKnownDirectIO = false;
    }
    return -1;
  }

  errno = 0;
  const int OriginalFlags = ::fcntl(FD, F_GETFL);
  if (OriginalFlags < 0) {
    return -1;
  }
  if (OutKnownDirectIO != nullptr) {
    *OutKnownDirectIO = (OriginalFlags & O_DIRECT) != 0;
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
  return DuplicatedFD;
}

ssize_t HostVectorIO(int FD, iovec* Vectors, int Count, bool IsRead, bool IsPositioned, int64_t Offset,
                     bool IsV2, uint32_t Flags) {
  if (IsV2) {
    const long SyscallNumber = IsRead ? SYS_preadv2 : SYS_pwritev2;
    const unsigned long PositionLow = static_cast<unsigned long>(std::bit_cast<uint64_t>(Offset));
    // The Linux 64-bit syscall ABI forms the signed 64-bit position from
    // pos_l/pos_h. Keep pos_h zero and pass -1 in pos_l unchanged so the
    // kernel selects the current file position for preadv2/pwritev2.
    errno = 0;
    return static_cast<ssize_t>(::syscall(SyscallNumber, static_cast<long>(FD),
                                          static_cast<long>(reinterpret_cast<uintptr_t>(Vectors)),
                                          static_cast<unsigned long>(Count), PositionLow, 0UL,
                                          static_cast<unsigned long>(Flags)));
  }
  errno = 0;
  if (!IsPositioned) {
    return IsRead ? ::readv(FD, Vectors, Count) : ::writev(FD, Vectors, Count);
  }
  const off_t HostOffset = static_cast<off_t>(Offset);
  return IsRead ? ::preadv(FD, Vectors, Count, HostOffset) : ::pwritev(FD, Vectors, Count, HostOffset);
}

struct DirectIOLayout {
  PayloadBuffer Buffer {nullptr};
  std::array<iovec, FEX::HLE::kGuestIOVectorStackCount> StackVectors {};
  HostIOVectors Vectors {nullptr};
  iovec* VectorsPtr {};
  bool Active {};
};

bool IsDirectIORegularOrBlockFD(int FD) noexcept {
  const int SavedErrno = errno;
  bool IsDirectIOFile {};
  int Flags;
  do {
    errno = 0;
    Flags = ::fcntl(FD, F_GETFL);
  } while (Flags < 0 && errno == EINTR);
  if (Flags >= 0 && (Flags & O_DIRECT) != 0) {
    struct stat Status {};
    int Result;
    do {
      errno = 0;
      Result = ::fstat(FD, &Status);
    } while (Result < 0 && errno == EINTR);
    IsDirectIOFile = Result == 0 && (S_ISREG(Status.st_mode) || S_ISBLK(Status.st_mode));
  }
  errno = SavedErrno;
  return IsDirectIOFile;
}

std::size_t PaddingForLowBits(std::size_t CurrentLowBits, std::size_t DesiredLowBits,
                              std::size_t Alignment) noexcept {
  return DesiredLowBits >= CurrentLowBits ? DesiredLowBits - CurrentLowBits
                                          : Alignment - (CurrentLowBits - DesiredLowBits);
}

std::size_t HostPageAlignment() noexcept {
  static const long PageSize = ::sysconf(_SC_PAGESIZE);
  if (PageSize <= 0) {
    return 0;
  }
  const auto Alignment = static_cast<std::size_t>(PageSize);
  if (!std::has_single_bit(Alignment) || Alignment < sizeof(void*) || Alignment % sizeof(void*) != 0) {
    return 0;
  }
  return Alignment;
}

int PrepareDirectIOLayout(int FD, const GuestIOVectorEntry* Entries, const iovec* DenseVectors, uint32_t VectorCount,
                          uint64_t SelectedTotal, std::byte* DensePayload, bool IsRead,
                          DirectIOLayout& Layout, const bool* KnownDirectIO = nullptr,
                          bool StackLayoutAlreadyAligned = false) noexcept {
  if (SelectedTotal == 0 || StackLayoutAlreadyAligned ||
      !(KnownDirectIO != nullptr ? *KnownDirectIO : IsDirectIORegularOrBlockFD(FD))) {
    return 0;
  }

  // Keep DensePayload packed for mapped-file synchronization. Only the
  // actual O_DIRECT syscall uses this page-aligned slab with each vector's
  // original guest-address low bits.
  const std::size_t Alignment = HostPageAlignment();
  if (Alignment == 0) {
    return -EIO;
  }

  std::size_t LayoutSize {};
  for (uint32_t Index = 0; Index < VectorCount; ++Index) {
    const std::size_t Length = DenseVectors[Index].iov_len;
    if (Length == 0) {
      continue;
    }
    const std::size_t DesiredLowBits = static_cast<std::size_t>(Entries[Index].Base % Alignment);
    const std::size_t CurrentLowBits = LayoutSize % Alignment;
    const std::size_t Padding = PaddingForLowBits(CurrentLowBits, DesiredLowBits, Alignment);
    if (Padding > std::numeric_limits<std::size_t>::max() - LayoutSize) {
      return -EOVERFLOW;
    }
    LayoutSize += Padding;
    if (Length > std::numeric_limits<std::size_t>::max() - LayoutSize) {
      return -EOVERFLOW;
    }
    LayoutSize += Length;
  }
  if (LayoutSize == 0) {
    return -EIO;
  }

  if (VectorCount <= Layout.StackVectors.size()) {
    Layout.VectorsPtr = Layout.StackVectors.data();
  } else {
    Layout.Vectors.reset(static_cast<iovec*>(std::malloc(static_cast<std::size_t>(VectorCount) * sizeof(iovec))));
    Layout.VectorsPtr = Layout.Vectors.get();
  }
  if (!Layout.VectorsPtr) {
    return -ENOMEM;
  }
  void* AlignedAllocation {};
  const int AllocationError = ::posix_memalign(&AlignedAllocation, Alignment, LayoutSize);
  if (AllocationError != 0) {
    return -AllocationError;
  }
  Layout.Buffer.reset(static_cast<std::byte*>(AlignedAllocation));

  std::size_t LayoutOffset {};
  std::size_t DenseOffset {};
  for (uint32_t Index = 0; Index < VectorCount; ++Index) {
    const std::size_t Length = DenseVectors[Index].iov_len;
    if (Length == 0) {
      Layout.VectorsPtr[Index] = {Layout.Buffer.get(), 0};
      continue;
    }
    const std::size_t DesiredLowBits = static_cast<std::size_t>(Entries[Index].Base % Alignment);
    const std::size_t CurrentLowBits = LayoutOffset % Alignment;
    const std::size_t Padding = PaddingForLowBits(CurrentLowBits, DesiredLowBits, Alignment);
    LayoutOffset += Padding;
    std::byte* const AlignedVectorBase = Layout.Buffer.get() + LayoutOffset;
    Layout.VectorsPtr[Index] = {AlignedVectorBase, Length};
    if (!IsRead) {
      std::memcpy(AlignedVectorBase, DensePayload + DenseOffset, Length);
    }
    LayoutOffset += Length;
    DenseOffset += Length;
  }
  if (LayoutOffset != LayoutSize || DenseOffset != SelectedTotal) {
    return -EIO;
  }
  Layout.Active = true;
  return 0;
}

void CopyDirectIOReadToDense(const DirectIOLayout& Layout, iovec* DenseVectors, uint32_t VectorCount,
                             uint64_t HostResult) noexcept {
  uint64_t BytesRemaining = HostResult;
  for (uint32_t Index = 0; Index < VectorCount && BytesRemaining != 0; ++Index) {
    const std::size_t Length = static_cast<std::size_t>(
      std::min<uint64_t>(BytesRemaining, DenseVectors[Index].iov_len));
    if (Length != 0) {
      std::memcpy(DenseVectors[Index].iov_base, Layout.VectorsPtr[Index].iov_base, Length);
      BytesRemaining -= Length;
    }
  }
}

uint64_t GuestVectorPwrite(FEXCore::Core::CpuStateFrame* Frame, int HostDescriptor, const GuestIOVectorEntry* Entries,
                           iovec* HostVectors,
                           uint32_t VectorCount, uint64_t SelectedTotal, std::byte* Payload, bool IsPositioned,
                           int64_t Offset, bool IsV2, uint32_t Flags, bool StackLayoutAlreadyAligned) {
  iovec CoalescedVector {Payload, static_cast<std::size_t>(SelectedTotal)};
  std::optional<bool> KnownDirectIO;
  const auto PrepareCallVectors = [&](int CallFD, DirectIOLayout& DirectLayout, iovec*& CallVectors,
                                      int& CallCount, const std::optional<bool>& KnownDirect) noexcept {
    const int Result = PrepareDirectIOLayout(CallFD, Entries, HostVectors, VectorCount, SelectedTotal, Payload,
                                             false, DirectLayout, KnownDirect.has_value() ? &*KnownDirect : nullptr,
                                             StackLayoutAlreadyAligned);
    if (Result == 0) {
      FEX::HLE::SelectCoalescedWriteVectors(DirectLayout.Active, static_cast<std::size_t>(SelectedTotal),
                                            DirectLayout.VectorsPtr, HostVectors, static_cast<int>(VectorCount),
                                            &CoalescedVector, CallVectors, CallCount);
    }
    return Result;
  };

  const bool HasKnownUnpositionedFlags = !IsV2 || Flags == 0 || Flags == RWFAppendFlag || Flags == RWFNoAppendFlag;
  const bool IsCurrentPositionWrite = !IsPositioned || (IsV2 && Offset == -1);
  const bool IsAppendWrite = IsV2 && Flags == RWFAppendFlag;
  const bool CanSynchronizeUnpositionedWrite = SelectedTotal != 0 && Frame->WasmAddressSpace != nullptr &&
                                               HasKnownUnpositionedFlags && (IsCurrentPositionWrite || IsAppendWrite);
  if (CanSynchronizeUnpositionedWrite) {
    const int DuplicatedFD = DuplicateWritableRegularFileFD(HostDescriptor, &KnownDirectIO);
    if (DuplicatedFD >= 0) {
      ScopedHostFD StableFD {DuplicatedFD};
      DirectIOLayout DirectLayout;
      iovec* CallVectors {};
      int CallCount {};
      if (const int Result = PrepareCallVectors(StableFD.Get(), DirectLayout, CallVectors, CallCount, KnownDirectIO); Result != 0) {
        return ErrorResult(-Result);
      }
      auto* Handler = FEX::HLE::_SyscallHandler;
      if (Handler != nullptr && Frame->Thread != nullptr) {
        struct VectorWriteContext {
          iovec* Vectors;
          int Count;
          bool IsPositioned;
          int64_t Offset;
          bool IsV2;
          uint32_t Flags;
        } Context {CallVectors, CallCount, IsPositioned, Offset, IsV2, Flags};
        const auto InvokeWrite = [](int StableDescriptor, void* Opaque) noexcept -> ssize_t {
          auto* Context = static_cast<VectorWriteContext*>(Opaque);
          return HostVectorIO(StableDescriptor, Context->Vectors, Context->Count, false, Context->IsPositioned,
                              Context->Offset, Context->IsV2, Context->Flags);
        };
        return FEX::HLE::WafexUnpositionedWriteStableFile(Frame, Handler, StableFD.Get(), SelectedTotal, InvokeWrite,
                                                            &Context);
      }

      errno = 0;
      const ssize_t Result = HostVectorIO(StableFD.Get(), CallVectors, CallCount, false, IsPositioned,
                                          Offset, IsV2, Flags);
      if (Result < 0) {
        const int HostError = errno;
        return ErrorResult(HostError == 0 ? EIO : HostError);
      }
      return static_cast<uint64_t>(Result) <= SelectedTotal ? static_cast<uint64_t>(Result) : ErrorResult(EIO);
    }
  }

  // Unknown-position writes without a safe staging/flag profile and
  // zero-byte transfers retain the original single host operation.
  if (!IsPositioned || Offset < 0 || SelectedTotal == 0 || (IsV2 && (Flags & RWFAppendFlag) != 0) ||
      Frame->WasmAddressSpace == nullptr) {
    DirectIOLayout DirectLayout;
    iovec* CallVectors {};
    int CallCount {};
    if (const int Result = PrepareCallVectors(HostDescriptor, DirectLayout, CallVectors, CallCount, KnownDirectIO); Result != 0) {
      return ErrorResult(-Result);
    }
    errno = 0;
    const ssize_t Result = HostVectorIO(HostDescriptor, CallVectors, CallCount, false, IsPositioned,
                                        Offset, IsV2, Flags);
    if (Result < 0) {
      const int HostError = errno;
      return ErrorResult(HostError == 0 ? EIO : HostError);
    }
    return static_cast<uint64_t>(Result) <= SelectedTotal ? static_cast<uint64_t>(Result) : ErrorResult(EIO);
  }

  // Closing a temporary duplicate would discard the process's POSIX locks
  // on this inode. The trusted writable mapping scope keeps the original fd.
  const bool BorrowOriginalFD = FEX::HLE::WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(HostDescriptor);
  if (!BorrowOriginalFD) {
    struct stat PreStatus {};
    if (::fstat(HostDescriptor, &PreStatus) == 0 && !S_ISREG(PreStatus.st_mode)) {
      if (!FEX::HLE::ShouldProbeDirectIOForMode(PreStatus.st_mode)) {
        KnownDirectIO = false;
      }
      DirectIOLayout DirectLayout;
      iovec* CallVectors {};
      int CallCount {};
      if (const int Result = PrepareCallVectors(HostDescriptor, DirectLayout, CallVectors, CallCount, KnownDirectIO); Result != 0) {
        return ErrorResult(-Result);
      }
      errno = 0;
      const ssize_t Result = HostVectorIO(HostDescriptor, CallVectors, CallCount, false, IsPositioned,
                                          Offset, IsV2, Flags);
      if (Result < 0) {
        const int HostError = errno;
        return ErrorResult(HostError == 0 ? EIO : HostError);
      }
      return static_cast<uint64_t>(Result) <= SelectedTotal ? static_cast<uint64_t>(Result) : ErrorResult(EIO);
    }
  }
  int DuplicatedFD = -1;
  int StableDescriptor = HostDescriptor;
  if (!BorrowOriginalFD) {
    DuplicatedFD = DuplicateHostFD(HostDescriptor);
    if (DuplicatedFD < 0) {
      const int HostError = errno;
      return ErrorResult(HostError == 0 ? EIO : HostError);
    }
    StableDescriptor = DuplicatedFD;
  }
  ScopedHostFD StableFD {DuplicatedFD};

  struct stat FileInfo {};
  errno = 0;
  if (::fstat(StableDescriptor, &FileInfo) != 0) {
    if (BorrowOriginalFD) {
      return ErrorResult(ESTALE);
    }
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  if (BorrowOriginalFD && !FEX::HLE::WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(HostDescriptor)) {
    return ErrorResult(ESTALE);
  }
  DirectIOLayout DirectLayout;
  iovec* CallVectors {};
  int CallCount {};
  if (const int Result = PrepareCallVectors(StableDescriptor, DirectLayout, CallVectors, CallCount, KnownDirectIO); Result != 0) {
    return ErrorResult(-Result);
  }
  if (!S_ISREG(FileInfo.st_mode)) {
    if (BorrowOriginalFD) {
      return ErrorResult(ESTALE);
    }
    // Non-regular writes retain the original single host call and never hold
    // the VMA lock across a potentially blocking operation.
    errno = 0;
    const ssize_t Result = HostVectorIO(StableDescriptor, CallVectors, CallCount, false, IsPositioned,
                                        Offset, IsV2, Flags);
    if (Result < 0) {
      const int HostError = errno;
      return ErrorResult(HostError == 0 ? EIO : HostError);
    }
    return static_cast<uint64_t>(Result) <= SelectedTotal ? static_cast<uint64_t>(Result) : ErrorResult(EIO);
  }

  auto* Handler = FEX::HLE::_SyscallHandler;
  if (Handler == nullptr) {
    if (BorrowOriginalFD && !FEX::HLE::WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(HostDescriptor)) {
      return ErrorResult(ESTALE);
    }
    errno = 0;
    const ssize_t Result = HostVectorIO(StableDescriptor, CallVectors, CallCount, false, IsPositioned,
                                        Offset, IsV2, Flags);
    if (Result < 0) {
      const int HostError = errno;
      return ErrorResult(HostError == 0 ? EIO : HostError);
    }
    return static_cast<uint64_t>(Result) <= SelectedTotal ? static_cast<uint64_t>(Result) : ErrorResult(EIO);
  }

  struct VectorWriteContext {
    iovec* Vectors;
    int Count;
    int64_t Offset;
    bool IsV2;
    uint32_t Flags;
    bool BorrowOriginalFD;
  } Context {CallVectors, CallCount, Offset, IsV2, Flags, BorrowOriginalFD};
  const auto Invoke = [](int FD, void* Opaque) noexcept -> ssize_t {
    auto* Context = static_cast<VectorWriteContext*>(Opaque);
    if (Context->BorrowOriginalFD && !FEX::HLE::WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(FD)) {
      errno = ESTALE;
      return -1;
    }
    return HostVectorIO(FD, Context->Vectors, Context->Count, false, true, Context->Offset, Context->IsV2,
                        Context->Flags);
  };
  const FEX::HLE::GuestFilePositionedWrite Write {
    static_cast<std::uint64_t>(Offset), SelectedTotal,
    std::span<const std::byte> {Payload, static_cast<std::size_t>(SelectedTotal)}, true,
    IsV2 && (Flags & RWFAppendFlag) != 0, IsV2 && (Flags & RWFNoAppendFlag) != 0,
  };
  return FEX::HLE::WafexPositionedWriteStableFile(Frame, Handler, StableDescriptor, Write, Invoke, &Context);
}

bool DecodeGuestIovec(const std::byte* Descriptor, uint32_t GuestWordBits, uint64_t& Base, uint64_t& Length) noexcept {
  if (GuestWordBits == 32) {
    uint32_t Words[2] {};
    std::memcpy(Words, Descriptor, sizeof(Words));
    const int32_t SignedLength = std::bit_cast<int32_t>(Words[1]);
    if (SignedLength < 0) {
      return false;
    }
    Base = Words[0];
    Length = Words[1];
    return true;
  }

  uint64_t Words[2] {};
  std::memcpy(Words, Descriptor, sizeof(Words));
  const int64_t SignedLength = std::bit_cast<int64_t>(Words[1]);
  if (SignedLength < 0) {
    return false;
  }
  Base = Words[0];
  Length = Words[1];
  return true;
}

bool IsNumericallyValidGuestRange(uint64_t Base, uint64_t Length, uint32_t GuestWordBits) noexcept {
  return FEX::HLE::IsNumericallyValidGuestIOVectorRange(Base, Length, GuestWordBits);
}

uint64_t GuestVectorIO(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t GuestIov, uint32_t Count,
                       uint32_t GuestWordBits, bool IsRead, bool IsPositioned, int64_t Offset, bool IsV2,
                       uint32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (const int ArgError = FEX::HLE::ValidateGuestVectorIOArgs(GuestWordBits, Count, IsPositioned, Offset, IsV2, GuestIov);
      ArgError != 0) {
    return ErrorResult(ArgError);
  }

  const uint32_t VectorCount = Count;

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  const int HostDescriptor = HostFD(FD);

  // A zero-vector call still reaches the host syscall so EBADF and other fd
  // validation remains observable. The guest IOV pointer is not accessed.
  if (VectorCount == 0) {
    const ssize_t Result = HostVectorIO(HostDescriptor, nullptr, 0, IsRead, IsPositioned, Offset, IsV2, Flags);
    if (Result < 0) {
      const int HostError = errno;
      return ErrorResult(HostError == 0 ? EIO : HostError);
    }
    return static_cast<uint64_t>(Result);
  }

  const std::size_t DescriptorSize = GuestWordBits == 32 ? 8 : 16;
  const std::size_t DescriptorBytes = static_cast<std::size_t>(VectorCount) * DescriptorSize;
  constexpr std::size_t kStackIOVecCount = FEX::HLE::kGuestIOVectorStackCount;
  std::byte StackRawDescriptors[kStackIOVecCount * 16];
  GuestIOVectorEntry StackEntries[kStackIOVecCount];
  iovec StackHostVectors[kStackIOVecCount];
  FEX::HLE::GuestIOHeapAlloc<std::byte> RawDescriptorsHeap {nullptr};
  FEX::HLE::GuestIOHeapAlloc<GuestIOVectorEntry> EntriesHeap {nullptr};
  FEX::HLE::GuestIOHeapAlloc<iovec> HostVectorsHeap {nullptr};
  std::byte* const RawDescriptors = FEX::HLE::SelectGuestIOBuffer(DescriptorBytes, StackRawDescriptors, sizeof(StackRawDescriptors), RawDescriptorsHeap);
  GuestIOVectorEntry* const Entries = FEX::HLE::SelectGuestIOBuffer(static_cast<std::size_t>(VectorCount), StackEntries, kStackIOVecCount, EntriesHeap);
  iovec* const HostVectors = FEX::HLE::SelectGuestIOBuffer(static_cast<std::size_t>(VectorCount), StackHostVectors, kStackIOVecCount, HostVectorsHeap);
  if (!RawDescriptors || !Entries || !HostVectors) {
    return ErrorResult(ENOMEM);
  }

  uint64_t DescriptorAddress = GuestIov;
  if (GuestWordBits == 32) {
    DescriptorAddress = static_cast<uint32_t>(DescriptorAddress);
  }
  if (!IsNumericallyValidGuestRange(DescriptorAddress, DescriptorBytes, GuestWordBits) || DescriptorAddress == 0 ||
      DescriptorAddress > UINTPTR_MAX || DescriptorBytes > UINTPTR_MAX - DescriptorAddress ||
      Wasm64CopyFromUser(RawDescriptors, reinterpret_cast<const void*>(static_cast<uintptr_t>(DescriptorAddress)),
                          DescriptorBytes) != 0) {
    return ErrorResult(EFAULT);
  }

  // Linux treats each guest iov_len as signed at its guest ABI width, checks
  // the original pointer+length numeric range, and then truncates the running
  // transfer total to MAX_RW_COUNT. Only the selected bytes need mapping
  // permissions and backing storage.
  uint64_t SelectedTotal = 0;
  for (uint32_t Index = 0; Index < VectorCount; ++Index) {
    uint64_t Base {};
    uint64_t Length {};
    if (!DecodeGuestIovec(RawDescriptors + static_cast<std::size_t>(Index) * DescriptorSize,
                         GuestWordBits, Base, Length)) {
      return ErrorResult(EINVAL);
    }
    if (!IsNumericallyValidGuestRange(Base, Length, GuestWordBits)) {
      return ErrorResult(EFAULT);
    }

    const uint64_t Remaining = GuestMaxRWCount - SelectedTotal;
    const uint64_t SelectedLength = Length < Remaining ? Length : Remaining;
    Entries[Index] = {Base, static_cast<std::size_t>(SelectedLength)};
    SelectedTotal += SelectedLength;
  }

  const std::size_t PayloadSize = static_cast<std::size_t>(SelectedTotal);
  std::byte DummyPayload {};
  alignas(4096) std::byte StackPayload[FEX::HLE::kGuestIOStackBounceSize];
  FEX::HLE::GuestIOBounceBuffer PayloadHeap {nullptr};
  std::byte* PayloadBase = nullptr;
  bool StackLayoutAlreadyAligned = false;
  if (PayloadSize != 0) {
    uint32_t NonEmptyCount = 0;
    uint32_t SingleNonEmptyIndex = 0;
    for (uint32_t Index = 0; Index < VectorCount; ++Index) {
      if (Entries[Index].SelectedLength != 0) {
        SingleNonEmptyIndex = Index;
        if (++NonEmptyCount > 1) {
          break;
        }
      }
    }
    if (NonEmptyCount == 1) {
      const std::size_t Alignment = HostPageAlignment();
      if (Alignment != 0 && (reinterpret_cast<uintptr_t>(StackPayload) & (Alignment - 1)) == 0) {
        const std::size_t Offset = static_cast<std::size_t>(Entries[SingleNonEmptyIndex].Base & (Alignment - 1));
        if (Offset <= sizeof(StackPayload) && PayloadSize <= sizeof(StackPayload) - Offset) {
          PayloadBase = StackPayload + Offset;
          StackLayoutAlreadyAligned = true;
        }
      }
    }
  }
  if (PayloadBase == nullptr) {
    PayloadBase = FEX::HLE::SelectGuestIOBounceBuffer(
      PayloadSize, &DummyPayload, StackPayload, sizeof(StackPayload), PayloadHeap);
  }
  if (!PayloadBase) {
    return ErrorResult(ENOMEM);
  }

  std::size_t PayloadOffset = 0;
  for (uint32_t Index = 0; Index < VectorCount; ++Index) {
    const auto& Entry = Entries[Index];
    HostVectors[Index].iov_base = PayloadBase + PayloadOffset;
    HostVectors[Index].iov_len = Entry.SelectedLength;
    PayloadOffset += Entry.SelectedLength;
  }

  if (IsRead) {
    // Do not hold the mapping guard over a potentially blocking host syscall.
    // Preflight every selected guest destination before reading host data.
    for (uint32_t Index = 0; Index < VectorCount; ++Index) {
      const auto& Entry = Entries[Index];
      if (Entry.SelectedLength != 0 &&
          FEXCore::CPU::ValidateWasmCopyToGuestRange(Frame, Entry.Base, Entry.SelectedLength) != 0) {
        return ErrorResult(EFAULT);
      }
    }
  } else {
    // Snapshot every selected guest source before the single host writev call.
    PayloadOffset = 0;
    for (uint32_t Index = 0; Index < VectorCount; ++Index) {
      const auto& Entry = Entries[Index];
      if (Entry.SelectedLength != 0) {
        if (Wasm64CopyFromUser(PayloadBase + PayloadOffset,
                                reinterpret_cast<const void*>(static_cast<uintptr_t>(Entry.Base)),
                                Entry.SelectedLength) != 0) {
          return ErrorResult(EFAULT);
        }
        PayloadOffset += Entry.SelectedLength;
      }
    }
  }

  if (!IsRead) {
    return GuestVectorPwrite(Frame, HostDescriptor, Entries, HostVectors, VectorCount, SelectedTotal, PayloadBase,
                             IsPositioned, Offset, IsV2, Flags, StackLayoutAlreadyAligned);
  }

  int StableFD = -1;
  bool BorrowedStableFD = false;
  FEX::HLE::GuestReadFileClassification Classification {};
  if (SelectedTotal != 0 && (!IsPositioned || (IsV2 && Offset == -1 && Flags == 0))) {
    const std::uint64_t SyncResult = FEX::HLE::WafexPrepareRegularFileReadSync(
      Frame, FEX::HLE::_SyscallHandler, HostDescriptor, SelectedTotal, StableFD, BorrowedStableFD, &Classification);
    if (SyncResult != 0) {
      return SyncResult;
    }
  } else if (SelectedTotal != 0 && IsPositioned && Offset >= 0 && (!IsV2 || Flags == 0)) {
    const std::uint64_t SyncResult = FEX::HLE::WafexPreparePreadInputSync(
      Frame, FEX::HLE::_SyscallHandler, HostDescriptor, Offset, SelectedTotal, StableFD, BorrowedStableFD);
    if (SyncResult != 0) {
      return SyncResult;
    }
  }
  ScopedHostFD StableSource {BorrowedStableFD ? -1 : StableFD};

  const int ReadFD = StableFD >= 0 ? StableFD : HostDescriptor;
  if (BorrowedStableFD && FEX::HLE::WafexBorrowedReadFDIsStale(ReadFD)) {
    return ErrorResult(ESTALE);
  }
  DirectIOLayout DirectLayout;
  if (const int Result = PrepareDirectIOLayout(ReadFD, Entries, HostVectors, VectorCount, SelectedTotal,
                                               PayloadBase, true, DirectLayout,
                                               Classification.HasDirectIO ? &Classification.IsDirectIO : nullptr,
                                               StackLayoutAlreadyAligned);
      Result != 0) {
    return ErrorResult(-Result);
  }
  iovec* const ReadVectors = DirectLayout.Active ? DirectLayout.VectorsPtr : HostVectors;
  const ssize_t HostResult = HostVectorIO(ReadFD, ReadVectors,
                                          static_cast<int>(VectorCount), true, IsPositioned, Offset, IsV2, Flags);
  if (HostResult < 0) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  if (static_cast<uint64_t>(HostResult) > SelectedTotal) {
    return ErrorResult(EIO);
  }

  if (IsRead && HostResult != 0) {
    if (DirectLayout.Active) {
      CopyDirectIOReadToDense(DirectLayout, HostVectors, VectorCount, static_cast<uint64_t>(HostResult));
    }
    uint64_t BytesRemaining = static_cast<uint64_t>(HostResult);
    PayloadOffset = 0;
    for (uint32_t Index = 0; Index < VectorCount && BytesRemaining != 0; ++Index) {
      const auto& Entry = Entries[Index];
      const std::size_t CopyLength = static_cast<std::size_t>(
          BytesRemaining < Entry.SelectedLength ? BytesRemaining : Entry.SelectedLength);
      if (CopyLength != 0) {
        if (Entry.Base == 0 || Entry.Base > UINTPTR_MAX || CopyLength > UINTPTR_MAX - Entry.Base ||
            Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(Entry.Base)), PayloadBase + PayloadOffset,
                              CopyLength) != 0) {
          return ErrorResult(EFAULT);
        }
        BytesRemaining -= CopyLength;
      }
      PayloadOffset += Entry.SelectedLength;
    }
  }

  return static_cast<uint64_t>(HostResult);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestReadv(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD,
                                                              uint64_t GuestIov, uint32_t Count,
                                                              uint32_t GuestWordBits) {
  return GuestVectorIO(Frame, FD, GuestIov, Count, GuestWordBits, true, false, 0, false, 0);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestWritev(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD,
                                                               uint64_t GuestIov, uint32_t Count,
                                                               uint32_t GuestWordBits) {
  return GuestVectorIO(Frame, FD, GuestIov, Count, GuestWordBits, false, false, 0, false, 0);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexGuestPreadv(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t GuestIov, uint32_t Count,
                   int64_t Offset, uint32_t GuestWordBits) {
  return GuestVectorIO(Frame, FD, GuestIov, Count, GuestWordBits, true, true, Offset, false, 0);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexGuestPwritev(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t GuestIov, uint32_t Count,
                    int64_t Offset, uint32_t GuestWordBits) {
  return GuestVectorIO(Frame, FD, GuestIov, Count, GuestWordBits, false, true, Offset, false, 0);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexGuestPreadv2(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t GuestIov, uint32_t Count,
                    int64_t Offset, uint32_t Flags, uint32_t GuestWordBits) {
  return GuestVectorIO(Frame, FD, GuestIov, Count, GuestWordBits, true, true, Offset, true, Flags);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexGuestPwritev2(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t GuestIov, uint32_t Count,
                     int64_t Offset, uint32_t Flags, uint32_t GuestWordBits) {
  return GuestVectorIO(Frame, FD, GuestIov, Count, GuestWordBits, false, true, Offset, true, Flags);
}

extern "C" FEX_DEFAULT_VISIBILITY int
WafexGuestVectorOffsetFromRaw(uint64_t PosLow, uint64_t PosHigh, uint32_t GuestWordBits, int64_t* Offset) {
  if (Offset == nullptr) {
    return -EINVAL;
  }

  if (GuestWordBits == 64) {
    // The x86-64 syscall ABI passes the complete offset in pos_l. The kernel's
    // 64-bit pos_from_hilo shifts pos_h beyond the 64-bit result, so it is not
    // part of the x86-64 offset.
    *Offset = std::bit_cast<int64_t>(PosLow);
    return 0;
  }
  if (GuestWordBits == 32) {
    const uint64_t Bits = (static_cast<uint64_t>(static_cast<uint32_t>(PosHigh)) << 32) | static_cast<uint32_t>(PosLow);
    *Offset = std::bit_cast<int64_t>(Bits);
    return 0;
  }
  return -EINVAL;
}
