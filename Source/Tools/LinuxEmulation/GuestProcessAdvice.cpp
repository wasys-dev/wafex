// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestProcessAdvice.h"

#include "Tools/LinuxEmulation/GuestAdvice.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/ThreadManager.h"

#include <FEXCore/Core/CoreState.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include "Tools/LinuxEmulation/SyscallSoundnessValidation.h"
#include <climits>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <new>
#include <stdexcept>
#include <sys/ioctl.h>
#include <unistd.h>

namespace {
constexpr std::uint64_t LinuxPageSize = 4096;
constexpr std::uint64_t LinuxMaxIOVec = 1024;
constexpr std::uint64_t LinuxMaxRWCount = static_cast<std::uint64_t>(INT_MAX) & ~(LinuxPageSize - 1);
constexpr std::uint64_t LinuxGuest32AddressLimit = std::uint64_t {1} << 32;

struct GuestIOVectorEntry {
  std::uint64_t Base;
  std::uint64_t Length;
};

struct GuestIOVectorEntry32 {
  std::uint32_t Base;
  std::uint32_t Length;
};

static_assert(sizeof(long) == sizeof(std::uint64_t));
static_assert(sizeof(std::uintptr_t) == sizeof(std::uint64_t));
static_assert(sizeof(GuestIOVectorEntry) == 16);
static_assert(offsetof(GuestIOVectorEntry, Base) == 0);
static_assert(offsetof(GuestIOVectorEntry, Length) == 8);
static_assert(sizeof(GuestIOVectorEntry32) == 8);
static_assert(offsetof(GuestIOVectorEntry32, Base) == 0);
static_assert(offsetof(GuestIOVectorEntry32, Length) == 4);
static_assert(IOV_MAX == LinuxMaxIOVec);

// Linux 7.1's pidfd_info v3 ABI. Keep the small UAPI layout local because
// linux/pidfd.h includes linux/fcntl.h, which conflicts with libc fcntl types.
struct LinuxPidFDInfo {
  std::uint64_t Mask;
  std::uint64_t CGroupID;
  std::uint32_t PID;
  std::uint32_t TGID;
  std::uint32_t PPID;
  std::uint32_t RUID;
  std::uint32_t RGID;
  std::uint32_t EUID;
  std::uint32_t EGID;
  std::uint32_t SUID;
  std::uint32_t SGID;
  std::uint32_t FSUID;
  std::uint32_t FSGID;
  std::int32_t ExitCode;
  std::uint32_t CoreDumpMask;
  std::uint32_t CoreDumpSignal;
  std::uint32_t CoreDumpCode;
  std::uint32_t CoreDumpPadding;
  std::uint64_t SupportedMask;
};
static_assert(sizeof(LinuxPidFDInfo) == 88);
static_assert(offsetof(LinuxPidFDInfo, PID) == 16);
static_assert(offsetof(LinuxPidFDInfo, TGID) == 20);
constexpr std::uint64_t PidFDInfoPID = 1ULL << 0;
constexpr unsigned long PidFDGetInfoRequest = _IOWR(0xFF, 11, LinuxPidFDInfo);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

bool IsNumericallyValidGuestRange(std::uint64_t Base, std::uint64_t Length, std::uint64_t GuestAddressLimit) noexcept {
  return Base <= GuestAddressLimit && Length <= GuestAddressLimit - Base;
}

class ScopedFD final {
public:
  explicit ScopedFD(int FD) noexcept
    : FD {FD} {}
  ScopedFD(const ScopedFD&) = delete;
  ScopedFD& operator=(const ScopedFD&) = delete;
  ~ScopedFD() {
    if (FD >= 0) {
      static_cast<void>(::close(FD));
    }
  }

