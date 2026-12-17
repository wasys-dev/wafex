// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSchedulerAttributes.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
// Linux x86-64 sched_attr ABI: v0 is 48 bytes, v1 appends the two 32-bit
// utilization fields for a total of 56 bytes. Keep the wire representation
// explicit instead of passing a guest pointer to the host syscall.
struct alignas(8) GuestSchedAttr {
  uint32_t Size;
  uint32_t Policy;
  uint64_t Flags;
  int32_t Nice;
  uint32_t Priority;
  uint64_t Runtime;
  uint64_t Deadline;
  uint64_t Period;
  uint32_t UtilMin;
  uint32_t UtilMax;
};

constexpr uint32_t SchedAttrSizeV0 = 48;
constexpr uint32_t SchedAttrSizeV1 = 56;
constexpr uint32_t X86GuestPageSize = 4096;
constexpr uint64_t SchedFlagUtilClamp = 0x20 | 0x40;
constexpr size_t GuestCopyChunkSize = 4096;

enum class ZeroTailResult {
  Zero,
  Nonzero,
  Fault,
};

static_assert(sizeof(void*) == sizeof(uint64_t));
static_assert(sizeof(unsigned long) == sizeof(uint64_t));
static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(GuestSchedAttr) == SchedAttrSizeV1);
static_assert(alignof(GuestSchedAttr) == 8);
static_assert(offsetof(GuestSchedAttr, Size) == 0);
static_assert(offsetof(GuestSchedAttr, Policy) == 4);
static_assert(offsetof(GuestSchedAttr, Flags) == 8);
static_assert(offsetof(GuestSchedAttr, Nice) == 16);
static_assert(offsetof(GuestSchedAttr, Priority) == 20);
static_assert(offsetof(GuestSchedAttr, Runtime) == 24);
static_assert(offsetof(GuestSchedAttr, Deadline) == 32);
static_assert(offsetof(GuestSchedAttr, Period) == 40);
static_assert(offsetof(GuestSchedAttr, UtilMin) == 48);
static_assert(offsetof(GuestSchedAttr, UtilMax) == 52);

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

bool CopyFromGuest(uint64_t GuestAddress, void* Destination, size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress == 0 || GuestAddress > std::numeric_limits<uintptr_t>::max() ||
      Size > std::numeric_limits<uintptr_t>::max() - GuestAddress) {
    return false;
  }
  return Wasm64CopyFromUser(Destination, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestAddress)), Size) == 0;
}

bool CopyToGuest(uint64_t GuestAddress, const void* Source, size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress == 0 || GuestAddress > std::numeric_limits<uintptr_t>::max() ||
      Size > std::numeric_limits<uintptr_t>::max() - GuestAddress) {
    return false;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestAddress)), Source, Size) == 0;
}

uint64_t CaptureSyscallError() noexcept {
  const int Error = errno;
  return ErrorResult(Error != 0 ? Error : EIO);
}

void BestEffortWriteRequiredSize(uint64_t GuestAttr) noexcept {
  constexpr uint32_t RequiredSize = sizeof(GuestSchedAttr);
  // sched_copy_attr() ignores put_user's result and still returns -E2BIG.
  (void)CopyToGuest(GuestAttr, &RequiredSize, sizeof(RequiredSize));
}

ZeroTailResult CheckZeroedTail(uint64_t GuestTail, size_t TailSize) noexcept {
  if (TailSize == 0) {
    return ZeroTailResult::Zero;
  }
  if (TailSize > std::numeric_limits<uint64_t>::max() - GuestTail) {
    return ZeroTailResult::Fault;
  }

  constexpr size_t WordSize = sizeof(unsigned long);
  const size_t InitialAlignment = static_cast<size_t>(GuestTail & (WordSize - 1));
  uint64_t Cursor = GuestTail - InitialAlignment;
  size_t Remaining = TailSize + InitialAlignment;
  bool FirstWord = true;

  // Match check_zeroed_user's aligned-word scan closely: a nonzero word stops
  // the check immediately, while a failing word copy returns EFAULT.
  while (Remaining != 0) {
    std::array<std::byte, WordSize> Word {};
    if (!CopyFromGuest(Cursor, Word.data(), Word.size())) {
      return ZeroTailResult::Fault;
    }

    const size_t Begin = FirstWord ? InitialAlignment : 0;
    const size_t End = std::min(WordSize, Remaining);
    for (size_t Index = Begin; Index < End; ++Index) {
      if (Word[Index] != std::byte {}) {
        return ZeroTailResult::Nonzero;
      }
    }

    if (Remaining <= WordSize) {
      break;
    }
    Remaining -= WordSize;
    Cursor += WordSize;
    FirstWord = false;
  }
  return ZeroTailResult::Zero;
}

