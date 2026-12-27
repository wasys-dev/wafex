// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "Tools/LinuxEmulation/GuestVMSplice.h"

#include "Interface/Core/Helpers/CodeInvalidation.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Interface/Core/Runtime/SharedFileBacking.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Core/CoreState.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <vector>

namespace {
constexpr std::uint32_t GuestIovMax = IOV_MAX;
constexpr std::uint64_t GuestPageSize = 4096;
constexpr std::uint64_t GuestMaxRWCount = static_cast<std::uint64_t>(INT_MAX) & ~(GuestPageSize - 1);
#ifndef WAFEX_HOST_FAULT_ADDRESS
#error "WAFEX_HOST_FAULT_ADDRESS must reserve an inaccessible linear-memory address"
#endif
constexpr std::uint64_t HostFaultAddress = WAFEX_HOST_FAULT_ADDRESS;
static_assert(GuestIovMax == 1024);

struct GuestIovec {
  std::uint64_t Base;
  std::uint64_t Length;
};
static_assert(sizeof(GuestIovec) == 16);
static_assert(offsetof(GuestIovec, Base) == 0);
static_assert(offsetof(GuestIovec, Length) == 8);

struct CompatGuestIovec {
  std::uint32_t Base;
  std::uint32_t Length;
};
static_assert(sizeof(CompatGuestIovec) == 8);
static_assert(offsetof(CompatGuestIovec, Base) == 0);
static_assert(offsetof(CompatGuestIovec, Length) == 4);

enum class GuestIovecFormat : std::uint8_t {
  Native64,
  Compat32,
};

static_assert(sizeof(long) == sizeof(std::uint64_t));
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));

template<typename T>
struct FreeAllocation {
  void operator()(T* Allocation) const noexcept {
    std::free(Allocation);
  }
};

template<typename T>
using MallocAllocation = std::unique_ptr<T, FreeAllocation<T>>;

constexpr std::uint32_t kStackIovecCount = 16;

using RawGuestIovecs = MallocAllocation<GuestIovec>;
struct HostIovecBuilder {
  iovec StackVectors[kStackIovecCount] {};
  iovec* Vectors {StackVectors};
  std::uint32_t Count {};
  std::uint32_t Capacity {kStackIovecCount};
  std::uint32_t LastGuestIovec {std::numeric_limits<std::uint32_t>::max()};
  bool UsingHeapVectors {false};

  ~HostIovecBuilder() {
    if (UsingHeapVectors) {
      std::free(Vectors);
    }
  }

  HostIovecBuilder() = default;
  HostIovecBuilder(const HostIovecBuilder&) = delete;
  HostIovecBuilder& operator=(const HostIovecBuilder&) = delete;

  bool Append(std::uint32_t GuestIovecIndex, std::uint64_t HostAddress, std::uint64_t Length, int& Error) noexcept {
    if (Length == 0) {
      return true;
    }
    if (HostAddress > UINTPTR_MAX || Length > SIZE_MAX) {
      Error = EFAULT;
      return false;
    }

    if (Count != 0 && LastGuestIovec == GuestIovecIndex) {
      auto& Previous = Vectors[Count - 1];
      const std::uintptr_t PreviousBase = reinterpret_cast<std::uintptr_t>(Previous.iov_base);
      if (Previous.iov_len <= UINTPTR_MAX - PreviousBase && PreviousBase + Previous.iov_len == HostAddress && Length <= SIZE_MAX - Previous.iov_len) {
        Previous.iov_len += static_cast<std::size_t>(Length);
        return true;
      }
    }

    if (Count == GuestIovMax) {
      // One guest iovec can translate into many discontiguous host spans.
      // This adapter currently makes one vmsplice call and does not split it
      // into calls, so it cannot represent more host entries than Linux UIO_MAXIOV.
      Error = EOPNOTSUPP;
      return false;
    }
    if (Count == Capacity) {
      const std::uint32_t NewCapacity = std::min<std::uint32_t>(Capacity * 2, GuestIovMax);
      if (NewCapacity <= Capacity) {
        Error = ENOMEM;
        return false;
      }
      const std::size_t NewBytes = static_cast<std::size_t>(NewCapacity) * sizeof(iovec);
      void* NewVectors = UsingHeapVectors ? std::realloc(Vectors, NewBytes) : std::malloc(NewBytes);
      if (NewVectors == nullptr) {
        Error = ENOMEM;
        return false;
      }
      if (!UsingHeapVectors) {
        std::memcpy(NewVectors, StackVectors, static_cast<std::size_t>(Count) * sizeof(iovec));
        UsingHeapVectors = true;
      }
      Vectors = static_cast<iovec*>(NewVectors);
      Capacity = NewCapacity;
    }

    Vectors[Count++] = {reinterpret_cast<void*>(static_cast<std::uintptr_t>(HostAddress)), static_cast<std::size_t>(Length)};
    LastGuestIovec = GuestIovecIndex;
    return true;
  }
};

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

