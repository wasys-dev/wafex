// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/ELFImage.h"

#include "Tools/LinuxEmulation/LinuxSyscalls/Syscalls.h"

#include <FEXCore/Utils/TypeDefines.h>

#if defined(ARCHITECTURE_wasm64) && WAFEX_SOFTWARE_MAPPINGS
#include "Tools/LinuxEmulation/FixedELFLoader.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"

#include "Interface/Context/Context.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/SyscallsVMATracking.h"

#include <FEXCore/Utils/SignalScopeGuards.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <span>
#include <stdexcept>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace FEX::HLE {
namespace {
  constexpr uint64_t PageSize = FEXCore::Utils::FEX_PAGE_SIZE;
  constexpr uint64_t PageMask = PageSize - 1;

  [[nodiscard]] bool AlignUpToPage(uint64_t Value, uint64_t& Result) {
    const uint64_t Remainder = Value & PageMask;
    if (Remainder == 0) {
      Result = Value;
      return true;
    }

    const uint64_t Add = PageSize - Remainder;
    if (Value > std::numeric_limits<uint64_t>::max() - Add) {
      return false;
    }
    Result = Value + Add;
    return true;
  }

#if !defined(ARCHITECTURE_wasm64) || !WAFEX_SOFTWARE_MAPPINGS
  class AllocationRollback {
  public:
    AllocationRollback(SyscallMmapInterface* Handler, FEXCore::Core::InternalThreadState* Thread, void* Base, size_t Size)
      : Handler {Handler}
      , Thread {Thread}
      , Base {Base}
      , Size {Size} {}

    AllocationRollback(const AllocationRollback&) = delete;
    AllocationRollback& operator=(const AllocationRollback&) = delete;

    ~AllocationRollback() {
      if (!Active) {
        return;
      }

      const int SavedErrno = errno;
      Handler->GuestMunmap(Thread, Base, Size);
      errno = SavedErrno;
    }

    void Commit() {
      Active = false;
    }

  private:
    SyscallMmapInterface* Handler;
    FEXCore::Core::InternalThreadState* Thread;
    void* Base;
    size_t Size;
    bool Active {true};
  };

