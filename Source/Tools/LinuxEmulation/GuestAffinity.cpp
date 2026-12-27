// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestAffinity.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
static_assert(sizeof(unsigned long) == sizeof(uint64_t));
static_assert(std::endian::native == std::endian::little);

struct FreeBuffer {
  void operator()(std::byte* Buffer) const noexcept {
    std::free(Buffer);
  }
};
using MallocBuffer = std::unique_ptr<std::byte, FreeBuffer>;

constexpr std::size_t kStackCPUMaskBytes = 128;

std::byte* AllocateCPUMaskBuffer(std::size_t Size, std::byte* StackBuffer, std::size_t StackCapacity, MallocBuffer& HeapBuffer,
                                 bool ZeroInit = false) noexcept {
  if (Size == 0) {
    return nullptr;
  }
  if (Size <= StackCapacity) {
    if (ZeroInit) {
      std::memset(StackBuffer, 0, Size);
    }
    return StackBuffer;
  }
  HeapBuffer.reset(static_cast<std::byte*>(ZeroInit ? std::calloc(1, Size) : std::malloc(Size)));
  return HeapBuffer.get();
}

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

bool ValidateGuestBuffer(uint64_t GuestAddress, std::size_t Size) noexcept {
  constexpr uint64_t MaxAddress = static_cast<uint64_t>(std::numeric_limits<uintptr_t>::max());
  return GuestAddress != 0 && GuestAddress <= MaxAddress && Size <= MaxAddress - GuestAddress;
}

uint64_t SchedGetAffinity(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint64_t Size, uint64_t GuestMask) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // The x86-64 kernel syscall takes an unsigned int length, even though the
  // userspace sched_getaffinity API spells it size_t.
  const uint32_t KernelLength = static_cast<uint32_t>(Size);
  if (KernelLength == 0) {
    std::byte Dummy {};
    errno = 0;
    const long Result =
      Wafex::HostSyscall(SYS_sched_getaffinity, static_cast<long>(PID), 0L, static_cast<long>(reinterpret_cast<uintptr_t>(&Dummy)));
    if (Result < 0) {
      const int HostError = errno;
      return ErrorResult(HostError == 0 ? EIO : HostError);
    }
    return static_cast<uint64_t>(Result);
  }

  if ((KernelLength & (sizeof(unsigned long) - 1)) != 0) {
    return ErrorResult(EINVAL);
  }

  // Linux rejects a too-small length before looking up PID. Probe only with
  // owned buffers, doubling after EINVAL until the normalized guest length is
  // reached. On the first successful call the kernel has written exactly its
  // returned byte count (the effective cpumask size); no host libc wrapper is
  // used because that wrapper returns zero instead of this count.
  std::size_t Capacity = std::min<std::size_t>(sizeof(unsigned long), KernelLength);
  alignas(unsigned long) std::byte StackMask[kStackCPUMaskBytes];
  MallocBuffer HeapMask {nullptr};
  for (;;) {
    std::byte* HostMask = AllocateCPUMaskBuffer(Capacity, StackMask, sizeof(StackMask), HeapMask);
    if (HostMask == nullptr) {
      return ErrorResult(ENOMEM);
    }

    errno = 0;
    const long Result =
      Wafex::HostSyscall(SYS_sched_getaffinity, static_cast<long>(PID), static_cast<long>(Capacity),
                           static_cast<long>(reinterpret_cast<uintptr_t>(HostMask)));
    if (Result < 0) {
      const int HostError = errno;
      if (HostError == EINVAL && Capacity < KernelLength) {
        Capacity = std::min<std::size_t>(static_cast<std::size_t>(KernelLength), Capacity * 2);
        continue;
      }
      return ErrorResult(HostError == 0 ? EIO : HostError);
    }

    if (static_cast<uint64_t>(Result) > Capacity) {
      return ErrorResult(EIO);
    }

    if (Result != 0 &&
        (!ValidateGuestBuffer(GuestMask, static_cast<std::size_t>(Result)) ||
         Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestMask)), HostMask, static_cast<std::size_t>(Result)) != 0)) {
      return ErrorResult(EFAULT);
    }
    return static_cast<uint64_t>(Result);
  }
}