int HostError() noexcept {
  return errno == 0 ? EIO : errno;
}

bool IsGuestNumericRange(std::uint64_t Address, std::uint64_t Length) noexcept {
  const std::uint64_t TaskLimit = FEX::HLE::SyscallHandler::TASK_MAX_64BIT;
  return Address <= TaskLimit && Length <= TaskLimit - Address;
}

bool IsGuestNumericRange(std::uint64_t Address, std::uint64_t Length, GuestIovecFormat Format) noexcept {
  if (Format == GuestIovecFormat::Compat32) {
    constexpr std::uint64_t GuestAddressLimit = std::uint64_t {1} << 32;
    if (Address >= GuestAddressLimit || Length > GuestAddressLimit - Address) {
      return false;
    }
  }
  return IsGuestNumericRange(Address, Length);
}

long RawVmsplice(std::int32_t FD, const iovec* Vectors, std::uint64_t Count, std::uint32_t Flags) noexcept {
  // Keep every syscall argument a machine-word value. The final two words
  // are unused by vmsplice but complete the six-register syscall ABI.
  const long VectorAddress = static_cast<long>(reinterpret_cast<std::uintptr_t>(Vectors));
  return ::syscall(SYS_vmsplice, static_cast<long>(FD), VectorAddress, static_cast<long>(Count), static_cast<long>(Flags), 0L, 0L);
}

const FEXCore::CPU::WasmGuestAddressSpace::Mapping*
FindMapping(const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Mappings, std::uint64_t GuestAddress) noexcept {
  auto It = std::upper_bound(Mappings.begin(), Mappings.end(), GuestAddress,
                             [](std::uint64_t Address, const auto& Mapping) { return Address < Mapping.Base; });
  if (It == Mappings.begin()) {
    return nullptr;
  }
  --It;
  const std::uint64_t MappingEnd = It->Base + It->Length;
  return GuestAddress < MappingEnd ? &*It : nullptr;
}