  int Get() const noexcept {
    return FD;
  }

private:
  int FD;
};

long DuplicatePidFD(int PidFD) noexcept {
  errno = 0;
  const int Duplicated = ::fcntl(PidFD, F_DUPFD_CLOEXEC, 0);
  if (Duplicated < 0) {
    return -(static_cast<long>(errno != 0 ? errno : EIO));
  }
  return Duplicated;
}

long ReadPidFDInfo(int PidFD, LinuxPidFDInfo& Info) noexcept {
  Info = {};
  // PIDFD_GET_INFO uses the input mask to select the requested fields.
  Info.Mask = PidFDInfoPID;
  errno = 0;
  if (::ioctl(PidFD, PidFDGetInfoRequest, &Info) < 0) {
    const int Error = errno != 0 ? errno : EIO;
    // pidfd_get_task() reports EBADF for an ordinary descriptor. The
    // PIDFD_GET_INFO ioctl reaches the descriptor's ioctl implementation and
    // reports ENOTTY instead, so translate only this validation result.
    return -(static_cast<long>(Error == ENOTTY ? EBADF : Error));
  }
  return 0;
}

std::uint64_t AdviseGuestProcess(FEXCore::Core::CpuStateFrame* Frame, std::int32_t PidFD, std::uint64_t GuestIOV, std::uint64_t GuestVLen,
                                 std::int32_t Advice, std::uint32_t Flags, bool IsCompat32) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // process_madvise rejects flags before importing the iovec array.
  if (Flags != 0) {
    return ErrorResult(EINVAL);
  }

  if (!FEX::HLE::IsValidProcessMadviseVLen(GuestVLen, LinuxMaxIOVec)) {
    // import_iovec checks UIO_MAXIOV before dereferencing the vector pointer.
    return ErrorResult(EINVAL);
  }

  const std::uint32_t Count = static_cast<std::uint32_t>(GuestVLen);
  const std::uint64_t GuestAddressLimit = IsCompat32 ? LinuxGuest32AddressLimit : FEX::HLE::SyscallHandler::TASK_MAX_64BIT;

  std::array<GuestIOVectorEntry, LinuxMaxIOVec> GuestEntries {};
  if (Count != 0) {
    const std::uint64_t DescriptorBytes = static_cast<std::uint64_t>(Count) *
                                         (IsCompat32 ? sizeof(GuestIOVectorEntry32) : sizeof(GuestIOVectorEntry));
    if (GuestIOV == 0 || !IsNumericallyValidGuestRange(GuestIOV, DescriptorBytes, GuestAddressLimit) || GuestIOV > UINTPTR_MAX) {
      // import_iovec reports descriptor-array faults before pidfd lookup.
      return ErrorResult(EFAULT);
    }

    const std::uint64_t EntryBytes = IsCompat32 ? sizeof(GuestIOVectorEntry32) : sizeof(GuestIOVectorEntry);
    for (std::uint32_t Index = 0; Index < Count; ++Index) {
      const std::uint64_t EntryAddress = GuestIOV + static_cast<std::uint64_t>(Index) * EntryBytes;
      std::uint64_t RawLength {};
      const std::uint64_t LengthAddress = EntryAddress + (IsCompat32 ? offsetof(GuestIOVectorEntry32, Length) : offsetof(GuestIOVectorEntry, Length));
      if (IsCompat32) {
        std::uint32_t CompatLength {};
        if (Wasm64CopyFromUser(&CompatLength, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(LengthAddress)), sizeof(CompatLength)) != 0) {
          return ErrorResult(EFAULT);
        }
        RawLength = CompatLength;

        std::uint32_t CompatBase {};
        if (Wasm64CopyFromUser(&CompatBase, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(EntryAddress)), sizeof(CompatBase)) != 0) {
          return ErrorResult(EFAULT);
        }
        if (std::bit_cast<std::int32_t>(CompatLength) < 0) {
          return ErrorResult(EINVAL);
        }
        GuestEntries[Index] = {CompatBase, RawLength};
      } else {
        if (Wasm64CopyFromUser(&RawLength, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(LengthAddress)), sizeof(RawLength)) != 0) {
          return ErrorResult(EFAULT);
        }

