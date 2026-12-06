// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestSelect.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/UserMemory.h"

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <sys/select.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <utility>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm x86-64 select ABI requires 64-bit pointers");
static_assert(sizeof(unsigned long) == sizeof(std::uint64_t), "Linux64 fd_set words must be 64 bits");
static_assert(sizeof(struct timeval) == 16, "Linux x86-64 timeval ABI must be 16 bytes");
static_assert(sizeof(time_t) == sizeof(std::int64_t), "Linux64 select time_t must be 64 bits");
static_assert(offsetof(struct timeval, tv_sec) == 0);
static_assert(offsetof(struct timeval, tv_usec) == 8);
static_assert(sizeof(((struct timeval*)nullptr)->tv_sec) == sizeof(std::int64_t));
static_assert(sizeof(((struct timeval*)nullptr)->tv_usec) == sizeof(std::int64_t));
static_assert(sizeof(struct timespec) == 16, "Linux64 pselect6 timespec ABI must be 16 bytes");
static_assert(offsetof(struct timespec, tv_sec) == 0);
static_assert(offsetof(struct timespec, tv_nsec) == 8);

#if !defined(SYS_pselect6)
#error "Wasm64 select compatibility requires the Linux pselect6 syscall"
#endif

#if defined(ARCHITECTURE_wasm64)
namespace FEX::HLE {
void FEXWasmFlushDeferredHostSignalMask();
}
#endif

namespace {
void FlushDeferredHostSignalMask() {
#if defined(ARCHITECTURE_wasm64)
  FEX::HLE::FEXWasmFlushDeferredHostSignalMask();
#endif
}
} // namespace

namespace {
constexpr std::size_t kStackFDSetWords = 16; // 1024 FDs (128 bytes)
using OwnedBuffer = std::unique_ptr<void, decltype(&std::free)>;

struct GuestFDSet {
  std::uint64_t GuestAddress {};
  std::array<std::uint64_t, kStackFDSetWords> StackWords {};
  OwnedBuffer Buffer {nullptr, &std::free};
  void* Data {};

  void* HostPointer() const noexcept {
    return Data;
  }
};

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

long HostAddress(const void* Pointer) noexcept {
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(Pointer));
}

bool GuestRangeFits(std::uint64_t Address, std::size_t Size) noexcept {
  return Address != 0 && Address <= UINTPTR_MAX && Size <= UINTPTR_MAX - Address;
}

int CopyGuestFDSetIn(GuestFDSet& Set, std::size_t Size) noexcept {
  if (Set.GuestAddress == 0 || Size == 0) {
    return 0;
  }
  if (!GuestRangeFits(Set.GuestAddress, Size)) {
    return EFAULT;
  }

  void* Buffer {};
  if (Size <= sizeof(Set.StackWords)) {
    Buffer = Set.StackWords.data();
  } else {
    Buffer = std::malloc(Size);
    if (Buffer == nullptr) {
      return ENOMEM;
    }
    Set.Buffer.reset(Buffer);
  }
  Set.Data = Buffer;
  return FEXWasmCopyFromUser(Buffer, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Set.GuestAddress)), Size);
}

int CopyGuestFDSetOut(GuestFDSet& Set, std::size_t Size) noexcept {
  if (Set.GuestAddress == 0 || Size == 0) {
    return 0;
  }
  if (!GuestRangeFits(Set.GuestAddress, Size)) {
    return EFAULT;
  }

  return FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Set.GuestAddress)), Set.Data, Size);
}

int CopyGuestTimevalIn(std::uint64_t GuestAddress, struct timeval& HostTimeout) noexcept {
  if (GuestAddress == 0) {
    return 0;
  }
  if (!GuestRangeFits(GuestAddress, sizeof(HostTimeout))) {
    return EFAULT;
  }
  return FEXWasmCopyFromUser(&HostTimeout, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), sizeof(HostTimeout));
}

int CopyGuestTimevalOut(std::uint64_t GuestAddress, const struct timeval& HostTimeout) noexcept {
  if (GuestAddress == 0) {
    return 0;
  }
  if (!GuestRangeFits(GuestAddress, sizeof(HostTimeout))) {
    return EFAULT;
  }
  return FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), &HostTimeout, sizeof(HostTimeout));
}