void MarkCapturedSharedFileWrites(FEXCore::CPU::WasmGuestAddressSpace* AddressSpace,
                                 const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Mappings,
                                 const GuestIovec* GuestIovecs, std::uint32_t Count,
                                 std::uint64_t MaximumSubmittedLength, std::uint32_t RequiredProtection) noexcept {
  if (MaximumSubmittedLength == 0) {
    return;
  }

  // The mappings snapshot retains the exact backing that vmsplice wrote to.
  // Do not look up the guest VA in the current address space here: another
  // thread may have unmapped or replaced it while the host syscall blocked.
  FEXCore::CPU::WasmGuestMemoryGuard MemoryGuard;
  bool MarkedNewDirtyChunk = false;
  struct DirtyChunkCountSyncGuard final {
    FEXCore::CPU::WasmGuestAddressSpace* Space;
    const FEXCore::CPU::WasmGuestMemoryGuard& Guard;
    bool& Marked;
    ~DirtyChunkCountSyncGuard() noexcept {
      if (Marked && Space != nullptr) {
        Space->ResetDirtySharedFileChunkCountLocked(Guard);
      }
    }
  } SyncGuard {AddressSpace, MemoryGuard, MarkedNewDirtyChunk};
  std::uint64_t RemainingToMark = MaximumSubmittedLength;
  for (std::uint32_t IovecIndex = 0; IovecIndex < Count && RemainingToMark != 0; ++IovecIndex) {
    const GuestIovec& Iovec = GuestIovecs[IovecIndex];
    const std::uint64_t IovecSpan = std::min(RemainingToMark, Iovec.Length);
    std::uint64_t SegmentRemaining = IovecSpan;
    std::uint64_t GuestCursor = Iovec.Base;

    while (SegmentRemaining != 0) {
      const auto* Mapping = FindMapping(Mappings, GuestCursor);
      if (Mapping == nullptr || Mapping->BusError) {
        // Stop at the first non-submitted span. This excludes the synthetic
        // host fault vector and any guest iovec suffix after it.
        return;
      }
      if (Mapping->AuxiliaryReadBacking) {
        // Auxiliary backing bases are offsets, not host pointers, and are
        // never dirtied through this host-address path.
        return;
      }
      if (GuestCursor < Mapping->Base || Mapping->Length > std::numeric_limits<std::uint64_t>::max() - Mapping->Base ||
          !FEXCore::CPU::WasmGuestAddressSpace::HasEffectiveProtection(Mapping->Protection, RequiredProtection)) {
        // Stop at the first non-submitted span. This excludes the synthetic
        // host fault vector and any guest iovec suffix after it.
        return;
      }

      const std::uint64_t MappingEnd = Mapping->Base + Mapping->Length;
      const std::uint64_t SpanLength = std::min(SegmentRemaining, MappingEnd - GuestCursor);
      if (SpanLength == 0) {
        return;
      }
      const std::uint64_t BackingBase = Mapping->BackingBase.value_or(Mapping->Base);
      const std::uint64_t MappingOffset = GuestCursor - Mapping->Base;
      if (MappingOffset > std::numeric_limits<std::uint64_t>::max() - BackingBase) {
        return;
      }
      const std::uint64_t HostAddress = BackingBase + MappingOffset;
      if (HostAddress > UINTPTR_MAX || SpanLength > SIZE_MAX ||
          WafexValidateUserRange(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(HostAddress)),
                                  static_cast<std::size_t>(SpanLength)) != 0) {
        return;
      }
      if (Mapping->Shared && Mapping->SharedFileChunk) {
        if (MappingOffset > std::numeric_limits<std::uint64_t>::max() - Mapping->FileOffset) {
          return;
        }
        const bool WasDirty = Mapping->SharedFileChunk->HasDirtyPages();
        Mapping->SharedFileChunk->MarkDirtyRange(Mapping->FileOffset + MappingOffset, SpanLength);
        if (!WasDirty && Mapping->SharedFileChunk->HasDirtyPages()) {
          MarkedNewDirtyChunk = true;
        }
      }

      SegmentRemaining -= SpanLength;
      if (SegmentRemaining != 0 && SpanLength > std::numeric_limits<std::uint64_t>::max() - GuestCursor) {
        return;
      }
      GuestCursor += SpanLength;
    }

    RemainingToMark -= IovecSpan;
  }
}