  [[nodiscard]] int ErrorFromSyscallPointer(void* Result) {
    const uintptr_t ErrorValue = uintptr_t {0} - reinterpret_cast<uintptr_t>(Result);
    return ErrorValue > 0 && ErrorValue <= 4095 ? static_cast<int>(ErrorValue) : ENOMEM;
  }
#endif

#if !defined(ARCHITECTURE_wasm64) || !WAFEX_SOFTWARE_MAPPINGS
  [[nodiscard]] bool ReadExact(int FD, uintptr_t Destination, uint64_t FileOffset, uint64_t Size) {
    while (Size != 0) {
      const uint64_t MaxChunk = static_cast<uint64_t>(std::numeric_limits<ssize_t>::max());
      const size_t Chunk = static_cast<size_t>(std::min(Size, MaxChunk));
      const ssize_t Read = pread(FD, reinterpret_cast<void*>(Destination), Chunk, static_cast<off_t>(FileOffset));
      if (Read < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      if (Read == 0) {
        errno = EIO;
        return false;
      }

      const uint64_t BytesRead = static_cast<uint64_t>(Read);
      Destination += static_cast<uintptr_t>(BytesRead);
      FileOffset += BytesRead;
      Size -= BytesRead;
    }

    return true;
  }

  [[nodiscard]] int ProtectionFromFlags(Elf64_Word Flags) {
    int Protection = 0;
    if ((Flags & PF_R) != 0) {
      Protection |= PROT_READ;
    }
    if ((Flags & PF_W) != 0) {
      Protection |= PROT_WRITE;
    }
    if ((Flags & PF_X) != 0) {
      Protection |= PROT_EXEC;
    }
    return Protection;
  }
#endif

#if defined(ARCHITECTURE_wasm64) && WAFEX_SOFTWARE_MAPPINGS
  struct GuestRange {
    uint64_t Begin;
    uint64_t End;
  };

  [[nodiscard]] int AddOccupiedRange(std::vector<GuestRange>& Ranges, uint64_t Base, uint64_t Length, uint64_t TaskMaximum) {
    if (Length == 0) {
      return 0;
    }
    if (Length > std::numeric_limits<uint64_t>::max() - Base) {
      return -EOVERFLOW;
    }

    if (Base >= TaskMaximum) {
      return 0;
    }
    const uint64_t End = std::min(Base + Length, TaskMaximum);
    if (Base < End) {
      Ranges.push_back({Base, End});
    }
    return 0;
  }

  [[nodiscard]] bool AlignWithResidue(uint64_t Minimum, uint64_t Alignment, uint64_t Residue, uint64_t& Result) {
    const uint64_t Mask = Alignment - 1;
    const uint64_t CurrentResidue = Minimum & Mask;
    const uint64_t Delta = (Residue - CurrentResidue) & Mask;
    if (Minimum > std::numeric_limits<uint64_t>::max() - Delta) {
      return false;
    }
    Result = Minimum + Delta;
    return true;
  }

  [[nodiscard]] std::optional<uint64_t> SelectGuestPlacement(FEXCore::CPU::WasmGuestAddressSpace& AddressSpace, SyscallHandler& Handler,
                                                             uint64_t MinimumGuestAddress, uint64_t ImageSize, uint64_t MinPageVaddr,
                                                             uint64_t Alignment, uint64_t GuestAddressLimit) {
    constexpr uint64_t First32BitGuestAddress = 0x10000;
    constexpr uint64_t First64BitGuestAddress = uint64_t {1} << 32;
    const uint64_t TaskMaximum = GuestAddressLimit == 0 ? SyscallHandler::TASK_MAX_64BIT : GuestAddressLimit;
    const uint64_t FirstGuestAddress = GuestAddressLimit == 0 ? First64BitGuestAddress : First32BitGuestAddress;
    if (ImageSize == 0 || Alignment == 0 || (Alignment & (Alignment - 1)) != 0) {
      errno = EINVAL;
      return {};
    }
    if (TaskMaximum <= FirstGuestAddress || ImageSize > TaskMaximum - FirstGuestAddress) {
      errno = ENOMEM;
      return {};
    }

    std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> ExistingMappings;
    const int CaptureResult = AddressSpace.CaptureMappings(ExistingMappings);
    if (CaptureResult != 0) {
      errno = CaptureResult < 0 && CaptureResult != std::numeric_limits<int>::min() ? -CaptureResult : ENOMEM;
      return {};
    }

    std::vector<GuestRange> Ranges;
    if (ExistingMappings.size() > Ranges.max_size() || Handler.VMATracking.VMAs.size() > Ranges.max_size() - ExistingMappings.size()) {
      errno = ENOMEM;
      return {};
    }
    try {
      Ranges.reserve(ExistingMappings.size() + Handler.VMATracking.VMAs.size());
      for (const auto& Mapping : ExistingMappings) {
        const int Result = AddOccupiedRange(Ranges, Mapping.Base, Mapping.Length, TaskMaximum);
        if (Result != 0) {
          errno = -Result;
          return {};
        }
      }
      for (const auto& [Base, VMA] : Handler.VMATracking.VMAs) {
        if (VMA.Base != Base) {
          errno = EINVAL;
          return {};
        }
        const int Result = AddOccupiedRange(Ranges, VMA.Base, VMA.Length, TaskMaximum);
        if (Result != 0) {
          errno = -Result;
          return {};
        }
      }
    } catch (const std::bad_alloc&) {
      errno = ENOMEM;
      return {};
    } catch (const std::length_error&) {
      errno = ENOMEM;
      return {};
    }

    std::sort(Ranges.begin(), Ranges.end(), [](const GuestRange& LHS, const GuestRange& RHS) {
      return LHS.Begin < RHS.Begin || (LHS.Begin == RHS.Begin && LHS.End < RHS.End);
    });
    size_t MergedCount = 0;
    for (const GuestRange& Range : Ranges) {
      if (MergedCount == 0 || Ranges[MergedCount - 1].End < Range.Begin) {
        Ranges[MergedCount++] = Range;
      } else {
        Ranges[MergedCount - 1].End = std::max(Ranges[MergedCount - 1].End, Range.End);
      }
    }
    Ranges.resize(MergedCount);

    const uint64_t LowerBound = std::max(FirstGuestAddress, MinimumGuestAddress);
    const uint64_t Residue = MinPageVaddr & (Alignment - 1);
    uint64_t Candidate {};
    if (!AlignWithResidue(LowerBound, Alignment, Residue, Candidate)) {
      errno = ENOMEM;
      return {};
    }

    for (const GuestRange& Range : Ranges) {
      if (Candidate >= TaskMaximum || ImageSize > TaskMaximum - Candidate) {
        errno = ENOMEM;
        return {};
      }
      const uint64_t CandidateEnd = Candidate + ImageSize;
      if (Range.End <= Candidate) {
        continue;
      }
      if (Range.Begin >= CandidateEnd) {
        break;
      }

      const uint64_t NextMinimum = std::max(LowerBound, Range.End);
      if (!AlignWithResidue(NextMinimum, Alignment, Residue, Candidate)) {
        errno = ENOMEM;
        return {};
      }
    }

    if (Candidate >= TaskMaximum || ImageSize > TaskMaximum - Candidate) {
      errno = ENOMEM;
      return {};
    }
    return Candidate;
  }
#endif
} // namespace

std::optional<WasmELFImage> LoadWasmDynamicELFImage(int FD, std::span<const Elf64_Phdr> Headers, size_t BrkReserve,
                                                    SyscallMmapInterface* Handler, FEXCore::Core::InternalThreadState* Thread,
                                                    uint64_t GuestAddressLimit) {
  if (FD < 0 || Handler == nullptr || Headers.empty()) {
    errno = EINVAL;
    return {};
  }

  uint64_t MinPageVaddr = std::numeric_limits<uint64_t>::max();
  uint64_t MaxPageVaddr = 0;
  uint64_t MaxAlignment = 1;
  size_t LoadSegmentCount = 0;

  for (const Elf64_Phdr& Header : Headers) {
    if (Header.p_type != PT_LOAD) {
      continue;
    }

    if (Header.p_filesz > Header.p_memsz) {
      errno = ENOEXEC;
      return {};
    }
    if (Header.p_vaddr > std::numeric_limits<uint64_t>::max() - Header.p_memsz ||
        Header.p_offset > std::numeric_limits<uint64_t>::max() - Header.p_filesz) {
      errno = EOVERFLOW;
      return {};
    }
    if (Header.p_memsz > std::numeric_limits<size_t>::max() || Header.p_filesz > std::numeric_limits<size_t>::max()) {
      errno = EOVERFLOW;
      return {};
    }
    if (Header.p_filesz != 0 && (Header.p_offset & PageMask) != (Header.p_vaddr & PageMask)) {
      errno = ENOEXEC;
      return {};
    }
    if (Header.p_filesz != 0 && (Header.p_offset > static_cast<uint64_t>(std::numeric_limits<off_t>::max()) ||
                                 Header.p_filesz > static_cast<uint64_t>(std::numeric_limits<off_t>::max()) - Header.p_offset)) {
      errno = EOVERFLOW;
      return {};
    }
    if (Header.p_align > 1) {
      if (Header.p_align > std::numeric_limits<uintptr_t>::max() || (Header.p_align & (Header.p_align - 1)) != 0 ||
          (Header.p_vaddr & (Header.p_align - 1)) != (Header.p_offset & (Header.p_align - 1))) {
        errno = ENOEXEC;
        return {};
      }
      MaxAlignment = std::max(MaxAlignment, Header.p_align);
    }

    if (Header.p_memsz == 0) {
      continue;
    }

    uint64_t PageEnd {};
    if (!AlignUpToPage(Header.p_vaddr + Header.p_memsz, PageEnd)) {
      errno = EOVERFLOW;
      return {};
    }

    MinPageVaddr = std::min(MinPageVaddr, Header.p_vaddr & ~PageMask);
    MaxPageVaddr = std::max(MaxPageVaddr, PageEnd);
    ++LoadSegmentCount;
  }

  if (LoadSegmentCount == 0 || MinPageVaddr == std::numeric_limits<uint64_t>::max() || MaxPageVaddr <= MinPageVaddr) {
    errno = ENOEXEC;
    return {};
  }

  const uint64_t Span64 = MaxPageVaddr - MinPageVaddr;
  if (Span64 > std::numeric_limits<size_t>::max()) {
    errno = EOVERFLOW;
    return {};
  }

  size_t AlignedBrkReserve = BrkReserve;
  if (BrkReserve != 0) {
    const size_t Remainder = BrkReserve & static_cast<size_t>(PageMask);
    if (Remainder != 0) {
      const size_t Add = static_cast<size_t>(PageSize) - Remainder;
      if (BrkReserve > std::numeric_limits<size_t>::max() - Add) {
        errno = EOVERFLOW;
        return {};
      }
      AlignedBrkReserve += Add;
    }
  }

  const size_t Span = static_cast<size_t>(Span64);
  if (Span > std::numeric_limits<size_t>::max() - AlignedBrkReserve) {
    errno = EOVERFLOW;
    return {};
  }
  const size_t ImageAndBrkSize = Span + AlignedBrkReserve;
  if (ImageAndBrkSize == 0 || MinPageVaddr > std::numeric_limits<uintptr_t>::max() ||
      MaxPageVaddr > std::numeric_limits<uintptr_t>::max() || MaxAlignment - 1 > std::numeric_limits<size_t>::max()) {
    errno = EOVERFLOW;
    return {};
  }

#if defined(ARCHITECTURE_wasm64) && WAFEX_SOFTWARE_MAPPINGS
  if (Thread == nullptr || Thread->CTX == nullptr) {
    errno = EINVAL;
    return {};
  }

  auto* ConcreteHandler = static_cast<SyscallHandler*>(Handler);
  auto* ContextImpl = static_cast<FEXCore::Context::ContextImpl*>(Thread->CTX);
  FEXCore::CPU::WasmGuestAddressSpace* AddressSpace {};
  try {
    AddressSpace = &ContextImpl->GetWasmAddressSpace();
  } catch (const std::bad_alloc&) {
    errno = ENOMEM;
    return {};
  }

  const uint64_t PlacementAlignment = std::max(MaxAlignment, PageSize);
  std::optional<uint64_t> PlacementBase;
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(ConcreteHandler->VMATracking.Mutex, Thread);
    PlacementBase = SelectGuestPlacement(*AddressSpace, *ConcreteHandler, MinPageVaddr, ImageAndBrkSize, MinPageVaddr, PlacementAlignment,
                                         GuestAddressLimit);
  }
  if (!PlacementBase) {
    if (errno == 0) {
      errno = ENOMEM;
    }
    return {};
  }
  if (*PlacementBase < MinPageVaddr) {
    errno = EOVERFLOW;
    return {};
  }
  const uint64_t LoadBias = *PlacementBase - MinPageVaddr;
  if ((LoadBias & (PlacementAlignment - 1)) != 0) {
    errno = EOVERFLOW;
    return {};
  }