int QueryHostCPUMaskSize(uint32_t* MaskSize) noexcept {
  static std::atomic<uint32_t> CachedHostCPUMaskSize {0};
  const uint32_t Cached = CachedHostCPUMaskSize.load(std::memory_order_relaxed);
  if (Cached != 0) {
    *MaskSize = Cached;
    return 0;
  }

  uint32_t Capacity = sizeof(unsigned long);
  alignas(unsigned long) std::byte StackMask[kStackCPUMaskBytes];
  MallocBuffer HeapMask {nullptr};
  for (;;) {
    std::byte* HostMask = AllocateCPUMaskBuffer(Capacity, StackMask, sizeof(StackMask), HeapMask);
    if (HostMask == nullptr) {
      return ENOMEM;
    }

    errno = 0;
    const long Result =
      Wafex::HostSyscall(SYS_sched_getaffinity, static_cast<long>(::getpid()), static_cast<long>(Capacity),
                           static_cast<long>(reinterpret_cast<uintptr_t>(HostMask)));
    if (Result >= 0) {
      if (Result == 0 || static_cast<uint64_t>(Result) > Capacity) {
        return EIO;
      }
      const uint32_t Resolved = static_cast<uint32_t>(Result);
      CachedHostCPUMaskSize.store(Resolved, std::memory_order_relaxed);
      *MaskSize = Resolved;
      return 0;
    }

    const int HostError = errno;
    if (HostError != EINVAL || Capacity > std::numeric_limits<uint32_t>::max() / 2) {
      return HostError == 0 ? EIO : HostError;
    }
    Capacity *= 2;
  }
}

// setup_nr_cpu_ids() uses highest_set(cpu_possible_mask) + 1. The standard
// CPU-list sysfs file describes that same mask, so it gives an exact boundary
// where the native 8-byte syscall length cannot represent i386's 4-byte ABI.
int QueryPossibleCPUNRIDs(uint32_t* NRCPUs) noexcept {
  static std::atomic<uint32_t> CachedPossibleCPUNRIDs {0};
  const uint32_t Cached = CachedPossibleCPUNRIDs.load(std::memory_order_relaxed);
  if (Cached != 0) {
    *NRCPUs = Cached;
    return 0;
  }

  constexpr char Path[] = "/sys/devices/system/cpu/possible";
  const int FD = ::open(Path, O_RDONLY | O_CLOEXEC);
  if (FD < 0) {
    return errno == 0 ? EOPNOTSUPP : errno;
  }

  std::array<char, 4096> Text {};
  std::size_t Used {};
  int ReadError {};
  while (Used < Text.size()) {
    const ssize_t Result = ::read(FD, Text.data() + Used, Text.size() - Used);
    if (Result > 0) {
      Used += static_cast<std::size_t>(Result);
      continue;
    }
    if (Result == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    ReadError = errno == 0 ? EOPNOTSUPP : errno;
    break;
  }

  if (ReadError == 0 && Used == Text.size()) {
    char Extra {};
    const ssize_t Result = ::read(FD, &Extra, sizeof(Extra));
    if (Result != 0) {
      ReadError = Result < 0 && errno != 0 ? errno : EOVERFLOW;
    }
  }
  (void)::close(FD);
  if (ReadError != 0 || Used == 0) {
    return EOPNOTSUPP;
  }

  std::size_t Offset {};
  uint32_t HighestCPU {};
  bool SawCPU {};
  auto ParseNumber = [&Text, Used, &Offset](uint32_t* Value) noexcept {
    if (Offset >= Used || Text[Offset] < '0' || Text[Offset] > '9') {
      return false;
    }
    uint64_t Number {};
    do {
      Number = Number * 10 + static_cast<unsigned>(Text[Offset] - '0');
      if (Number > std::numeric_limits<uint32_t>::max()) {
        return false;
      }
      ++Offset;
    } while (Offset < Used && Text[Offset] >= '0' && Text[Offset] <= '9');
    *Value = static_cast<uint32_t>(Number);
    return true;
  };

  while (Offset < Used) {
    if (Text[Offset] == '\n') {
      ++Offset;
      continue;
    }

    uint32_t First {};
    if (!ParseNumber(&First)) {
      return EOPNOTSUPP;
    }
    uint32_t Last = First;
    if (Offset < Used && Text[Offset] == '-') {
      ++Offset;
      if (!ParseNumber(&Last) || Last < First) {
        return EOPNOTSUPP;
      }
    }
    HighestCPU = SawCPU ? std::max(HighestCPU, Last) : Last;
    SawCPU = true;

    if (Offset == Used || Text[Offset] == '\n') {
      continue;
    }
    if (Text[Offset] != ',') {
      return EOPNOTSUPP;
    }
    ++Offset;
    if (Offset == Used || Text[Offset] < '0' || Text[Offset] > '9') {
      return EOPNOTSUPP;
    }
  }

  if (!SawCPU || HighestCPU == std::numeric_limits<uint32_t>::max()) {
    return EOPNOTSUPP;
  }
  const uint32_t Resolved = HighestCPU + 1;
  CachedPossibleCPUNRIDs.store(Resolved, std::memory_order_relaxed);
  *NRCPUs = Resolved;
  return 0;
}

uint64_t SchedGetAffinity32(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint32_t Size, uint64_t GuestMask) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // compat_get_user_cpu_mask checks the bit count before PID lookup, followed
  // by its four-byte compat_ulong_t alignment rule.
  if ((Size & (sizeof(uint32_t) - 1)) != 0) {
    return ErrorResult(EINVAL);
  }
  if (Size == 0) {
    return ErrorResult(EINVAL);
  }

  uint32_t HostMaskSize {};
  const int QueryError = QueryHostCPUMaskSize(&HostMaskSize);
  if (QueryError != 0) {
    return ErrorResult(QueryError);
  }

  const uint32_t GuestBits = Size * 8U; // Match compat.c's unsigned-int multiplication.
  const uint64_t MinimumBits = static_cast<uint64_t>(HostMaskSize - sizeof(unsigned long)) * 8;
  const uint64_t MaximumBits = static_cast<uint64_t>(HostMaskSize) * 8;
  if (GuestBits <= MinimumBits) {
    return ErrorResult(EINVAL);
  }
  if (GuestBits < MaximumBits) {
    uint32_t NRCPUs {};
    if (QueryPossibleCPUNRIDs(&NRCPUs) != 0) {
      // The native syscall rounds lengths to 8-byte words. At this ambiguous
      // 4-byte boundary it cannot faithfully answer compat's nr_cpu_ids check.
      return ErrorResult(EOPNOTSUPP);
    }
    if (GuestBits < NRCPUs) {
      return ErrorResult(EINVAL);
    }
  }

  alignas(unsigned long) std::byte StackMask[kStackCPUMaskBytes];
  MallocBuffer HeapMask {nullptr};
  std::byte* HostMask = AllocateCPUMaskBuffer(HostMaskSize, StackMask, sizeof(StackMask), HeapMask);
  if (HostMask == nullptr) {
    return ErrorResult(ENOMEM);
  }
  errno = 0;
  const long Result =
    Wafex::HostSyscall(SYS_sched_getaffinity, static_cast<long>(PID), static_cast<long>(HostMaskSize),
                         static_cast<long>(reinterpret_cast<uintptr_t>(HostMask)));
  if (Result < 0) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  if (static_cast<uint64_t>(Result) > HostMaskSize) {
    return ErrorResult(EIO);
  }

  // compat_put_bitmap expands 32-bit words into host words, preserving the
  // same little-endian byte sequence; only retlen is copied to the guest.
  const std::size_t CopySize = std::min<std::size_t>(Size, HostMaskSize);
  if (CopySize != 0 &&
      (!ValidateGuestBuffer(GuestMask, CopySize) ||
       Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestMask)), HostMask, CopySize) != 0)) {
    return ErrorResult(EFAULT);
  }
  return CopySize;
}

