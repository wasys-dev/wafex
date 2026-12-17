// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPselect.h"
#include "Tools/LinuxEmulation/TemporarySignalMask.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "LinuxSyscalls/Syscalls.h"

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <sys/select.h>
#include <sys/personality.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <utility>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm x86-64 pselect6 ABI requires 64-bit pointers");
static_assert(sizeof(unsigned long) == sizeof(std::uint64_t), "Linux64 fd_set words must be 64 bits");
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t), "Linux64 size_t must be 64 bits");
static_assert(sizeof(struct timespec) == 16, "Linux64 pselect6 timespec ABI must be 16 bytes");
static_assert(offsetof(struct timespec, tv_sec) == 0);
static_assert(offsetof(struct timespec, tv_nsec) == 8);
static_assert(sizeof(((struct timespec*)nullptr)->tv_sec) == sizeof(std::int64_t));
static_assert(sizeof(((struct timespec*)nullptr)->tv_nsec) == sizeof(std::int64_t));

#if !defined(SYS_pselect6)
#error "Wasm64 pselect6 compatibility requires the Linux pselect6 syscall"
#endif

#if defined(ARCHITECTURE_wasm64)
namespace FEX::HLE {
void WafexFlushDeferredHostSignalMask();
}
#endif

namespace {
void FlushDeferredHostSignalMask() {
#if defined(ARCHITECTURE_wasm64)
  FEX::HLE::WafexFlushDeferredHostSignalMask();
#endif
}
} // namespace

namespace {
constexpr std::size_t kStackFdSetBytes = 128; // 1024 FDs
constexpr std::size_t kStackFdSetWords = kStackFdSetBytes / sizeof(std::uint64_t);
static_assert(kStackFdSetWords * sizeof(std::uint64_t) == kStackFdSetBytes);
using OwnedBuffer = std::unique_ptr<void, decltype(&std::free)>;

struct GuestFDSet {
  std::uint64_t GuestAddress;
  std::array<std::uint64_t, kStackFdSetWords> StackWords {};
  OwnedBuffer Buffer {nullptr, &std::free};
  void* Data {};
  bool ForceKernelFault {};

  void* HostPointer() const noexcept {
    return ForceKernelFault ? reinterpret_cast<void*>(std::numeric_limits<std::uintptr_t>::max()) : Data;
  }
};

struct GuestSigsetArg {
  std::uint64_t Sigset;
  std::uint64_t Size;
};

struct KernelSigsetArg {
  const void* Sigset;
  std::uint64_t Size;
};

static_assert(sizeof(GuestSigsetArg) == 16);
static_assert(offsetof(GuestSigsetArg, Sigset) == 0);
static_assert(offsetof(GuestSigsetArg, Size) == 8);
static_assert(sizeof(KernelSigsetArg) == 16);
static_assert(offsetof(KernelSigsetArg, Sigset) == 0);
static_assert(offsetof(KernelSigsetArg, Size) == 8);
constexpr std::uint64_t KernelSignalSetSize = sizeof(std::uint64_t);
constexpr std::int64_t NanosecondsPerSecond = 1'000'000'000;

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
    Set.ForceKernelFault = true;
    return EFAULT;
  }

  void* Buffer {};
  if (Size <= kStackFdSetBytes) {
    Buffer = Set.StackWords.data();
  } else {
    Buffer = std::malloc(Size);
    if (Buffer == nullptr) {
      return ENOMEM;
    }
    Set.Buffer.reset(Buffer);
  }
  Set.Data = Buffer;
  const int CopyError = Wasm64CopyFromUser(Buffer, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Set.GuestAddress)), Size);
  Set.ForceKernelFault = CopyError == EFAULT;
  return CopyError;
}

int CopyGuestFDSetOut(GuestFDSet& Set, std::size_t Size) noexcept {
  if (Set.GuestAddress == 0 || Size == 0) {
    return 0;
  }
  if (!GuestRangeFits(Set.GuestAddress, Size)) {
    return EFAULT;
  }

  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Set.GuestAddress)), Set.Data, Size);
}