int ConvertTimevalToTimespec(const struct timeval& Timeout, struct timespec& KernelTimeout) noexcept {
  if (Timeout.tv_sec < 0 || Timeout.tv_usec < 0) {
    return EINVAL;
  }

  constexpr std::int64_t UsecPerSecond = 1'000'000;
  constexpr std::int64_t NsecPerUsec = 1'000;
  const auto Seconds = static_cast<std::uint64_t>(Timeout.tv_sec);
  const auto ExtraSeconds = static_cast<std::uint64_t>(Timeout.tv_usec / UsecPerSecond);
  if (ExtraSeconds > static_cast<std::uint64_t>(std::numeric_limits<time_t>::max()) - Seconds) {
    return EINVAL;
  }

  KernelTimeout.tv_sec = static_cast<time_t>(Seconds + ExtraSeconds);
  KernelTimeout.tv_nsec = static_cast<long>((Timeout.tv_usec % UsecPerSecond) * NsecPerUsec);
  return 0;
}

void ConvertTimespecToTimeval(const struct timespec& KernelTimeout, struct timeval& Timeout) noexcept {
  Timeout.tv_sec = static_cast<decltype(Timeout.tv_sec)>(KernelTimeout.tv_sec);
  Timeout.tv_usec = static_cast<decltype(Timeout.tv_usec)>(KernelTimeout.tv_nsec / 1'000);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSelect(FEXCore::Core::CpuStateFrame* Frame, std::int32_t NFDS,
                                                                   std::uint64_t GuestReadFDs, std::uint64_t GuestWriteFDs,
                                                                   std::uint64_t GuestExceptFDs, std::uint64_t GuestTimeout) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // kern_select reads and validates timeval before core_sys_select checks
  // nfds. Keep that error ordering while using a host-owned kernel timespec.
  struct timeval HostTimeout {};
  struct timespec KernelTimeout {};
  if (GuestTimeout != 0) {
    int CopyError = CopyGuestTimevalIn(GuestTimeout, HostTimeout);
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }
    CopyError = ConvertTimevalToTimespec(HostTimeout, KernelTimeout);
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }
  }

  if (NFDS < 0) {
    if (GuestTimeout == 0) {
      return ErrorResult(EINVAL);
    }
    // Let the kernel produce EINVAL after it has started the timeout, as the
    // x86 select syscall does. This also lets pselect6 update the remaining
    // timeout on the same error path.
    FlushDeferredHostSignalMask();
    errno = 0;
    const long RawResult =
      ::syscall(static_cast<long>(SYS_pselect6), static_cast<long>(NFDS), 0L, 0L, 0L, GuestTimeout == 0 ? 0L : HostAddress(&KernelTimeout), 0L);
    const int Error = RawResult == -1 ? (errno != 0 ? errno : EIO) : 0;
    if (GuestTimeout != 0) {
      ConvertTimespecToTimeval(KernelTimeout, HostTimeout);
      const int CopyError = CopyGuestTimevalOut(GuestTimeout, HostTimeout);
      if (CopyError != 0) {
        return ErrorResult(CopyError);
      }
    }
    return Error == 0 ? ErrorResult(EINVAL) : ErrorResult(Error);
  }

  if (NFDS == 0 && GuestTimeout != 0 && KernelTimeout.tv_sec == 0 && KernelTimeout.tv_nsec == 0) {
    ConvertTimespecToTimeval(KernelTimeout, HostTimeout);
    const int TimeoutCopyError = CopyGuestTimevalOut(GuestTimeout, HostTimeout);
    return TimeoutCopyError != 0 ? ErrorResult(TimeoutCopyError) : 0;
  }

  // x86-64 select copies ceil(nfds / 64) machine words from each non-null
  // fd_set. Do not use sizeof(fd_set) (which caps at FD_SETSIZE), and do not
  // multiply nfds directly by the word size.
  constexpr std::size_t BitsPerWord = 64;
  const std::size_t NFDSSize = static_cast<std::size_t>(NFDS);
  if (NFDSSize > std::numeric_limits<std::size_t>::max() - (BitsPerWord - 1)) {
    return ErrorResult(EINVAL);
  }
  const std::size_t WordCount = (NFDSSize + BitsPerWord - 1) / BitsPerWord;
  if (WordCount > std::numeric_limits<std::size_t>::max() / sizeof(unsigned long)) {
    return ErrorResult(EINVAL);
  }
  const std::size_t FDSetSize = WordCount * sizeof(unsigned long);

  GuestFDSet ReadSet {GuestReadFDs};
  GuestFDSet WriteSet {GuestWriteFDs};
  GuestFDSet ExceptSet {GuestExceptFDs};

  int CopyError = CopyGuestFDSetIn(ReadSet, FDSetSize);
  if (CopyError == 0) {
    CopyError = CopyGuestFDSetIn(WriteSet, FDSetSize);
  }
  if (CopyError == 0) {
    CopyError = CopyGuestFDSetIn(ExceptSet, FDSetSize);
  }
  if (CopyError != 0) {
    // A guest range rejected before the host syscall has no kernel-computed
    // remaining timeout to copy back.
    return ErrorResult(CopyError);
  }

  // The target libc select wrapper uses pselect6 but discards its temporary
  // remaining timespec. Issue that syscall with our own timespec so the
  // kernel's timeout update is preserved for select's timeval ABI.
  FlushDeferredHostSignalMask();
  errno = 0;
  const long RawResult = ::syscall(static_cast<long>(SYS_pselect6), static_cast<long>(NFDS), HostAddress(ReadSet.HostPointer()),
                                   HostAddress(WriteSet.HostPointer()), HostAddress(ExceptSet.HostPointer()),
                                   GuestTimeout == 0 ? 0L : HostAddress(&KernelTimeout), 0L);
  const int Result = RawResult == -1 ? -1 : static_cast<int>(RawResult);
  const int Error = Result == -1 ? (errno != 0 ? errno : EIO) : 0;

  int OutputError = 0;
  if (Result >= 0) {
    OutputError = CopyGuestFDSetOut(ReadSet, FDSetSize);
    if (OutputError == 0) {
      OutputError = CopyGuestFDSetOut(WriteSet, FDSetSize);
    }
    if (OutputError == 0) {
      OutputError = CopyGuestFDSetOut(ExceptSet, FDSetSize);
    }
  }

  // Linux updates timeval after pselect6's core path, including EINTR and
  // core errors, but only copies fd_sets when the call succeeds.
  if (GuestTimeout != 0) {
    ConvertTimespecToTimeval(KernelTimeout, HostTimeout);
    const int TimeoutCopyError = CopyGuestTimevalOut(GuestTimeout, HostTimeout);
    if (OutputError == 0) {
      OutputError = TimeoutCopyError;
    }
  }

  if (OutputError != 0) {
    return ErrorResult(OutputError);
  }
  return Result >= 0 ? static_cast<std::uint64_t>(Result) : ErrorResult(Error);
}