  const auto InstalledBrkBase = InstallWasmFixedELFImage(Thread->CTX, ConcreteHandler, Thread, FD, Headers, BrkReserve, LoadBias, true);
  if (!InstalledBrkBase) {
    if (errno == 0) {
      errno = ENOMEM;
    }
    return {};
  }

  return WasmELFImage {
    .LoadBias = static_cast<uintptr_t>(LoadBias),
    .AllocationBase = static_cast<uintptr_t>(*PlacementBase),
    .AllocationSize = ImageAndBrkSize,
    .BrkBase = *InstalledBrkBase,
  };
#else
  const size_t AlignmentPadding = static_cast<size_t>(MaxAlignment - 1);
  if (ImageAndBrkSize > std::numeric_limits<size_t>::max() - AlignmentPadding) {
    errno = EOVERFLOW;
    return {};
  }
  const size_t RequestedAllocationSize = ImageAndBrkSize + AlignmentPadding;
  const size_t AllocationRemainder = RequestedAllocationSize & static_cast<size_t>(PageMask);
  const size_t PagePadding = AllocationRemainder == 0 ? 0 : static_cast<size_t>(PageSize) - AllocationRemainder;
  if (RequestedAllocationSize > std::numeric_limits<size_t>::max() - PagePadding) {
    errno = EOVERFLOW;
    return {};
  }
  const size_t AllocationSize = RequestedAllocationSize + PagePadding;