bool ZeroGuestRange(uint64_t GuestAddress, size_t Size) noexcept {
  std::array<std::byte, GuestCopyChunkSize> Zeros {};
  size_t Offset = 0;
  while (Offset < Size) {
    if (Offset > std::numeric_limits<uint64_t>::max() - GuestAddress) {
      return false;
    }
    const size_t Chunk = std::min(Zeros.size(), Size - Offset);
    if (!CopyToGuest(GuestAddress + Offset, Zeros.data(), Chunk)) {
      return false;
    }
    Offset += Chunk;
  }
  return true;
}

bool CopyGuestAttr(uint64_t GuestAttr, uint32_t Size, GuestSchedAttr& Attr) noexcept {
  const size_t CopySize = std::min<size_t>(Size, sizeof(Attr));
  return CopyFromGuest(GuestAttr, &Attr, CopySize);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSchedSetattr64(FEXCore::Core::CpuStateFrame* Frame, int32_t PID,
                                                                         uint64_t GuestAttr, uint32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Preserve sys_sched_setattr's argument-validation order.
  if (GuestAttr == 0 || PID < 0 || Flags != 0) {
    return ErrorResult(EINVAL);
  }

  uint32_t UserSize {};
  if (!CopyFromGuest(GuestAttr, &UserSize, sizeof(UserSize))) {
    return ErrorResult(EFAULT);
  }
  const uint32_t EffectiveSize = UserSize == 0 ? SchedAttrSizeV0 : UserSize;
  if (EffectiveSize < SchedAttrSizeV0 || EffectiveSize > X86GuestPageSize) {
    BestEffortWriteRequiredSize(GuestAttr);
    return ErrorResult(E2BIG);
  }

  if (GuestAttr > std::numeric_limits<uint64_t>::max() - SchedAttrSizeV1) {
    return ErrorResult(EFAULT);
  }
  if (EffectiveSize > SchedAttrSizeV1) {
    const auto TailResult = CheckZeroedTail(GuestAttr + SchedAttrSizeV1, EffectiveSize - SchedAttrSizeV1);
    if (TailResult == ZeroTailResult::Fault) {
      return ErrorResult(EFAULT);
    }
    if (TailResult == ZeroTailResult::Nonzero) {
      BestEffortWriteRequiredSize(GuestAttr);
      return ErrorResult(E2BIG);
    }
  }

  GuestSchedAttr Attr {};
  if (!CopyGuestAttr(GuestAttr, EffectiveSize, Attr)) {
    return ErrorResult(EFAULT);
  }
  if ((Attr.Flags & SchedFlagUtilClamp) != 0 && EffectiveSize < SchedAttrSizeV1) {
    return ErrorResult(EINVAL);
  }

  // The host syscall must see a complete owned structure regardless of the
  // guest's older or newer advertised size.
  Attr.Size = sizeof(Attr);
  errno = 0;
  const long Result =
    Wafex::HostSyscall(static_cast<long>(SYS_sched_setattr), static_cast<long>(PID),
                         static_cast<long>(reinterpret_cast<uintptr_t>(&Attr)), static_cast<long>(Flags));
  if (Result == -1) {
    return CaptureSyscallError();
  }
  return static_cast<uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSchedGetattr64(FEXCore::Core::CpuStateFrame* Frame, int32_t PID,
                                                                         uint64_t GuestAttr, uint32_t Size, uint32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Match sched_getattr's initial argument checks before task lookup and
  // permission checks in the kernel.
  if (GuestAttr == 0 || PID < 0 || Size < SchedAttrSizeV0 || Size > X86GuestPageSize) {
    return ErrorResult(EINVAL);
  }

  GuestSchedAttr Attr {};
  Attr.Size = sizeof(Attr);
  // Always ask the kernel for exactly our owned wire size. Passing the guest
  // size here could make copy_struct_to_user clear past this local object.
  errno = 0;
  const long Result =
    Wafex::HostSyscall(static_cast<long>(SYS_sched_getattr), static_cast<long>(PID),
                         static_cast<long>(reinterpret_cast<uintptr_t>(&Attr)), static_cast<long>(sizeof(Attr)),
                         static_cast<long>(Flags));
  if (Result == -1) {
    return CaptureSyscallError();
  }

  Attr.Size = std::min<uint32_t>(Size, sizeof(Attr));
  if (Size > sizeof(Attr)) {
    if (GuestAttr > std::numeric_limits<uint64_t>::max() - sizeof(Attr) ||
        !ZeroGuestRange(GuestAttr + sizeof(Attr), Size - sizeof(Attr))) {
      return ErrorResult(EFAULT);
    }
  }

  const size_t CopySize = std::min<size_t>(Size, sizeof(Attr));
  if (!CopyToGuest(GuestAttr, &Attr, CopySize)) {
    return ErrorResult(EFAULT);
  }
  return static_cast<uint64_t>(Result);
}