namespace {
struct GuestTimeval32 {
  std::int32_t Seconds;
  std::int32_t Microseconds;
};

struct GuestSelectArgs32 {
  std::int32_t NFDS;
  std::uint32_t ReadFDs;
  std::uint32_t WriteFDs;
  std::uint32_t ExceptFDs;
  std::uint32_t Timeout;
};

static_assert(sizeof(GuestTimeval32) == 8);
static_assert(offsetof(GuestTimeval32, Seconds) == 0);
static_assert(offsetof(GuestTimeval32, Microseconds) == 4);
static_assert(sizeof(GuestSelectArgs32) == 20);
static_assert(offsetof(GuestSelectArgs32, NFDS) == 0);
static_assert(offsetof(GuestSelectArgs32, ReadFDs) == 4);
static_assert(offsetof(GuestSelectArgs32, WriteFDs) == 8);
static_assert(offsetof(GuestSelectArgs32, ExceptFDs) == 12);
static_assert(offsetof(GuestSelectArgs32, Timeout) == 16);

struct GuestFDSet32 {
  std::uint64_t GuestAddress {};
  std::array<std::uint64_t, kStackFDSetWords> StackHostWords {};
  OwnedBuffer HostWords {nullptr, &std::free};
  std::uint64_t* HostData {};

  void* HostPointer() const noexcept {
    return GuestAddress == 0 ? nullptr : HostData;
  }
};

int CopyGuestFDSet32In(GuestFDSet32& Set, std::size_t GuestWordCount, std::size_t HostWordCount) noexcept {
  if (Set.GuestAddress == 0 || GuestWordCount == 0) {
    return 0;
  }

  const std::size_t GuestSize = GuestWordCount * sizeof(std::uint32_t);
  if (!GuestRangeFits(Set.GuestAddress, GuestSize)) {
    return EFAULT;
  }
  const std::size_t HostSize = HostWordCount * sizeof(std::uint64_t);
  std::array<std::uint32_t, kStackFDSetWords * 2> StackGuestWords {};
  OwnedBuffer HeapGuestWords {nullptr, &std::free};
  void* GuestBuf {};
  if (GuestWordCount <= StackGuestWords.size()) {
    GuestBuf = StackGuestWords.data();
  } else {
    GuestBuf = std::malloc(GuestSize);
    if (!GuestBuf) {
      return ENOMEM;
    }
    HeapGuestWords.reset(GuestBuf);
  }

  std::uint64_t* Host {};
  if (HostWordCount <= Set.StackHostWords.size()) {
    Set.StackHostWords.fill(0);
    Host = Set.StackHostWords.data();
  } else {
    OwnedBuffer HeapHostWords {std::calloc(1, HostSize), &std::free};
    if (!HeapHostWords) {
      return ENOMEM;
    }
    Host = static_cast<std::uint64_t*>(HeapHostWords.get());
    Set.HostWords = std::move(HeapHostWords);
  }

  const int CopyError = FEXWasmCopyFromUser(
    GuestBuf, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Set.GuestAddress)), GuestSize);
  if (CopyError != 0) {
    return CopyError;
  }

  const auto* Guest = static_cast<const std::uint32_t*>(GuestBuf);
  for (std::size_t Index = 0; Index < HostWordCount; ++Index) {
    const std::size_t GuestIndex = Index * 2;
    const std::uint64_t Low = Guest[GuestIndex];
    const std::uint64_t High = GuestIndex + 1 < GuestWordCount ? Guest[GuestIndex + 1] : 0;
    Host[Index] = Low | (High << 32);
  }
  Set.HostData = Host;
  return 0;
}