int AppendTranslatedRange(const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Mappings, bool PermissionsEnabled,
                          std::uint32_t RequiredProtection, std::uint32_t IovecIndex, std::uint64_t GuestAddress, std::uint64_t Length,
                          HostIovecBuilder& Builder, bool& HasFaultSuffix) noexcept {
  std::uint64_t Remaining = Length;
  std::uint64_t GuestCursor = GuestAddress;
  int Error {};

  const auto AppendFaultSuffix = [&]() noexcept {
    // Keep the suffix in the real vmsplice call so the kernel preserves its
    // pipe/backpressure ordering. The configured address is below TASK_SIZE
    // but at the reserved end of linear memory, so it passes access_ok and
    // fails the actual user-memory access.
    if (!Builder.Append(IovecIndex, HostFaultAddress, 1, Error)) {
      return Error;
    }
    HasFaultSuffix = true;
    return 0;
  };

  while (Remaining != 0) {
    std::uint64_t HostAddress {};
    std::uint64_t SpanLength = Remaining;
    if (PermissionsEnabled) {
      const auto* Mapping = FindMapping(Mappings, GuestCursor);
      if (Mapping == nullptr || Mapping->BusError ||
          !FEXCore::CPU::WasmGuestAddressSpace::HasEffectiveProtection(Mapping->Protection, RequiredProtection)) {
        return AppendFaultSuffix();
      }
      if (Mapping->AuxiliaryReadBacking) {
        // Auxiliary backing bases are offsets, not primary-memory pointers.
        // This readable source cannot be represented by vmsplice's host iovec.
        return EOPNOTSUPP;
      }

      const std::uint64_t MappingEnd = Mapping->Base + Mapping->Length;
      SpanLength = std::min(Remaining, MappingEnd - GuestCursor);
      const std::uint64_t BackingBase = Mapping->BackingBase.value_or(Mapping->Base);
      const std::uint64_t Delta = GuestCursor - Mapping->Base;
      if (Delta > std::numeric_limits<std::uint64_t>::max() - BackingBase) {
        return AppendFaultSuffix();
      }
      HostAddress = BackingBase + Delta;
    } else {
      HostAddress = GuestCursor;
    }

    if (SpanLength == 0 || HostAddress > UINTPTR_MAX || SpanLength > SIZE_MAX ||
        WafexValidateUserRange(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(HostAddress)),
                                 static_cast<std::size_t>(SpanLength)) != 0) {
      return AppendFaultSuffix();
    }
    if (!Builder.Append(IovecIndex, HostAddress, SpanLength, Error)) {
      return Error;
    }

    Remaining -= SpanLength;
    if (Remaining != 0 && SpanLength > std::numeric_limits<std::uint64_t>::max() - GuestCursor) {
      return AppendFaultSuffix();
    }
    GuestCursor += SpanLength;
  }
  return 0;
}