uint64_t SchedSetAffinity(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint32_t Size, uint64_t GuestMask, bool Compat32) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  uint32_t HostMaskSize {};
  const int QueryError = QueryHostCPUMaskSize(&HostMaskSize);
  if (QueryError != 0) {
    return ErrorResult(QueryError);
  }

  alignas(unsigned long) std::byte StackMask[kStackCPUMaskBytes];
  MallocBuffer HeapMask {nullptr};
  std::byte* HostMask = AllocateCPUMaskBuffer(HostMaskSize, StackMask, sizeof(StackMask), HeapMask, true);
  if (HostMask == nullptr) {
    return ErrorResult(ENOMEM);
  }

  std::size_t CopySize = std::min<std::size_t>(Size, HostMaskSize);
  if (Compat32 && Size < HostMaskSize) {
    // compat_get_bitmap rounds its input to a 32-bit word before user access.
    CopySize = std::min<std::size_t>((static_cast<std::size_t>(Size) + 3) & ~std::size_t {3}, HostMaskSize);
  }
  if (CopySize != 0 &&
      (!ValidateGuestBuffer(GuestMask, CopySize) ||
       Wasm64CopyFromUser(HostMask, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestMask)), CopySize) != 0)) {
    return ErrorResult(EFAULT);
  }

  // Pass a full owned mask so the kernel performs ordinary pid, permission,
  // and CPU-availability checks after guest copyin has succeeded.
  errno = 0;
  const long Result =
    Wafex::HostSyscall(SYS_sched_setaffinity, static_cast<long>(PID), static_cast<long>(HostMaskSize),
                         static_cast<long>(reinterpret_cast<uintptr_t>(HostMask)));
  if (Result < 0) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  return static_cast<uint64_t>(Result);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSchedGetaffinity(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint64_t Size,
                                                                        uint64_t GuestMask) {
  return SchedGetAffinity(Frame, PID, Size, GuestMask);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSchedGetaffinity32(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint32_t Size,
                                                                          uint64_t GuestMask) {
  return SchedGetAffinity32(Frame, PID, Size, GuestMask);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSchedSetaffinity(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint64_t Size,
                                                                        uint64_t GuestMask) {
  return SchedSetAffinity(Frame, PID, static_cast<uint32_t>(Size), GuestMask, false);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSchedSetaffinity32(FEXCore::Core::CpuStateFrame* Frame, int32_t PID, uint32_t Size,
                                                                          uint64_t GuestMask) {
  return SchedSetAffinity(Frame, PID, Size, GuestMask, true);
}