int CopyGuestFDSet32Out(GuestFDSet32& Set, std::size_t GuestWordCount) noexcept {
  if (Set.GuestAddress == 0 || GuestWordCount == 0) {
    return 0;
  }
  const std::size_t GuestSize = GuestWordCount * sizeof(std::uint32_t);
  if (!GuestRangeFits(Set.GuestAddress, GuestSize)) {
    return EFAULT;
  }

  std::array<std::uint32_t, kStackFDSetWords * 2> StackGuestWords {};
  OwnedBuffer HeapGuestWords {nullptr, &std::free};
  void* GuestBuf {};
  if (GuestWordCount <= StackGuestWords.size()) {
    GuestBuf = StackGuestWords.data();
  } else {
    GuestBuf = std::malloc(GuestSize);
    if (!GuestBuf) {
      return ENOMEM;
    }
    HeapGuestWords.reset(GuestBuf);
  }

  const auto* Host = Set.HostData;
  auto* Guest = static_cast<std::uint32_t*>(GuestBuf);
  for (std::size_t Index = 0; Index < GuestWordCount; ++Index) {
    const std::uint64_t HostWord = Host[Index / 2];
    Guest[Index] = static_cast<std::uint32_t>(HostWord >> ((Index & 1) * 32));
  }
  return FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Set.GuestAddress)), GuestBuf, GuestSize);
}

int ConvertTimeval32ToTimespec(const GuestTimeval32& Guest, struct timespec& Host) noexcept {
  if (Guest.Seconds < 0 || Guest.Microseconds < 0) {
    return EINVAL;
  }

  constexpr std::int64_t MicrosecondsPerSecond = 1'000'000;
  constexpr std::int64_t NanosecondsPerMicrosecond = 1'000;
  const std::int64_t Seconds = static_cast<std::int64_t>(Guest.Seconds) + Guest.Microseconds / MicrosecondsPerSecond;
  if (Seconds > std::numeric_limits<time_t>::max()) {
    return EINVAL;
  }
  Host.tv_sec = static_cast<time_t>(Seconds);
  Host.tv_nsec = static_cast<long>((Guest.Microseconds % MicrosecondsPerSecond) * NanosecondsPerMicrosecond);
  return 0;
}

GuestTimeval32 ConvertTimespecToTimeval32(const struct timespec& Host) noexcept {
  return GuestTimeval32 {
    .Seconds = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Host.tv_sec)),
    .Microseconds = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Host.tv_nsec / 1'000)),
  };
}

long RawPselect6(std::int32_t NFDS, GuestFDSet32& ReadSet, GuestFDSet32& WriteSet, GuestFDSet32& ExceptSet,
                 struct timespec* Timeout) noexcept {
  FlushDeferredHostSignalMask();
  errno = 0;
  return ::syscall(static_cast<long>(SYS_pselect6), static_cast<long>(NFDS), HostAddress(ReadSet.HostPointer()),
                   HostAddress(WriteSet.HostPointer()), HostAddress(ExceptSet.HostPointer()),
                   Timeout == nullptr ? 0L : HostAddress(Timeout), 0L);
}