        std::uint64_t Base {};
        if (Wasm64CopyFromUser(&Base, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(EntryAddress)), sizeof(Base)) != 0) {
          return ErrorResult(EFAULT);
        }
        if (std::bit_cast<std::int64_t>(RawLength) < 0) {
          return ErrorResult(EINVAL);
        }
        GuestEntries[Index] = {Base, RawLength};
      }
    }
  }

  std::uint64_t TotalLength {};
  for (std::uint32_t Index = 0; Index < Count; ++Index) {
    const std::uint64_t Base = GuestEntries[Index].Base;
    const std::uint64_t RawLength = GuestEntries[Index].Length;
    std::uint64_t ImportedLength {};
    bool IsRangeValid {};

    if (Count == 1) {
      // Linux's one-entry import path uses import_ubuf, which caps the length
      // before access_ok.
      ImportedLength = std::min(RawLength, LinuxMaxRWCount);
      IsRangeValid = IsNumericallyValidGuestRange(Base, ImportedLength, GuestAddressLimit);
    } else {
      IsRangeValid = IsNumericallyValidGuestRange(Base, RawLength, GuestAddressLimit);
      if (IsRangeValid) {
        ImportedLength = std::min(RawLength, LinuxMaxRWCount - TotalLength);
      }
    }

    if (!IsRangeValid) {
      // access_ok runs during import_iovec, before pidfd_get_task.
      return ErrorResult(EFAULT);
    }
    GuestEntries[Index].Length = ImportedLength;
    TotalLength += ImportedLength;
  }

  const long Duplicated = DuplicatePidFD(PidFD);
  if (Duplicated < 0) {
    return ErrorResult(static_cast<int>(-Duplicated));
  }
  ScopedFD StablePidFD {static_cast<int>(Duplicated)};

  LinuxPidFDInfo Info {};
  const long InfoResult = ReadPidFDInfo(StablePidFD.Get(), Info);
  if (InfoResult < 0) {
    return static_cast<std::uint64_t>(InfoResult);
  }
  if ((Info.Mask & PidFDInfoPID) == 0 || Info.PID == 0 || Info.TGID == 0) {
    return ErrorResult(EOPNOTSUPP);
  }

  auto* ThreadObject = Frame->Thread == nullptr ? nullptr : FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame);
  auto* Context = Frame->Thread == nullptr ? nullptr : Frame->Thread->CTX;
  auto* Handler = FEX::HLE::_SyscallHandler;
  if (ThreadObject == nullptr || Context == nullptr || Handler == nullptr || ThreadObject->Thread == nullptr ||
      ThreadObject->Thread->CTX != Context || Info.TGID != static_cast<std::uint32_t>(::getpid()) || Info.TGID != ThreadObject->ThreadInfo.PID) {
    return ErrorResult(EOPNOTSUPP);
  }

  if (TotalLength == 0) {
    // The software mapping implementation validates the advice first, then
    // handles a zero-length range without inspecting or changing mappings.
    // This preserves its supported-advice boundary without calling the
    // unavailable NOMMU process_madvise syscall.
    return FEX::HLE::WasmAdviseGuestMemory(Context, Handler, Frame->Thread, 0, 0, Advice);
  }

  std::uint64_t CompletedBytes {};
  for (std::uint32_t Index = 0; Index < Count; ++Index) {
    const std::uint64_t Length = GuestEntries[Index].Length;
    if (Length == 0) {
      continue;
    }

    const std::uint64_t Result = FEX::HLE::WasmAdviseGuestMemory(Context, Handler, Frame->Thread, GuestEntries[Index].Base, Length, Advice);
    const std::int64_t SignedResult = std::bit_cast<std::int64_t>(Result);
    if (SignedResult < 0) {
      return CompletedBytes != 0 ? CompletedBytes : Result;
    }
    CompletedBytes += Length;
  }
  return CompletedBytes;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestProcessMadvise64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t PidFD, std::uint64_t GuestIOV, std::uint64_t VLen, std::int32_t Advice, std::uint32_t Flags) {
  try {
    return AdviseGuestProcess(Frame, PidFD, GuestIOV, VLen, Advice, Flags, false);
  } catch (const std::bad_alloc&) {
    return ErrorResult(ENOMEM);
  } catch (const std::length_error&) {
    return ErrorResult(ENOMEM);
  }
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestProcessMadvise32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t PidFD, std::uint32_t GuestIOV, std::uint32_t VLen, std::int32_t Advice,
  std::uint32_t Flags) {
  try {
    return AdviseGuestProcess(Frame, PidFD, GuestIOV, VLen, Advice, Flags, true);
  } catch (const std::bad_alloc&) {
    return ErrorResult(ENOMEM);
  } catch (const std::length_error&) {
    return ErrorResult(ENOMEM);
  }
}
