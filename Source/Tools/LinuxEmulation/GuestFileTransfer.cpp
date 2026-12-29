// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestFileTransfer.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestFileMutation.h"
#include "Tools/LinuxEmulation/GuestFileReadSync.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/Syscalls.h"

#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <optional>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

static_assert(sizeof(long) == sizeof(std::uint64_t), "Wasm64 file-transfer syscall ABI uses 64-bit machine words");
static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 file-transfer ABI uses 64-bit pointers");
static_assert(sizeof(off_t) == sizeof(std::int64_t), "x86-64 sendfile offsets must be 64 bits");

namespace {
constexpr std::uint32_t SpliceFlagsAll = 0x0f;
constexpr long InvalidUserPointer = -1L;
constexpr std::int64_t MaxNonLFS = (std::int64_t {1} << 31) - 1;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

std::uint64_t SyscallResult(long Result, int HostError = errno) noexcept {
  if (Result < 0) {
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  return static_cast<std::uint64_t>(Result);
}

int CheckDescriptor(std::int32_t FD) noexcept {
  if (FD < 0) {
    return EBADF;
  }
  errno = 0;
  const long Result = ::syscall(static_cast<long>(SYS_fcntl64), static_cast<long>(FD), static_cast<long>(F_GETFD), 0L, 0L, 0L, 0L);
  if (Result >= 0) {
    return 0;
  }
  const int HostError = errno;
  return HostError == 0 ? EIO : HostError;
}

bool CopyOffsetFromGuest(std::uint64_t GuestAddress, std::int64_t* Offset) noexcept {
  if (GuestAddress > UINTPTR_MAX - sizeof(*Offset)) {
    return false;
  }
  return Wasm64CopyFromUser(Offset, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), sizeof(*Offset)) == 0;
}

bool CopyOffsetToGuest(std::uint64_t GuestAddress, const std::int64_t* Offset) noexcept {
  if (GuestAddress > UINTPTR_MAX - sizeof(*Offset)) {
    return false;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), Offset, sizeof(*Offset)) == 0;
}

bool CopyOffset32FromGuest(std::uint32_t GuestAddress, std::int32_t* Offset) noexcept {
  return Wasm64CopyFromUser(Offset, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), sizeof(*Offset)) == 0;
}

bool CopyOffset32ToGuest(std::uint32_t GuestAddress, const std::int32_t* Offset) noexcept {
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), Offset, sizeof(*Offset)) == 0;
}

class ScopedStableDescriptor final {
public:
  explicit ScopedStableDescriptor(int FD) noexcept
    : FD {FD} {}

  ~ScopedStableDescriptor() noexcept {
    const int SavedErrno = errno;
    if (FD >= 0) {
      (void)::close(FD);
    }
    errno = SavedErrno;
  }