long RawPselect6(std::int32_t NFDS, GuestFDSet& ReadSet, GuestFDSet& WriteSet, GuestFDSet& ExceptSet, struct timespec* Timeout,
                 KernelSigsetArg* SignalArg) noexcept {
  if (SignalArg == nullptr) {
    FlushDeferredHostSignalMask();
  }
  errno = 0;
  return ::syscall(static_cast<long>(SYS_pselect6), static_cast<long>(NFDS), HostAddress(ReadSet.HostPointer()),
                   HostAddress(WriteSet.HostPointer()), HostAddress(ExceptSet.HostPointer()),
                   Timeout == nullptr ? 0L : HostAddress(Timeout), SignalArg == nullptr ? 0L : HostAddress(SignalArg));
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestPselect(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t NFDSArgument, std::uint64_t GuestReadFDs,
                    std::uint64_t GuestWriteFDs, std::uint64_t GuestExceptFDs, std::uint64_t GuestTimeout, std::uint64_t GuestSignalArg) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Linux reads the pselect6 sigset argument pack before it reads the timeout.
  GuestSigsetArg SigsetArg {};
  const bool HasSignalArg = GuestSignalArg != 0;
  if (HasSignalArg) {
    if (!GuestRangeFits(GuestSignalArg, sizeof(SigsetArg))) {
      return ErrorResult(EFAULT);
    }
    const int CopyError =
      Wasm64CopyFromUser(&SigsetArg, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestSignalArg)), sizeof(SigsetArg));
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }
  }

  struct timespec HostTimeout {};
  const bool HasTimeout = GuestTimeout != 0;
  if (HasTimeout) {
    if (!GuestRangeFits(GuestTimeout, sizeof(HostTimeout))) {
      return ErrorResult(EFAULT);
    }
    const int CopyError =
      Wasm64CopyFromUser(&HostTimeout, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestTimeout)), sizeof(HostTimeout));
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }
    if (HostTimeout.tv_sec < 0 || HostTimeout.tv_nsec < 0 || HostTimeout.tv_nsec >= NanosecondsPerSecond) {
      return ErrorResult(EINVAL);
    }
  }
  const bool HasNonzeroTimeout = HasTimeout && (HostTimeout.tv_sec != 0 || HostTimeout.tv_nsec != 0);

  // The x86-64 kernel sigset is one 64-bit word. A null sigset pointer makes
  // the size field irrelevant, matching set_user_sigmask().
  std::uint64_t HostSignalMask {};
  KernelSigsetArg HostSignalArg {nullptr, SigsetArg.Size};
  KernelSigsetArg* HostSignalArgPointer {};
  if (HasSignalArg) {
    HostSignalArgPointer = &HostSignalArg;
    if (SigsetArg.Sigset != 0) {
      if (SigsetArg.Size != KernelSignalSetSize) {
        return ErrorResult(EINVAL);
      }
      if (!GuestRangeFits(SigsetArg.Sigset, sizeof(HostSignalMask))) {
        return ErrorResult(EFAULT);
      }
      const int CopyError = Wasm64CopyFromUser(
        &HostSignalMask, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(SigsetArg.Sigset)), sizeof(HostSignalMask));
      if (CopyError != 0) {
        return ErrorResult(CopyError);
      }
      HostSignalArg.Sigset = &HostSignalMask;
      HostSignalArg.Size = KernelSignalSetSize;
    }
  }

  const std::int32_t NFDS = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(NFDSArgument));
  if (NFDS < 0 && !HasNonzeroTimeout) {
    return ErrorResult(EINVAL);
  }
  GuestFDSet ReadSet {GuestReadFDs};
  GuestFDSet WriteSet {GuestWriteFDs};
  GuestFDSet ExceptSet {GuestExceptFDs};
  std::size_t FDSetSize {};

  if (NFDS >= 0) {
    constexpr std::uint64_t BitsPerWord = 64;
    const std::uint64_t WordCount = (static_cast<std::uint64_t>(NFDS) + BitsPerWord - 1) / BitsPerWord;
    if (WordCount > std::numeric_limits<std::size_t>::max() / sizeof(unsigned long)) {
      return ErrorResult(EINVAL);
    }
    FDSetSize = static_cast<std::size_t>(WordCount) * sizeof(unsigned long);

    // Mirror core_sys_select's input-copy order. Negative nfds returns before
    // touching any fdset; non-null sets are dynamically sized from nfds.
    int CopyError = CopyGuestFDSetIn(ReadSet, FDSetSize);
    if (CopyError == 0) {
      CopyError = CopyGuestFDSetIn(WriteSet, FDSetSize);
    }
    if (CopyError == 0) {
      CopyError = CopyGuestFDSetIn(ExceptSet, FDSetSize);
    }
    if (CopyError != 0 && CopyError != EFAULT) {
      return ErrorResult(CopyError);
    }
  }

  Wafex::TemporarySyscallSignalMaskScope TemporarySignalMaskScope {
    Frame, HostSignalArgPointer != nullptr && HostSignalArg.Sigset != nullptr, HostSignalMask};
  if (HostSignalArgPointer != nullptr && HostSignalArg.Sigset != nullptr) {
    HostSignalMask = TemporarySignalMaskScope.HostMask();
  }

  const long RawResult = RawPselect6(NFDS, ReadSet, WriteSet, ExceptSet, HasTimeout ? &HostTimeout : nullptr, HostSignalArgPointer);
  const int Error = RawResult == -1 ? (errno != 0 ? errno : EIO) : 0;

  int OutputError {};
  if (RawResult >= 0) {
    // core_sys_select uses short-circuit output order and skips fdsets on error.
    OutputError = CopyGuestFDSetOut(ReadSet, FDSetSize);
    if (OutputError == 0) {
      OutputError = CopyGuestFDSetOut(WriteSet, FDSetSize);
    }
    if (OutputError == 0) {
      OutputError = CopyGuestFDSetOut(ExceptSet, FDSetSize);
    }
  }

  // poll_select_finish does not rewrite a zero timeout. For nonzero timeouts,
  // the raw pselect6 syscall updates this host-owned timespec on success and
  // core errors, so copy it back after fdset output as the kernel does.
  if (HasNonzeroTimeout && (FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame)->persona & STICKY_TIMEOUTS) == 0) {
    // poll_select_finish preserves the original result when only this
    // Linux-specific timeout update faults.
    (void)Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestTimeout)), &HostTimeout, sizeof(HostTimeout));
  }

  if (OutputError != 0) {
    return ErrorResult(OutputError);
  }
  return RawResult >= 0 ? static_cast<std::uint64_t>(RawResult) : ErrorResult(Error);
}