  void* const Mapping = Handler->GuestMmap(Thread, nullptr, AllocationSize, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
  if (HasSyscallError(Mapping)) {
    errno = ErrorFromSyscallPointer(Mapping);
    return {};
  }

  AllocationRollback Rollback {Handler, Thread, Mapping, AllocationSize};
  const uintptr_t AllocationBase = reinterpret_cast<uintptr_t>(Mapping);
  if ((AllocationBase & static_cast<uintptr_t>(PageMask)) != 0) {
    errno = ENOMEM;
    return {};
  }
  if (AllocationBase > std::numeric_limits<uintptr_t>::max() - AllocationSize) {
    errno = EOVERFLOW;
    return {};
  }
  if (AllocationBase < MinPageVaddr) {
    errno = ENOMEM;
    return {};
  }

  const uintptr_t AlignmentMask = static_cast<uintptr_t>(MaxAlignment - 1);
  const uintptr_t MinPageResidue = static_cast<uintptr_t>(MinPageVaddr) & AlignmentMask;
  const uintptr_t RawBaseResidue = AllocationBase & AlignmentMask;
  const uintptr_t PlacementOffset = (MinPageResidue - RawBaseResidue) & AlignmentMask;
  if (PlacementOffset > AlignmentPadding || PlacementOffset > AllocationSize ||
      ImageAndBrkSize > AllocationSize - static_cast<size_t>(PlacementOffset)) {
    errno = EOVERFLOW;
    return {};
  }
  if (AllocationBase > std::numeric_limits<uintptr_t>::max() - PlacementOffset) {
    errno = EOVERFLOW;
    return {};
  }
  const uintptr_t PlacementBase = AllocationBase + PlacementOffset;
  if ((PlacementBase & static_cast<uintptr_t>(PageMask)) != 0 || PlacementBase > std::numeric_limits<uintptr_t>::max() - ImageAndBrkSize) {
    errno = EOVERFLOW;
    return {};
  }
  const uintptr_t LoadBias = PlacementBase - static_cast<uintptr_t>(MinPageVaddr);
  if ((LoadBias & AlignmentMask) != 0) {
    errno = EOVERFLOW;
    return {};
  }

  for (const Elf64_Phdr& Header : Headers) {
    if (Header.p_type != PT_LOAD || Header.p_memsz == 0) {
      continue;
    }

    const uintptr_t SegmentOffset = static_cast<uintptr_t>(Header.p_vaddr - MinPageVaddr);
    const uintptr_t SegmentAddress = PlacementBase + SegmentOffset;
    if (Header.p_filesz != 0 && !ReadExact(FD, SegmentAddress, Header.p_offset, Header.p_filesz)) {
      if (errno == 0) {
        errno = EIO;
      }
      return {};
    }
    if (Header.p_memsz > Header.p_filesz) {
      const uintptr_t BSSAddress = SegmentAddress + static_cast<uintptr_t>(Header.p_filesz);
      const size_t BSSSize = static_cast<size_t>(Header.p_memsz - Header.p_filesz);
      std::memset(reinterpret_cast<void*>(BSSAddress), 0, BSSSize);
    }
  }

  for (const Elf64_Phdr& Header : Headers) {
    if (Header.p_type != PT_LOAD || Header.p_memsz == 0) {
      continue;
    }

    uint64_t PageEnd {};
    if (!AlignUpToPage(Header.p_vaddr + Header.p_memsz, PageEnd)) {
      errno = EOVERFLOW;
      return {};
    }
    const uint64_t PageStartValue = Header.p_vaddr & ~PageMask;
    const uintptr_t PageStart = PlacementBase + static_cast<uintptr_t>(PageStartValue - MinPageVaddr);
    const size_t PageLength = static_cast<size_t>(PageEnd - PageStartValue);
    Handler->AddVirtualPage(Thread, PageStart, PageLength, ProtectionFromFlags(Header.p_flags));
  }

  const uintptr_t BrkBase = BrkReserve == 0 ? 0 : PlacementBase + Span;
  Rollback.Commit();
  return WasmELFImage {
    .LoadBias = LoadBias,
    .AllocationBase = AllocationBase,
    .AllocationSize = AllocationSize,
    .BrkBase = BrkBase,
  };
#endif
}
} // namespace FEX::HLE