std::uint64_t GuestVMSplice(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestIovecAddress, std::uint64_t IovecCount,
                            std::uint32_t Flags, GuestIovecFormat IovecFormat) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // The kernel checks flags, fd existence and fd access mode before importing
  // any iovec. A zero-vector call performs exactly those checks without
  // inspecting a guest pointer or changing pipe contents/state.
  errno = 0;
  const long Preflight = RawVmsplice(FD, nullptr, 0, Flags);
  if (Preflight < 0) {
    return ErrorResult(HostError());
  }
  if (IovecCount == 0) {
    return static_cast<std::uint64_t>(Preflight);
  }
  if (IovecCount > GuestIovMax) {
    return ErrorResult(EINVAL);
  }

  const std::uint32_t Count = static_cast<std::uint32_t>(IovecCount);
  const std::size_t GuestDescriptorSize = IovecFormat == GuestIovecFormat::Compat32 ? sizeof(CompatGuestIovec) : sizeof(GuestIovec);
  const std::size_t GuestDescriptorBytes = static_cast<std::size_t>(Count) * GuestDescriptorSize;
  const std::size_t HostOwnedBytes = static_cast<std::size_t>(Count) * sizeof(GuestIovec);
  if (GuestIovecAddress == 0 || !IsGuestNumericRange(GuestIovecAddress, GuestDescriptorBytes, IovecFormat) ||
      GuestIovecAddress > UINTPTR_MAX) {
    return ErrorResult(EFAULT);
  }

  GuestIovec StackGuestIovecs[kStackIovecCount];
  RawGuestIovecs HeapGuestIovecs {nullptr};
  GuestIovec* GuestIovecsPtr = StackGuestIovecs;
  if (Count > kStackIovecCount) {
    HeapGuestIovecs.reset(static_cast<GuestIovec*>(std::malloc(HostOwnedBytes)));
    if (!HeapGuestIovecs) {
      return ErrorResult(ENOMEM);
    }
    GuestIovecsPtr = HeapGuestIovecs.get();
  }

  // copy_iovec_from_user checks each signed iov_len while importing the
  // descriptor array, before __import_iovec performs payload access_ok checks.
  for (std::uint32_t Index = 0; Index < Count; ++Index) {
    const std::uint64_t DescriptorAddress = GuestIovecAddress + static_cast<std::uint64_t>(Index) * GuestDescriptorSize;
    const std::size_t WordSize = IovecFormat == GuestIovecFormat::Compat32 ? sizeof(std::uint32_t) : sizeof(std::uint64_t);
    GuestIovec Entry {};
    // Linux imports iov_len before iov_base, then validates the signed length.
    // Reading the fields separately also preserves that order for split pages.
    if (Wasm64CopyFromUser(&Entry.Length,
                           reinterpret_cast<const void*>(static_cast<std::uintptr_t>(DescriptorAddress + WordSize)), WordSize) != 0 ||
        Wasm64CopyFromUser(&Entry.Base,
                           reinterpret_cast<const void*>(static_cast<std::uintptr_t>(DescriptorAddress)), WordSize) != 0) {
      return ErrorResult(EFAULT);
    }
    const std::uint64_t MaximumLength = IovecFormat == GuestIovecFormat::Compat32 ? INT32_MAX : INT64_MAX;
    if (Entry.Length > MaximumLength) {
      return ErrorResult(EINVAL);
    }
    GuestIovecsPtr[Index] = Entry;
  }

  // x86-64 vmsplice imports one iovec through import_ubuf, which caps its
  // size before access_ok. Multi-iovec imports access_ok each original signed
  // length first, then trim the aggregate to MAX_RW_COUNT.
  std::uint64_t SelectedTotal {};
  for (std::uint32_t Index = 0; Index < Count; ++Index) {
    const GuestIovec Entry = GuestIovecsPtr[Index];
    const std::uint64_t NumericLength = Count == 1 ? std::min(Entry.Length, GuestMaxRWCount) : Entry.Length;
    if (!IsGuestNumericRange(Entry.Base, NumericLength, IovecFormat)) {
      return ErrorResult(EFAULT);
    }
    const std::uint64_t SelectedLength = std::min(Entry.Length, GuestMaxRWCount - SelectedTotal);
    GuestIovecsPtr[Index].Length = SelectedLength;
    SelectedTotal += SelectedLength;
  }

  // import_iovec completes before vmsplice checks that the fd is a pipe. This
  // probe mirrors get_pipe_info for non-empty transfers without touching data.
  // Empty transfers deliberately skip the pipe check, as the kernel does.
  std::uint32_t RequiredProtection {};
  bool HostWritesGuestMemory {};
  if (SelectedTotal != 0) {
    errno = 0;
    const int FDFlags = ::fcntl(FD, F_GETFL);
    if (FDFlags == -1) {
      return ErrorResult(HostError());
    }
    const int AccessMode = FDFlags & O_ACCMODE;
    const bool ToPipe = AccessMode == O_WRONLY || AccessMode == O_RDWR;
    HostWritesGuestMemory = !ToPipe;
    RequiredProtection = ToPipe ? FEXCore::CPU::WasmGuestAddressSpace::Read : FEXCore::CPU::WasmGuestAddressSpace::Write;

    errno = 0;
    const int PipeCapacity = ::fcntl(FD, F_GETPIPE_SZ);
    if (PipeCapacity == -1) {
      return ErrorResult(HostError());
    }
  }

  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings;
  bool PermissionsEnabled {};
  if (Frame->WasmAddressSpace != nullptr) {
    const int CaptureResult = Frame->WasmAddressSpace->CaptureMappings(Mappings, &PermissionsEnabled);
    if (CaptureResult != 0) {
      const int Error = CaptureResult == std::numeric_limits<int>::min() ? EIO : -CaptureResult;
      return ErrorResult(Error > 0 ? Error : EIO);
    }
  }

  HostIovecBuilder HostVectors;
  bool HasFaultSuffix {};
  for (std::uint32_t Index = 0; Index < Count; ++Index) {
    if (HasFaultSuffix) {
      break;
    }
    const GuestIovec& Entry = GuestIovecsPtr[Index];
    const int TranslateResult =
      AppendTranslatedRange(Mappings, PermissionsEnabled, RequiredProtection, Index, Entry.Base, Entry.Length, HostVectors, HasFaultSuffix);
    if (TranslateResult != 0) {
      return ErrorResult(TranslateResult);
    }
  }

  // The captured mappings retain each backing owner through this potentially
  // blocking call. The global memory guard has already been released. A
  // software mapping fault remains a non-empty suffix in the same syscall.
  // Its reserved backing address is inside the Linux task range but outside
  // the module's maximum linear memory, so the kernel handles EFAULT/partial
  // transfer according to its ordinary vmsplice path.
  // Pinned CONFIG_WASM vmsplice copies source spans into pipe-owned pages, so
  // neither gift nor ordinary transfers retain these backing addresses after return.

  auto InvalidateTrackedCodeIovecs = [&](std::uint64_t WrittenBytes) noexcept {
    if (!HostWritesGuestMemory || !PermissionsEnabled || WrittenBytes == 0 ||
        Frame == nullptr || Frame->WasmAddressSpace == nullptr ||
        Frame->WasmAddressSpace->GetTrackedCodePageCountFast() == 0) {
      return;
    }
    std::uint64_t Remaining = WrittenBytes;
    for (std::uint32_t Index = 0; Index < Count && Remaining != 0; ++Index) {
      const std::uint64_t Span = std::min(GuestIovecsPtr[Index].Length, Remaining);
      if (Span == 0) {
        continue;
      }
      std::array<FEXCore::CPU::WasmGuestAddressSpace::SmcInvalidationRange, 16> SmcRanges {};
      size_t SmcCount = 0;
      bool Overflowed = false;
      {
        FEXCore::CPU::WasmGuestMemoryGuard Guard;
        SmcCount = Frame->WasmAddressSpace->ConsumeTrackedCodePagesLocked(
          GuestIovecsPtr[Index].Base, Span, SmcRanges, Overflowed, Guard);
      }
      if (SmcCount != 0) {
        if (Overflowed) {
          FEXCore::CPU::WafexInvalidateCodeRange(
            Frame, GuestIovecsPtr[Index].Base & ~FEXCore::CPU::WasmMemoryPageMask,
            Span + FEXCore::CPU::WasmMemoryPageSize);
        } else {
          for (size_t i = 0; i < SmcCount; ++i) {
            FEXCore::CPU::WafexInvalidateCodeRange(Frame, SmcRanges[i].Base, SmcRanges[i].Length);
          }
        }
      }
      Remaining -= Span;
    }
  };

  errno = 0;
  const long Result = RawVmsplice(FD, HostVectors.Vectors, HostVectors.Count, Flags);
  if (Result < 0) {
    const int Error = HostError();
    if (Error == EFAULT && HostWritesGuestMemory && PermissionsEnabled) {
      // pipe_to_user can copy part of a pipe buffer and still return -EFAULT
      // when the remainder faults. The exact copied prefix is not returned;
      // conservatively dirty all valid destination spans actually submitted
      // before our synthetic fault suffix so a later msync cannot lose bytes.
      MarkCapturedSharedFileWrites(Frame != nullptr ? Frame->WasmAddressSpace : nullptr,
                                   Mappings, GuestIovecsPtr, Count, SelectedTotal, RequiredProtection);
      InvalidateTrackedCodeIovecs(SelectedTotal);
    }
    return ErrorResult(Error);
  }
  if (static_cast<std::uint64_t>(Result) > SelectedTotal) {
    return ErrorResult(EIO);
  }
  if (HostWritesGuestMemory && PermissionsEnabled) {
    MarkCapturedSharedFileWrites(Frame != nullptr ? Frame->WasmAddressSpace : nullptr,
                                 Mappings, GuestIovecsPtr, Count, static_cast<std::uint64_t>(Result), RequiredProtection);
    InvalidateTrackedCodeIovecs(static_cast<std::uint64_t>(Result));
  }
  return static_cast<std::uint64_t>(Result);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestVMSplice64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestIovec, std::uint64_t IovecCount, std::uint32_t Flags) {
  return GuestVMSplice(Frame, FD, GuestIovec, IovecCount, Flags, GuestIovecFormat::Native64);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestVMSplice32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t GuestIovec, std::uint32_t IovecCount, std::uint32_t Flags) {
  return GuestVMSplice(Frame, FD, GuestIovec, IovecCount, Flags, GuestIovecFormat::Compat32);
}
