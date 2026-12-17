// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestFileClone.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <linux/fs.h>
#include <sys/syscall.h>

namespace {
struct alignas(8) FileCloneRangeX64 {
  std::int64_t SourceFD;
  std::uint64_t SourceOffset;
  std::uint64_t SourceLength;
  std::uint64_t DestinationOffset;
};

struct alignas(8) FileDedupeRangeHeaderX64 {
  std::uint64_t SourceOffset;
  std::uint64_t SourceLength;
  std::uint16_t DestinationCount;
  std::uint16_t Reserved1;
  std::uint32_t Reserved2;
};

struct alignas(8) FileDedupeRangeInfoX64 {
  std::int64_t DestinationFD;
  std::uint64_t DestinationOffset;
  std::uint64_t BytesDeduped;
  std::int32_t Status;
  std::uint32_t Reserved;
};

static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));
static_assert(sizeof(FileCloneRangeX64) == 32);
static_assert(offsetof(FileCloneRangeX64, SourceFD) == 0);
static_assert(offsetof(FileCloneRangeX64, SourceOffset) == 8);
static_assert(offsetof(FileCloneRangeX64, SourceLength) == 16);
static_assert(offsetof(FileCloneRangeX64, DestinationOffset) == 24);
static_assert(sizeof(FileDedupeRangeHeaderX64) == 24);
static_assert(offsetof(FileDedupeRangeHeaderX64, DestinationCount) == 16);
static_assert(sizeof(FileDedupeRangeInfoX64) == 32);
static_assert(offsetof(FileDedupeRangeInfoX64, BytesDeduped) == 16);
static_assert(offsetof(FileDedupeRangeInfoX64, Status) == 24);
static_assert(FICLONERANGE == 0x4020940dU);
static_assert(FIDEDUPERANGE == 0xc0189436U);

// The guest x86-64 kernel uses 4 KiB PAGE_SIZE for FIDEDUPERANGE's cap. Keep
// the full-size owned request bounded to that ABI even when the Wasm host page
// size is larger.
constexpr std::size_t GuestKernelPageSize = 4096;
constexpr std::size_t MaximumDedupeCount = (GuestKernelPageSize - sizeof(FileDedupeRangeHeaderX64)) / sizeof(FileDedupeRangeInfoX64);
constexpr std::size_t DedupeInputCountOffset = offsetof(FileDedupeRangeHeaderX64, DestinationCount);
constexpr std::size_t DedupeBufferSize = GuestKernelPageSize;

static_assert(MaximumDedupeCount == 127);
static_assert(sizeof(FileDedupeRangeHeaderX64) + MaximumDedupeCount * sizeof(FileDedupeRangeInfoX64) <= GuestKernelPageSize);
static_assert(sizeof(FileDedupeRangeHeaderX64) + (MaximumDedupeCount + 1) * sizeof(FileDedupeRangeInfoX64) > GuestKernelPageSize);

#if !defined(SYS_ioctl)
#error "Wasm64 file clone ioctls require SYS_ioctl"
#endif

std::uint64_t NegativeErrno(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

void* InvalidHostPointer() noexcept {
  return reinterpret_cast<void*>(std::numeric_limits<std::uintptr_t>::max());
}

long RawIoctl(std::int32_t FD, std::uint32_t Command, void* Argument) noexcept {
  errno = 0;
  return Wafex::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command),
                              static_cast<long>(reinterpret_cast<std::uintptr_t>(Argument)));
}

std::uint64_t FinishSyscall(long Result) noexcept {
  if (Result == -1) {
    const int Error = errno;
    return NegativeErrno(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}

void* GuestPointer(std::uint64_t Address) noexcept {
  return reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address));
}

bool IsValidGuestRange(std::uint64_t Address, std::size_t Size) noexcept {
  return Size == 0 || (Address != 0 && Address <= std::numeric_limits<std::uintptr_t>::max() - Size);
}

} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestFileCloneIoctl64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command, std::uint64_t GuestArgument) {
  if (Frame == nullptr) {
    return NegativeErrno(EFAULT);
  }
  if (Command != FICLONERANGE && Command != FIDEDUPERANGE) {
    return NegativeErrno(ENOTTY);
  }
  if (FD < 0) {
    return NegativeErrno(EBADF);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  if (Command == FICLONERANGE) {
    FileCloneRangeX64 Range {};
    void* HostArgument = &Range;
    if (!IsValidGuestRange(GuestArgument, sizeof(Range)) ||
        Wasm64CopyFromUser(&Range, GuestPointer(GuestArgument), sizeof(Range)) != 0) {
      // Keep descriptor and security checks in the kernel before its usercopy
      // reports the invalid ioctl argument.
      HostArgument = InvalidHostPointer();
    }
    return FinishSyscall(RawIoctl(FD, Command, HostArgument));
  }

  std::uint16_t DestinationCount {};
  if (!IsValidGuestRange(GuestArgument, sizeof(FileDedupeRangeHeaderX64)) ||
      Wasm64CopyFromUser(&DestinationCount, GuestPointer(GuestArgument + DedupeInputCountOffset), sizeof(DestinationCount)) != 0) {
    // The kernel reads dest_count after checking the ioctl FD and security
    // hook. Let its uaccess path preserve that order.
    return FinishSyscall(RawIoctl(FD, Command, InvalidHostPointer()));
  }

  if (DestinationCount > MaximumDedupeCount) {
    // The guest kernel returns -ENOMEM when this flex-array exceeds its 4 KiB
    // PAGE_SIZE. A Wasm host may use 64 KiB pages, so use a guaranteed-oversize
    // count and let the kernel perform the same count/size check before it
    // tries to copy the rest of the request.
    FileDedupeRangeHeaderX64 OversizedHeader {};
    OversizedHeader.DestinationCount = std::numeric_limits<std::uint16_t>::max();
    return FinishSyscall(RawIoctl(FD, Command, &OversizedHeader));
  }

  const std::size_t RequestSize = sizeof(FileDedupeRangeHeaderX64) + static_cast<std::size_t>(DestinationCount) * sizeof(FileDedupeRangeInfoX64);
  alignas(8) std::array<std::byte, DedupeBufferSize> OwnedRequest {};
  void* HostArgument = OwnedRequest.data();
  if (!IsValidGuestRange(GuestArgument, RequestSize) ||
      Wasm64CopyFromUser(OwnedRequest.data(), GuestPointer(GuestArgument), RequestSize) != 0) {
    // The kernel's full memdup_user happens after dest_count and the guest
    // size cap. A bad pointer still follows its FD/security path and returns
    // EFAULT without running per-destination operations.
    HostArgument = InvalidHostPointer();
  }

  const long Result = RawIoctl(FD, Command, HostArgument);
  if (Result != 0) {
    return FinishSyscall(Result);
  }

  // Linux performs dedupe before copying the result array back. A guest
  // copyout fault therefore does not roll back work already done by the
  // filesystem. Match copy_to_user by exposing any prefix written before a
  // later guest mapping or protection fault.
  if (!IsValidGuestRange(GuestArgument, RequestSize) ||
      Wasm64CopyToUserPartial(GuestPointer(GuestArgument), OwnedRequest.data(), RequestSize) != 0) {
    return NegativeErrno(EFAULT);
  }
  return 0;
}