namespace {
struct GuestTimespec32 {
  std::int32_t Seconds;
  std::int32_t Nanoseconds;
};

struct GuestSigsetArg32 {
  std::uint32_t Sigset;
  std::uint32_t Size;
};

struct GuestFDSet32 {
  std::uint64_t GuestAddress {};
  std::array<std::uint64_t, kStackFdSetWords> StackHostWords {};
  OwnedBuffer HostWords {nullptr, &std::free};
  std::uint64_t* HostData {};
  bool ForceKernelFault {};

  void* HostPointer() const noexcept {
    if (GuestAddress == 0) {
      return nullptr;
    }
    return ForceKernelFault ? reinterpret_cast<void*>(std::numeric_limits<std::uintptr_t>::max()) : HostData;
  }
};

static_assert(sizeof(GuestTimespec32) == 8);
static_assert(offsetof(GuestTimespec32, Seconds) == 0);
static_assert(offsetof(GuestTimespec32, Nanoseconds) == 4);
static_assert(sizeof(GuestSigsetArg32) == 8);
static_assert(offsetof(GuestSigsetArg32, Sigset) == 0);
static_assert(offsetof(GuestSigsetArg32, Size) == 4);
static_assert(sizeof(KernelSigsetArg) == 16);
static_assert(offsetof(KernelSigsetArg, Sigset) == 0);
static_assert(offsetof(KernelSigsetArg, Size) == 8);

int CopyGuestFDSet32In(GuestFDSet32& Set, std::size_t GuestWordCount, std::size_t HostWordCount) noexcept {
  if (Set.GuestAddress == 0 || GuestWordCount == 0) {
    return 0;
  }

  const std::size_t GuestSize = GuestWordCount * sizeof(std::uint32_t);
  if (!GuestRangeFits(Set.GuestAddress, GuestSize)) {
    Set.ForceKernelFault = true;
    return EFAULT;
  }
  const std::size_t HostSize = HostWordCount * sizeof(std::uint64_t);
  std::array<std::uint32_t, kStackFdSetWords * 2> StackGuestWords {};
  OwnedBuffer HeapGuestWords {nullptr, &std::free};
  void* GuestBuf {};
  if (GuestSize <= kStackFdSetBytes) {
    GuestBuf = StackGuestWords.data();
  } else {
    GuestBuf = std::malloc(GuestSize);
    if (!GuestBuf) {
      return ENOMEM;
    }
    HeapGuestWords.reset(GuestBuf);
  }

  std::uint64_t* Host {};
  if (HostSize <= kStackFdSetBytes) {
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

  const int CopyError = Wasm64CopyFromUser(
    GuestBuf, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Set.GuestAddress)), GuestSize);
  Set.ForceKernelFault = CopyError == EFAULT;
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
  std::array<std::uint32_t, kStackFdSetWords * 2> StackGuestWords {};
  OwnedBuffer HeapGuestWords {nullptr, &std::free};
  void* GuestBuf {};
  if (GuestSize <= kStackFdSetBytes) {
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
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Set.GuestAddress)), GuestBuf, GuestSize);
}