std::uint64_t RunSelect32(std::int32_t NFDS, std::uint64_t GuestReadFDs, std::uint64_t GuestWriteFDs,
                          std::uint64_t GuestExceptFDs, std::uint64_t GuestTimeout) {
  struct timespec KernelTimeout {};
  if (GuestTimeout != 0) {
    GuestTimeval32 GuestTimeval {};
    if (!GuestRangeFits(GuestTimeout, sizeof(GuestTimeval))) {
      return ErrorResult(EFAULT);
    }
    const int CopyError = FEXWasmCopyFromUser(
      &GuestTimeval, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestTimeout)), sizeof(GuestTimeval));
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }
    const int TimeError = ConvertTimeval32ToTimespec(GuestTimeval, KernelTimeout);
    if (TimeError != 0) {
      return ErrorResult(TimeError);
    }
  }

  if (NFDS < 0 && GuestTimeout == 0) {
    return ErrorResult(EINVAL);
  }
  if (NFDS == 0 && GuestTimeout != 0 && KernelTimeout.tv_sec == 0 && KernelTimeout.tv_nsec == 0) {
    const GuestTimeval32 ZeroGuestTimeval = ConvertTimespecToTimeval32(KernelTimeout);
    const int TimeoutCopyError = GuestRangeFits(GuestTimeout, sizeof(ZeroGuestTimeval))
                                   ? FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestTimeout)),
                                                       &ZeroGuestTimeval, sizeof(ZeroGuestTimeval))
                                   : EFAULT;
    return TimeoutCopyError != 0 ? ErrorResult(TimeoutCopyError) : 0;
  }

  std::size_t GuestWordCount {};
  std::size_t HostWordCount {};
  if (NFDS >= 0) {
    const auto Count = static_cast<std::uint64_t>(NFDS);
    GuestWordCount = static_cast<std::size_t>((Count + 31) / 32);
    HostWordCount = static_cast<std::size_t>((Count + 63) / 64);
    if (GuestWordCount > std::numeric_limits<std::size_t>::max() / sizeof(std::uint32_t) ||
        HostWordCount > std::numeric_limits<std::size_t>::max() / sizeof(std::uint64_t)) {
      return ErrorResult(EINVAL);
    }
  }

  GuestFDSet32 ReadSet {GuestReadFDs};
  GuestFDSet32 WriteSet {GuestWriteFDs};
  GuestFDSet32 ExceptSet {GuestExceptFDs};
  int CopyError = CopyGuestFDSet32In(ReadSet, GuestWordCount, HostWordCount);
  if (CopyError == 0) {
    CopyError = CopyGuestFDSet32In(WriteSet, GuestWordCount, HostWordCount);
  }
  if (CopyError == 0) {
    CopyError = CopyGuestFDSet32In(ExceptSet, GuestWordCount, HostWordCount);
  }
  if (CopyError != 0) {
    return ErrorResult(CopyError);
  }

  const long RawResult = RawPselect6(NFDS, ReadSet, WriteSet, ExceptSet, GuestTimeout == 0 ? nullptr : &KernelTimeout);
  const int Result = RawResult == -1 ? -1 : static_cast<int>(RawResult);
  const int Error = Result == -1 ? (errno != 0 ? errno : EIO) : 0;

  int OutputError = 0;
  if (Result >= 0) {
    OutputError = CopyGuestFDSet32Out(ReadSet, GuestWordCount);
    if (OutputError == 0) {
      OutputError = CopyGuestFDSet32Out(WriteSet, GuestWordCount);
    }
    if (OutputError == 0) {
      OutputError = CopyGuestFDSet32Out(ExceptSet, GuestWordCount);
    }
  }

  if (GuestTimeout != 0) {
    const GuestTimeval32 GuestTimeval = ConvertTimespecToTimeval32(KernelTimeout);
    const int TimeoutCopyError = GuestRangeFits(GuestTimeout, sizeof(GuestTimeval))
                                   ? FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestTimeout)), &GuestTimeval,
                                                       sizeof(GuestTimeval))
                                   : EFAULT;
    if (OutputError == 0) {
      OutputError = TimeoutCopyError;
    }
  }

  if (OutputError != 0) {
    return ErrorResult(OutputError);
  }
  return Result >= 0 ? static_cast<std::uint64_t>(Result) : ErrorResult(Error);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSelect32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t NFDS, std::uint64_t GuestReadFDs,
                     std::uint64_t GuestWriteFDs, std::uint64_t GuestExceptFDs, std::uint64_t GuestTimeout) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return RunSelect32(NFDS, GuestReadFDs, GuestWriteFDs, GuestExceptFDs, GuestTimeout);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSelectArgs32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestSelectArgs) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  GuestSelectArgs32 Args {};
  if (!GuestRangeFits(GuestSelectArgs, sizeof(Args))) {
    return ErrorResult(EFAULT);
  }
  const int CopyError = FEXWasmCopyFromUser(
    &Args, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestSelectArgs)), sizeof(Args));
  if (CopyError != 0) {
    return ErrorResult(CopyError);
  }
  return RunSelect32(Args.NFDS, Args.ReadFDs, Args.WriteFDs, Args.ExceptFDs, Args.Timeout);
}
