// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSemaphore.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <sys/sem.h>
#include <sys/syscall.h>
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

enum class TimeoutLayout : uint8_t {
  None,
  Time32,
  Time64,
};

static_assert(sizeof(void*) == sizeof(uint64_t));
static_assert(sizeof(unsigned long) == sizeof(uint64_t));
static_assert(sizeof(size_t) == sizeof(uint64_t));
static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(struct sembuf) == 6);
static_assert(offsetof(struct sembuf, sem_num) == 0);
static_assert(offsetof(struct sembuf, sem_op) == 2);
static_assert(offsetof(struct sembuf, sem_flg) == 4);
static_assert(sizeof(KernelTimespec64) == 16);
static_assert(alignof(KernelTimespec64) == 8);
static_assert(offsetof(KernelTimespec64, Seconds) == 0);
static_assert(offsetof(KernelTimespec64, Nanoseconds) == 8);
static_assert(sizeof(KernelTimespec32) == 8);
static_assert(offsetof(KernelTimespec32, Seconds) == 0);
static_assert(offsetof(KernelTimespec32, Nanoseconds) == 4);

constexpr size_t FastStagingOperationCount = 64;

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

uint64_t SyscallError() noexcept {
  const int Error = errno;
  return ErrorResult(Error != 0 ? Error : EIO);
}

bool GuestRangeFits(uint64_t Address, size_t Size) noexcept {
  return Address != 0 && Address <= UINTPTR_MAX && Size <= UINTPTR_MAX - Address;
}

uint64_t RunSemaphoreOperations(FEXCore::Core::CpuStateFrame* Frame, int32_t SemID, uint64_t GuestOperations, uint64_t OperationCount,
                                uint64_t GuestTimeout, TimeoutLayout TimeoutFormat) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  KernelTimespec64 Timeout {};
  const KernelTimespec64* TimeoutPointer {};
  if (TimeoutFormat != TimeoutLayout::None && GuestTimeout != 0) {
    if (TimeoutFormat == TimeoutLayout::Time32) {
      KernelTimespec32 GuestTimeout32 {};
      if (!GuestRangeFits(GuestTimeout, sizeof(GuestTimeout32)) ||
          Wasm64CopyFromUser(&GuestTimeout32, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestTimeout)), sizeof(GuestTimeout32)) != 0) {
        return ErrorResult(EFAULT);
      }
      Timeout.Seconds = GuestTimeout32.Seconds;
      Timeout.Nanoseconds = GuestTimeout32.Nanoseconds;
    } else {
      if (!GuestRangeFits(GuestTimeout, sizeof(Timeout)) ||
          Wasm64CopyFromUser(&Timeout, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestTimeout)), sizeof(Timeout)) != 0) {
        return ErrorResult(EFAULT);
      }
    }
    TimeoutPointer = &Timeout;
  }

  // The x86-64 syscall parameter is unsigned int: high guest register bits are
  // truncated by the kernel before its SEMOPM and zero-count checks.
  const uint32_t Count = static_cast<uint32_t>(OperationCount);
  const long TimeoutAddress = TimeoutPointer == nullptr ? 0 : static_cast<long>(reinterpret_cast<uintptr_t>(TimeoutPointer));

  // Ask the kernel to validate its namespace's current SEMOPM limit before
  // touching the guest operations. A deliberately invalid host pointer reaches
  // the kernel's operations-copy stage only when the count is accepted. This
  // adds one syscall but preserves the runtime-configurable limit and Linux's
  // timeout -> count -> operations-pointer error ordering.
  errno = 0;
  const long ProbeResult =
    Wafex::HostSyscall(SYS_semtimedop, SemID, static_cast<long>(std::numeric_limits<uintptr_t>::max()), Count, TimeoutAddress);
  if (ProbeResult != -1) {
    // The probe must fail at copy_from_user; it must never be mistaken for the
    // requested semaphore operation.
    return ErrorResult(EIO);
  }
  const int ProbeError = errno;
  if (ProbeError != EFAULT) {
    return ErrorResult(ProbeError != 0 ? ProbeError : EIO);
  }

  const size_t OperationBytes = static_cast<size_t>(Count) * sizeof(struct sembuf);

  // This buffer size is only a small-operation staging optimization. The
  // permitted operation count is checked dynamically by the kernel above.
  std::array<struct sembuf, FastStagingOperationCount> FastOperations {};
  std::unique_ptr<struct sembuf[]> AllocatedOperations;
  struct sembuf* Operations = FastOperations.data();
  if (Count > FastOperations.size()) {
    AllocatedOperations.reset(new (std::nothrow) struct sembuf[Count]);
    if (!AllocatedOperations) {
      return ErrorResult(ENOMEM);
    }
    Operations = AllocatedOperations.get();
  }

  if (OperationBytes != 0 &&
      (!GuestRangeFits(GuestOperations, OperationBytes) ||
       Wasm64CopyFromUser(Operations, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestOperations)), OperationBytes) != 0)) {
    return ErrorResult(EFAULT);
  }

  errno = 0;
  const long Result =
    Wafex::HostSyscall(SYS_semtimedop, SemID, static_cast<long>(reinterpret_cast<uintptr_t>(Operations)), Count, TimeoutAddress);
  if (Result == -1) {
    return SyscallError();
  }
  return static_cast<uint64_t>(Result);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSemop64(FEXCore::Core::CpuStateFrame* Frame, int32_t SemID, uint64_t GuestOperations,
                                                               uint64_t OperationCount) {
  return RunSemaphoreOperations(Frame, SemID, GuestOperations, OperationCount, 0, TimeoutLayout::None);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSemtimedop64(
  FEXCore::Core::CpuStateFrame* Frame, int32_t SemID, uint64_t GuestOperations, uint64_t OperationCount, uint64_t GuestTimeout) {
  return RunSemaphoreOperations(Frame, SemID, GuestOperations, OperationCount, GuestTimeout, TimeoutLayout::Time64);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSemtimedop32(
  FEXCore::Core::CpuStateFrame* Frame, int32_t SemID, uint64_t GuestOperations, uint64_t OperationCount, uint64_t GuestTimeout) {
  return RunSemaphoreOperations(Frame, SemID, GuestOperations, OperationCount, GuestTimeout, TimeoutLayout::Time32);
}