  ScopedStableDescriptor(const ScopedStableDescriptor&) = delete;
  ScopedStableDescriptor& operator=(const ScopedStableDescriptor&) = delete;

private:
  int FD;
};

} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSendfile64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t OutFD,
                                                                       std::int32_t InFD, std::uint64_t GuestOffset, std::uint64_t Count) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  std::int64_t Offset {};
  std::int64_t* HostOffset = nullptr;
  if (GuestOffset != 0) {
    if (!CopyOffsetFromGuest(GuestOffset, &Offset)) {
      return ErrorResult(EFAULT);
    }
    HostOffset = &Offset;
  }

  errno = 0;
  const long Result = FEX::HLE::WafexSendfileStable(Frame, FEX::HLE::_SyscallHandler, OutFD, InFD, HostOffset, Count);
  const int HostError = errno;

  // The Linux sendfile64 syscall writes the offset pointer back even when its
  // transfer returned an error. A bad guest output after a successful send
  // therefore reports EFAULT without undoing the transfer.
  if (GuestOffset != 0 && !CopyOffsetToGuest(GuestOffset, &Offset)) {
    return ErrorResult(EFAULT);
  }
  return SyscallResult(Result, HostError);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSendfile32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t OutFD,
                                                                       std::int32_t InFD, std::uint32_t GuestOffset, std::uint32_t Count) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  std::int32_t CompatOffset {};
  std::int64_t Offset {};
  std::int64_t* HostOffset = nullptr;
  if (GuestOffset != 0) {
    if (!CopyOffset32FromGuest(GuestOffset, &CompatOffset)) {
      return ErrorResult(EFAULT);
    }
    Offset = CompatOffset;
    HostOffset = &Offset;
  }

  long Result;
  int ForcedError = 0;
  if (HostOffset != nullptr && Offset >= 0 &&
      (Offset >= MaxNonLFS || static_cast<std::uint64_t>(Count) > static_cast<std::uint64_t>(MaxNonLFS - Offset))) {
    // The compat syscall checks descriptors and file modes before its
    // MAX_NON_LFS check. A zero-byte host syscall runs those basic checks
    // without consuming data, then the 32-bit limit can be enforced before
    // transfer. Since it passes count=0, it cannot reproduce every
    // rw_verify_area check that uses the original requested count.
    if (Offset >= MaxNonLFS) {
      errno = 0;
      Result = FEX::HLE::WafexSendfileStable(Frame, FEX::HLE::_SyscallHandler, OutFD, InFD, HostOffset, 0);
      if (Result >= 0) {
        ForcedError = EOVERFLOW;
      }
    } else {
      const auto Remaining = static_cast<std::uint64_t>(MaxNonLFS - Offset);
      errno = 0;
      Result = FEX::HLE::WafexSendfileStable(Frame, FEX::HLE::_SyscallHandler, OutFD, InFD, HostOffset, Remaining);
    }
  } else {
    errno = 0;
    Result = FEX::HLE::WafexSendfileStable(Frame, FEX::HLE::_SyscallHandler, OutFD, InFD, HostOffset, Count);
  }
  const int HostError = errno;

  // COMPAT_SYSCALL_DEFINE4(sendfile) attempts offset copyout even when
  // do_sendfile failed. Preserve that behavior, including EFAULT priority.
  if (GuestOffset != 0) {
    CompatOffset = static_cast<std::int32_t>(Offset);
    if (!CopyOffset32ToGuest(GuestOffset, &CompatOffset)) {
      return ErrorResult(EFAULT);
    }
  }
  return ForcedError != 0 ? ErrorResult(ForcedError) : SyscallResult(Result, HostError);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSendfile64X32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t OutFD, std::int32_t InFD, std::uint32_t GuestOffset, std::uint32_t Count) {
  return WafexGuestSendfile64(Frame, OutFD, InFD, static_cast<std::uint64_t>(GuestOffset), static_cast<std::uint64_t>(Count));
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestCopyFileRange64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t InFD, std::uint64_t GuestInOffset, std::int32_t OutFD,
                            std::uint64_t GuestOutOffset, std::uint64_t Length, std::uint32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Fast-fail negative descriptors without syscalls. Defer CheckDescriptor
  // (F_GETFD) to offset copyin failure so normal copy_file_range calls avoid
  // two extra host syscalls while preserving EBADF-before-EFAULT ordering.
  if (InFD < 0 || OutFD < 0) {
    return ErrorResult(EBADF);
  }

  std::int64_t InOffset {};
  std::int64_t OutOffset {};
  std::int64_t* HostInOffset = nullptr;
  std::int64_t* HostOutOffset = nullptr;
  const auto ValidateDescriptorsOnFault = [&]() noexcept -> std::uint64_t {
    if (const int InError = CheckDescriptor(InFD); InError != 0) {
      return ErrorResult(InError);
    }
    if (const int OutError = CheckDescriptor(OutFD); OutError != 0) {
      return ErrorResult(OutError);
    }
    return ErrorResult(EFAULT);
  };
  if (GuestInOffset != 0) {
    if (!CopyOffsetFromGuest(GuestInOffset, &InOffset)) {
      return ValidateDescriptorsOnFault();
    }
    HostInOffset = &InOffset;
  }
  if (GuestOutOffset != 0) {
    if (!CopyOffsetFromGuest(GuestOutOffset, &OutOffset)) {
      return ValidateDescriptorsOnFault();
    }
    HostOutOffset = &OutOffset;
  }

  errno = 0;
  const long Result = FEX::HLE::WafexCopyFileRangeStable(Frame, FEX::HLE::_SyscallHandler, InFD, HostInOffset, OutFD,
                                                           HostOutOffset, Length, Flags);

  if (Result <= 0) {
    return SyscallResult(Result);
  }

  // Linux commits the transfer before offset copyout. It attempts both output
  // pointers in order even if the input-offset copyout faults; preserve both
  // visible writes and return EFAULT if either one fails.
  bool CopyoutFailed = false;
  if (GuestInOffset != 0 && !CopyOffsetToGuest(GuestInOffset, &InOffset)) {
    CopyoutFailed = true;
  }
  if (GuestOutOffset != 0 && !CopyOffsetToGuest(GuestOutOffset, &OutOffset)) {
    CopyoutFailed = true;
  }
  return CopyoutFailed ? ErrorResult(EFAULT) : static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestCopyFileRange32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t InFD, std::uint32_t GuestInOffset, std::int32_t OutFD,
                            std::uint32_t GuestOutOffset, std::uint32_t Length, std::uint32_t Flags) {
  return WafexGuestCopyFileRange64(Frame, InFD, static_cast<std::uint64_t>(GuestInOffset), OutFD,
                                     static_cast<std::uint64_t>(GuestOutOffset), static_cast<std::uint64_t>(Length), Flags);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSplice64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t InFD,
                                                                     std::uint64_t GuestInOffset, std::int32_t OutFD,
                                                                     std::uint64_t GuestOutOffset, std::uint64_t Length, std::uint32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // The Linux syscall accepts a zero length before checking flags, descriptors
  // or offsets.
  if (Length == 0) {
    return 0;
  }
  if ((Flags & ~SpliceFlagsAll) != 0) {
    return ErrorResult(EINVAL);
  }

  std::int64_t InOffset {};
  std::int64_t OutOffset {};
  long HostInOffset = 0L;
  long HostOutOffset = 0L;
  bool InOffsetCopyFailed = false;
  bool OutOffsetCopyFailed = false;
  // The kernel copies off_out first, then off_in.
  if (GuestOutOffset != 0) {
    if (CopyOffsetFromGuest(GuestOutOffset, &OutOffset)) {
      HostOutOffset = static_cast<long>(reinterpret_cast<std::uintptr_t>(&OutOffset));
    } else {
      // Keep the pointer non-NULL so the syscall itself decides whether a
      // pipe-side ESPIPE or the ordinary copy_from_user EFAULT takes priority.
      OutOffsetCopyFailed = true;
      HostOutOffset = InvalidUserPointer;
    }
  }
  if (GuestInOffset != 0) {
    if (CopyOffsetFromGuest(GuestInOffset, &InOffset)) {
      HostInOffset = static_cast<long>(reinterpret_cast<std::uintptr_t>(&InOffset));
    } else {
      InOffsetCopyFailed = true;
      HostInOffset = InvalidUserPointer;
    }
  }

  int StableInFD = -1;
  bool BorrowedStableInFD = false;
  std::optional<long> PipeToFileResult;
  if (!OutOffsetCopyFailed && !InOffsetCopyFailed) {
    if (GuestInOffset == 0) {
      errno = 0;
      PipeToFileResult = FEX::HLE::WafexSplicePipeToFileStable(
        Frame, FEX::HLE::_SyscallHandler, InFD, OutFD, GuestOutOffset != 0 ? &OutOffset : nullptr, Length, Flags);
    }
    if (!PipeToFileResult) {
      const std::uint64_t SyncResult = FEX::HLE::WafexPrepareSpliceInputSync(
        Frame, FEX::HLE::_SyscallHandler, InFD, OutFD, GuestInOffset != 0 ? &InOffset : nullptr, GuestOutOffset != 0, Length,
        StableInFD, BorrowedStableInFD);
      if (SyncResult != 0) {
        return SyncResult;
      }
    }
  }
  ScopedStableDescriptor StableSource {BorrowedStableInFD ? -1 : StableInFD};

  long Result;
  if (PipeToFileResult) {
    Result = *PipeToFileResult;
  } else {
    if (BorrowedStableInFD && FEX::HLE::WafexBorrowedReadFDIsStale(StableInFD)) {
      errno = ESTALE;
      Result = -1;
    } else {
      errno = 0;
      Result = ::syscall(static_cast<long>(SYS_splice), static_cast<long>(StableInFD >= 0 ? StableInFD : InFD), HostInOffset,
                         static_cast<long>(OutFD), HostOutOffset, static_cast<long>(Length), static_cast<long>(Flags));
    }
  }
  if (Result < 0) {
    return SyscallResult(Result);
  }

  // A failed offset copyin must be rejected by the syscall before it transfers
  // data. Keep this defensive check before any copyout to avoid writing the
  // zero-initialized local when a platform violates that contract.
  if (OutOffsetCopyFailed || InOffsetCopyFailed) {
    return ErrorResult(EFAULT);
  }

  // __do_splice copies offsets back only for nonnegative results, in output
  // then input order. An output-offset fault returns immediately; an input
  // offset fault occurs after the output offset may already have been written.
  if (GuestOutOffset != 0 && !CopyOffsetToGuest(GuestOutOffset, &OutOffset)) {
    return ErrorResult(EFAULT);
  }
  if (GuestInOffset != 0 && !CopyOffsetToGuest(GuestInOffset, &InOffset)) {
    return ErrorResult(EFAULT);
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSplice32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t InFD,
                                                                     std::uint32_t GuestInOffset, std::int32_t OutFD,
                                                                     std::uint32_t GuestOutOffset, std::uint32_t Length, std::uint32_t Flags) {
  return WafexGuestSplice64(Frame, InFD, static_cast<std::uint64_t>(GuestInOffset), OutFD, static_cast<std::uint64_t>(GuestOutOffset),
                              static_cast<std::uint64_t>(Length), Flags);
}