long RawPselect6(std::int32_t NFDS, GuestFDSet32& ReadSet, GuestFDSet32& WriteSet, GuestFDSet32& ExceptSet,
                 struct timespec* Timeout, KernelSigsetArg* SignalArg) noexcept {
  if (SignalArg == nullptr) {
    FlushDeferredHostSignalMask();
  }
  errno = 0;
  return ::syscall(static_cast<long>(SYS_pselect6), static_cast<long>(NFDS), HostAddress(ReadSet.HostPointer()),
                   HostAddress(WriteSet.HostPointer()), HostAddress(ExceptSet.HostPointer()),
                   Timeout == nullptr ? 0L : HostAddress(Timeout), SignalArg == nullptr ? 0L : HostAddress(SignalArg));
}

std::uint64_t RunPselect32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t NFDS, std::uint64_t GuestReadFDs,
                           std::uint64_t GuestWriteFDs, std::uint64_t GuestExceptFDs, std::uint64_t GuestTimeout,
                           std::uint64_t GuestSignalArg, bool Time64) {
  // compat_get_sigset_argpack runs before timeout conversion in Linux.
  GuestSigsetArg32 SigsetArg {};
  const bool HasSignalArg = GuestSignalArg != 0;
  if (HasSignalArg) {
    if (!GuestRangeFits(GuestSignalArg, sizeof(SigsetArg))) {
      return ErrorResult(EFAULT);
    }
    const int CopyError = Wasm64CopyFromUser(
      &SigsetArg, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestSignalArg)), sizeof(SigsetArg));
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }
  }

  struct timespec HostTimeout {};
  const bool HasTimeout = GuestTimeout != 0;
  if (HasTimeout) {
    if (Time64) {
      if (!GuestRangeFits(GuestTimeout, sizeof(HostTimeout))) {
        return ErrorResult(EFAULT);
      }
      const int CopyError = Wasm64CopyFromUser(
        &HostTimeout, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestTimeout)), sizeof(HostTimeout));
      if (CopyError != 0) {
        return ErrorResult(CopyError);
      }
    } else {
      GuestTimespec32 GuestTimeout32 {};
      if (!GuestRangeFits(GuestTimeout, sizeof(GuestTimeout32))) {
        return ErrorResult(EFAULT);
      }
      const int CopyError = Wasm64CopyFromUser(
        &GuestTimeout32, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestTimeout)), sizeof(GuestTimeout32));
      if (CopyError != 0) {
        return ErrorResult(CopyError);
      }
      HostTimeout.tv_sec = GuestTimeout32.Seconds;
      HostTimeout.tv_nsec = GuestTimeout32.Nanoseconds;
    }
    if (HostTimeout.tv_sec < 0 || HostTimeout.tv_nsec < 0 || HostTimeout.tv_nsec >= NanosecondsPerSecond) {
      return ErrorResult(EINVAL);
    }
  }
  const bool HasNonzeroTimeout = HasTimeout && (HostTimeout.tv_sec != 0 || HostTimeout.tv_nsec != 0);

  std::uint64_t HostSignalMask {};
  KernelSigsetArg HostSignalArg {nullptr, SigsetArg.Size};
  KernelSigsetArg* HostSignalArgPointer {};
  if (HasSignalArg) {
    HostSignalArgPointer = &HostSignalArg;
    if (SigsetArg.Sigset != 0) {
      if (SigsetArg.Size != KernelSignalSetSize) {
        return ErrorResult(EINVAL);
      }
      if (!GuestRangeFits(SigsetArg.Sigset, sizeof(HostSignalMask))) {
        return ErrorResult(EFAULT);
      }
      const int CopyError = Wasm64CopyFromUser(
        &HostSignalMask, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(SigsetArg.Sigset)), sizeof(HostSignalMask));
      if (CopyError != 0) {
        return ErrorResult(CopyError);
      }
      HostSignalArg.Sigset = &HostSignalMask;
      HostSignalArg.Size = KernelSignalSetSize;
    }
  }

  if (NFDS < 0 && !HasNonzeroTimeout) {
    return ErrorResult(EINVAL);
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
  if (CopyError != 0 && CopyError != EFAULT) {
    return ErrorResult(CopyError);
  }

  Wafex::TemporarySyscallSignalMaskScope TemporarySignalMaskScope {
    Frame, HostSignalArgPointer != nullptr && HostSignalArg.Sigset != nullptr, HostSignalMask};
  if (HostSignalArgPointer != nullptr && HostSignalArg.Sigset != nullptr) {
    HostSignalMask = TemporarySignalMaskScope.HostMask();
  }

  const long RawResult = RawPselect6(NFDS, ReadSet, WriteSet, ExceptSet, HasTimeout ? &HostTimeout : nullptr,
                                    HostSignalArgPointer);
  const int Error = RawResult == -1 ? (errno != 0 ? errno : EIO) : 0;

  int OutputError {};
  if (RawResult >= 0) {
    OutputError = CopyGuestFDSet32Out(ReadSet, GuestWordCount);
    if (OutputError == 0) {
      OutputError = CopyGuestFDSet32Out(WriteSet, GuestWordCount);
    }
    if (OutputError == 0) {
      OutputError = CopyGuestFDSet32Out(ExceptSet, GuestWordCount);
    }
  }

  // poll_select_finish updates non-zero timeout values on successful waits and
  // core errors such as EINTR, after fd-set copyout.
  if (HasNonzeroTimeout && (FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame)->persona & STICKY_TIMEOUTS) == 0) {
    int TimeoutCopyError {};
    if (Time64) {
      TimeoutCopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestTimeout)),
                                           &HostTimeout, sizeof(HostTimeout));
    } else {
      const GuestTimespec32 GuestTimeout32 {
        .Seconds = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(HostTimeout.tv_sec)),
        .Nanoseconds = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(HostTimeout.tv_nsec)),
      };
      TimeoutCopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestTimeout)),
                                           &GuestTimeout32, sizeof(GuestTimeout32));
    }
    // The Linux-specific timeout update preserves the syscall result if only
    // its copyout faults.
    (void)TimeoutCopyError;
  }

  if (OutputError != 0) {
    return ErrorResult(OutputError);
  }
  return RawResult >= 0 ? static_cast<std::uint64_t>(RawResult) : ErrorResult(Error);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestPselect32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t NFDS, std::uint64_t ReadFDs,
                      std::uint64_t WriteFDs, std::uint64_t ExceptFDs, std::uint64_t Timeout32,
                      std::uint64_t SignalArg32) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return RunPselect32(Frame, NFDS, ReadFDs, WriteFDs, ExceptFDs, Timeout32, SignalArg32, false);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestPselect32Time64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t NFDS, std::uint64_t ReadFDs,
                            std::uint64_t WriteFDs, std::uint64_t ExceptFDs, std::uint64_t Timeout64,
                            std::uint64_t SignalArg32) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return RunPselect32(Frame, NFDS, ReadFDs, WriteFDs, ExceptFDs, Timeout64, SignalArg32, true);
}
