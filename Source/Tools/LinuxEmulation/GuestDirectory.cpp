// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestDirectory.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "wafex/GuestIOBounce.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/x32/Types.h"
#include "LinuxSyscalls/x64/Types.h"

#include <FEXCore/Core/CoreState.h>

#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
struct FreeBuffer {
  void operator()(std::byte* Buffer) const noexcept {
    std::free(Buffer);
  }
};
using HostBuffer = std::unique_ptr<std::byte, FreeBuffer>;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t GetLegacyDents(int FD, std::byte* Buffer, std::uint32_t Count) {
  constexpr std::size_t InputNameOffset = offsetof(FEX::HLE::x64::linux_dirent_64, d_name);
  constexpr std::size_t OutputNameOffset = offsetof(FEX::HLE::x64::linux_dirent, d_name);
  while (true) {
    errno = 0;
    const long HostResult =
      ::syscall(SYSCALL_DEF(getdents64), static_cast<long>(FD), reinterpret_cast<long>(Buffer), static_cast<long>(Count), 0L, 0L, 0L);
    if (HostResult == -1) {
      const int HostError = errno;
      return ErrorResult(HostError == 0 ? EIO : HostError);
    }
    if (HostResult < 0 || static_cast<std::uint64_t>(HostResult) > Count) {
      return ErrorResult(EIO);
    }
    const std::uint64_t RawResult = static_cast<std::uint64_t>(HostResult);
    std::uint64_t InputOffset = 0;
    std::uint64_t OutputOffset = 0;
    std::uint64_t BatchEndCookie = 0;
    FEX::HLE::x64::linux_dirent* LastVisible = nullptr;
    while (InputOffset < RawResult) {
      const std::uint64_t Remaining = RawResult - InputOffset;
      if (Remaining < InputNameOffset + 1) {
        return ErrorResult(EIO);
      }

      const auto* Incoming = reinterpret_cast<const FEX::HLE::x64::linux_dirent_64*>(Buffer + InputOffset);
      const std::uint16_t InputRecordLength = Incoming->d_reclen;
      if (InputRecordLength < InputNameOffset + 1 || InputRecordLength > Remaining) {
        return ErrorResult(EIO);
      }

      const std::uint64_t Inode = Incoming->d_ino;
      const std::uint64_t Offset = Incoming->d_off;
      BatchEndCookie = Offset;
      const std::uint8_t Type = Incoming->d_type;
      const char* Name = Incoming->d_name;
      const std::size_t NameCapacity = InputRecordLength - InputNameOffset;
      const char* NameEnd = static_cast<const char*>(std::memchr(Name, '\0', NameCapacity));
      if (NameEnd == nullptr) {
        return ErrorResult(EIO);
      }
      const std::size_t NameLength = static_cast<std::size_t>(NameEnd - Name);

      // Linux's legacy x86 record places d_type after the NUL-terminated name.
      // Its aligned record size matches the getdents64 input size; keep the
      // source stride separate from the output metadata while converting in place.
      const std::size_t UnalignedOutputLength = OutputNameOffset + NameLength + 2;
      const std::size_t OutputRecordLength = (UnalignedOutputLength + sizeof(std::uint64_t) - 1) & ~(sizeof(std::uint64_t) - 1);
      if (OutputRecordLength > InputRecordLength || OutputRecordLength > std::numeric_limits<std::uint16_t>::max() ||
          OutputOffset > InputOffset || OutputOffset + OutputRecordLength > Count) {
        return ErrorResult(EIO);
      }

      if (!FEX::HLE::_SyscallHandler->FM.IsProtectedFile(FD, Inode)) {
        auto* Outgoing = reinterpret_cast<FEX::HLE::x64::linux_dirent*>(Buffer + OutputOffset);
        std::memmove(reinterpret_cast<std::byte*>(Outgoing) + OutputNameOffset, Name, NameLength + 1);
        Outgoing->d_ino = Inode;
        Outgoing->d_off = Offset;
        Outgoing->d_reclen = static_cast<std::uint16_t>(OutputRecordLength);
        Buffer[OutputOffset + OutputRecordLength - 1] = static_cast<std::byte>(Type);
        LastVisible = Outgoing;
        OutputOffset += OutputRecordLength;
      }

      InputOffset += InputRecordLength;
    }

    // The kernel writes the batch's final directory cookie into its last raw
    // record. If filtering removed trailing records, keep that resume cookie
    // on the last visible record so d_off agrees with the OFD position.
    if (LastVisible != nullptr) {
      LastVisible->d_off = BatchEndCookie;
    }

    // A host batch containing only protected entries consumed directory
    // cookies but has no guest-visible records. Continue until a visible batch,
    // the real host EOF, or the next host error.
    if (OutputOffset != 0 || RawResult == 0) {
      return OutputOffset;
    }
  }
}

std::uint64_t GetLegacyDents32(int FD, std::byte* Buffer, std::uint32_t Count) {
  constexpr std::size_t InputNameOffset = offsetof(FEX::HLE::x64::linux_dirent_64, d_name);
  constexpr std::size_t OutputNameOffset = offsetof(FEX::HLE::x32::linux_dirent_32, d_name);
  constexpr std::size_t OutputAlignment = alignof(decltype(FEX::HLE::x32::linux_dirent_32::d_ino));
  constexpr std::size_t MaxNameBytes = 256; // Linux NAME_MAX bytes plus the terminator.
  constexpr std::size_t HostAlignment = sizeof(std::uint64_t);
  constexpr std::size_t MinimumHostBuffer = (InputNameOffset + MaxNameBytes + HostAlignment - 1) & ~(HostAlignment - 1);
  static_assert(sizeof(FEX::HLE::x32::linux_dirent_32::d_ino) == sizeof(std::uint32_t));
  static_assert(sizeof(FEX::HLE::x32::linux_dirent_32::d_off) == sizeof(std::uint32_t));
  static_assert(offsetof(FEX::HLE::x32::linux_dirent_32, d_ino) == 0);
  static_assert(offsetof(FEX::HLE::x32::linux_dirent_32, d_off) == 4);
  static_assert(offsetof(FEX::HLE::x32::linux_dirent_32, d_reclen) == 8);
  static_assert(OutputNameOffset == 10);
  static_assert(MinimumHostBuffer == 280);
  static_assert(sizeof(off_t) == sizeof(std::uint64_t));

  alignas(HostAlignment) std::byte StackRawBuffer[MinimumHostBuffer];
  std::byte* RawBuffer = Buffer;
  // A record that fits the narrower guest layout can require more host bytes.
  // Allow one maximum-sized host record even for a small guest buffer, then
  // restore its cookie if the converted record cannot be delivered.
  const std::uint32_t HostCount = Count == 0 ? 0 : std::max<std::uint32_t>(Count, MinimumHostBuffer);
  if (Count != 0 && HostCount != Count) {
    RawBuffer = StackRawBuffer;
  }

  std::uint64_t OutputOffset = 0;
  FEX::HLE::x32::linux_dirent_32* LastVisible = nullptr;
  while (true) {
    // Save the cookie needed to undo host getdents64 over-read. The lseek and
    // getdents calls cannot be made atomic against another descriptor sharing
    // this open file description; no OFD identity lock is available here.
    errno = 0;
    const off_t StartCookie = ::lseek(FD, 0, SEEK_CUR);
    const int StartCookieError = StartCookie == static_cast<off_t>(-1) ? (errno == 0 ? EIO : errno) : 0;
    std::uint64_t ResumeCookie = std::bit_cast<std::uint64_t>(static_cast<std::int64_t>(StartCookie));
    bool HaveResumeCookie = StartCookieError == 0;

    const auto RestoreBeforeUnreturnedRecord = [&]() -> int {
      if (!HaveResumeCookie) {
        return StartCookieError == 0 ? EIO : StartCookieError;
      }
      const off_t TargetCookie = std::bit_cast<off_t>(ResumeCookie);
      errno = 0;
      const off_t SeekResult = ::lseek(FD, TargetCookie, SEEK_SET);
      if (SeekResult == static_cast<off_t>(-1)) {
        return errno == 0 ? EIO : errno;
      }
      return SeekResult == TargetCookie ? 0 : EIO;
    };

    errno = 0;
    const long HostResult =
      ::syscall(SYSCALL_DEF(getdents64), static_cast<long>(FD), reinterpret_cast<long>(RawBuffer), static_cast<long>(HostCount), 0L, 0L, 0L);
    if (HostResult == -1) {
      const int HostError = errno;
      return ErrorResult(HostError == 0 ? EIO : HostError);
    }
    if (HostResult < 0 || static_cast<std::uint64_t>(HostResult) > HostCount) {
      return ErrorResult(EIO);
    }

    const std::uint64_t RawResult = static_cast<std::uint64_t>(HostResult);
    if (RawResult == 0) {
      return OutputOffset;
    }

    std::uint64_t InputOffset = 0;
    while (InputOffset < RawResult) {
      const std::uint64_t Remaining = RawResult - InputOffset;
      if (Remaining < InputNameOffset + 1) {
        const int SeekError = RestoreBeforeUnreturnedRecord();
        if (SeekError != 0) {
          return ErrorResult(SeekError);
        }
        if (LastVisible != nullptr) {
          LastVisible->d_off = static_cast<std::uint32_t>(ResumeCookie);
        }
        return OutputOffset == 0 ? ErrorResult(EIO) : OutputOffset;
      }

      const auto* Incoming = reinterpret_cast<const FEX::HLE::x64::linux_dirent_64*>(RawBuffer + InputOffset);
      const std::uint16_t InputRecordLength = Incoming->d_reclen;
      if (InputRecordLength < InputNameOffset + 1 || InputRecordLength > Remaining) {
        const int SeekError = RestoreBeforeUnreturnedRecord();
        if (SeekError != 0) {
          return ErrorResult(SeekError);
        }
        if (LastVisible != nullptr) {
          LastVisible->d_off = static_cast<std::uint32_t>(ResumeCookie);
        }
        return OutputOffset == 0 ? ErrorResult(EIO) : OutputOffset;
      }

      const std::uint64_t Inode = Incoming->d_ino;
      const std::uint64_t NextCookie = Incoming->d_off;
      const std::uint8_t Type = Incoming->d_type;
      const char* Name = Incoming->d_name;
      const std::size_t NameCapacity = InputRecordLength - InputNameOffset;
      const char* NameEnd = static_cast<const char*>(std::memchr(Name, '\0', NameCapacity));
      if (NameEnd == nullptr) {
        const int SeekError = RestoreBeforeUnreturnedRecord();
        if (SeekError != 0) {
          return ErrorResult(SeekError);
        }
        if (LastVisible != nullptr) {
          LastVisible->d_off = static_cast<std::uint32_t>(ResumeCookie);
        }
        return OutputOffset == 0 ? ErrorResult(EIO) : OutputOffset;
      }
      const std::size_t NameLength = static_cast<std::size_t>(NameEnd - Name);
      if (NameLength + 1 > MaxNameBytes) {
        const int SeekError = RestoreBeforeUnreturnedRecord();
        if (SeekError != 0) {
          return ErrorResult(SeekError);
        }
        if (LastVisible != nullptr) {
          LastVisible->d_off = static_cast<std::uint32_t>(ResumeCookie);
        }
        return OutputOffset == 0 ? ErrorResult(EIO) : OutputOffset;
      }

      // The guest filter runs before compat inode truncation, so a protected
      // host entry never changes the guest-visible overflow result.
      if (FEX::HLE::_SyscallHandler->FM.IsProtectedFile(FD, Inode)) {
        ResumeCookie = NextCookie;
        HaveResumeCookie = true;
        InputOffset += InputRecordLength;
        if (LastVisible != nullptr) {
          LastVisible->d_off = static_cast<std::uint32_t>(ResumeCookie);
        }
        continue;
      }

      if (static_cast<std::uint32_t>(Inode) != Inode) {
        const int SeekError = RestoreBeforeUnreturnedRecord();
        if (SeekError != 0) {
          return ErrorResult(SeekError);
        }
        if (LastVisible != nullptr) {
          LastVisible->d_off = static_cast<std::uint32_t>(ResumeCookie);
        }
        return OutputOffset == 0 ? ErrorResult(EOVERFLOW) : OutputOffset;
      }

      // compat_filldir uses offsetof(d_name) + namlen + 2, aligned to the
      // four-byte compat long width. The final byte stores d_type.
      const std::size_t UnalignedOutputLength = OutputNameOffset + NameLength + 2;
      const std::size_t OutputRecordLength = (UnalignedOutputLength + OutputAlignment - 1) & ~(OutputAlignment - 1);
      if (OutputRecordLength > InputRecordLength || OutputRecordLength > std::numeric_limits<std::uint16_t>::max()) {
        const int SeekError = RestoreBeforeUnreturnedRecord();
        if (SeekError != 0) {
          return ErrorResult(SeekError);
        }
        if (LastVisible != nullptr) {
          LastVisible->d_off = static_cast<std::uint32_t>(ResumeCookie);
        }
        return OutputOffset == 0 ? ErrorResult(EIO) : OutputOffset;
      }

      if (OutputOffset > Count || OutputRecordLength > Count - OutputOffset) {
        const int SeekError = RestoreBeforeUnreturnedRecord();
        if (SeekError != 0) {
          return ErrorResult(SeekError);
        }
        if (LastVisible != nullptr) {
          LastVisible->d_off = static_cast<std::uint32_t>(ResumeCookie);
        }
        return OutputOffset == 0 ? ErrorResult(EINVAL) : OutputOffset;
      }

      // Keep a bounded local copy before compacting the raw host buffer.
      char NameCopy[MaxNameBytes];
      std::memcpy(NameCopy, Name, NameLength + 1);
      auto* Outgoing = reinterpret_cast<FEX::HLE::x32::linux_dirent_32*>(Buffer + OutputOffset);
      std::memset(Outgoing, 0, OutputRecordLength);
      std::memcpy(Outgoing->d_name, NameCopy, NameLength + 1);
      Outgoing->d_ino = static_cast<std::uint32_t>(Inode);
      Outgoing->d_off = static_cast<std::uint32_t>(NextCookie);
      Outgoing->d_reclen = static_cast<std::uint16_t>(OutputRecordLength);
      Buffer[OutputOffset + OutputRecordLength - 1] = static_cast<std::byte>(Type);
      LastVisible = Outgoing;
      OutputOffset += OutputRecordLength;

      ResumeCookie = NextCookie;
      HaveResumeCookie = true;
      InputOffset += InputRecordLength;
      LastVisible->d_off = static_cast<std::uint32_t>(ResumeCookie);
    }

    // A batch containing only protected entries was consumed, so fetch the
    // next batch. Any visible record leaves the OFD at its returned cookie.
    if (OutputOffset != 0) {
      return OutputOffset;
    }
  }
}

std::uint64_t GetDents64(int FD, std::byte* Buffer, std::uint32_t Count) {
  while (true) {
    errno = 0;
    const long HostResult =
      ::syscall(SYSCALL_DEF(getdents64), static_cast<long>(FD), reinterpret_cast<long>(Buffer), static_cast<long>(Count), 0L, 0L, 0L);
    if (HostResult == -1) {
      const int HostError = errno;
      return ErrorResult(HostError == 0 ? EIO : HostError);
    }
    if (HostResult < 0 || static_cast<std::uint64_t>(HostResult) > Count) {
      return ErrorResult(EIO);
    }

    std::uint64_t Result = static_cast<std::uint64_t>(HostResult);
    std::uint64_t Offset = 0;
    std::uint64_t BatchEndCookie = 0;
    FEX::HLE::x64::linux_dirent_64* LastVisible = nullptr;
    while (Offset < Result) {
      auto* Incoming = reinterpret_cast<FEX::HLE::x64::linux_dirent_64*>(Buffer + Offset);
      const std::uint64_t Remaining = Result - Offset;
      if (Incoming->d_reclen < offsetof(FEX::HLE::x64::linux_dirent_64, d_name) + 1 || Incoming->d_reclen > Remaining) {
        return ErrorResult(EIO);
      }

      const std::uint16_t RecordLength = Incoming->d_reclen;
      BatchEndCookie = Incoming->d_off;
      if (FEX::HLE::_SyscallHandler->FM.IsProtectedFile(FD, Incoming->d_ino)) {
        const std::uint64_t TailSize = Remaining - RecordLength;
        std::memmove(Incoming, reinterpret_cast<std::byte*>(Incoming) + RecordLength, static_cast<std::size_t>(TailSize));
        Result -= RecordLength;
        continue;
      }
      LastVisible = Incoming;
      Offset += RecordLength;
    }

    // As in the legacy conversion, filtering may remove raw records after the
    // last visible one. Preserve the cookie the kernel committed for this
    // batch instead of returning the visible record's earlier cookie.
    if (LastVisible != nullptr) {
      LastVisible->d_off = BatchEndCookie;
    }

    // As with legacy getdents, do not report EOF while the host still had a
    // batch of entries that the guest filter hid.
    if (Result != 0 || HostResult == 0) {
      return Result;
    }
  }
}

std::uint64_t GetDents(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput, std::uint32_t Count, bool Is64Bit,
                       bool Is32BitLegacy = false) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // The RootFS protection filter is part of the guest-visible directory
  // semantics. Fail closed if its owning syscall handler is unavailable.
  if (FEX::HLE::_SyscallHandler == nullptr) {
    return ErrorResult(EIO);
  }

  static_assert(sizeof(int) == sizeof(std::uint32_t));
  if (Count > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
    // The pinned Linux getdents64 implementation copies the unsigned syscall
    // count into dir_context::count (an int). A nonempty directory then fails
    // in filldir before touching dirent; EOF and bad-FD results still come
    // from the kernel in their normal order. Preserve those results without
    // allocating Count bytes or exposing the guest buffer.
    std::byte NoWriteBuffer {};
    errno = 0;
    const long HostResult =
      ::syscall(SYSCALL_DEF(getdents64), static_cast<long>(FD), reinterpret_cast<long>(&NoWriteBuffer), static_cast<long>(Count), 0L, 0L, 0L);
    if (HostResult == -1) {
      const int HostError = errno;
      return ErrorResult(HostError == 0 ? EIO : HostError);
    }
    if (HostResult < 0) {
      return ErrorResult(EIO);
    }
    // With this kernel ABI, Count > INT_MAX cannot produce a record: the
    // callback rejects every positive reclen before its first user write.
    // Treat a positive response as an unexpected host/kernel contract break
    // instead of parsing bytes that were not allocated.
    return HostResult == 0 ? 0 : ErrorResult(EIO);
  }

  // getdents may return a short batch and callers continue with the directory
  // cookie. Keep staging memory bounded even when the guest advertises a very
  // large output buffer; the guest-visible Count remains unchanged for the
  // result validation and copyout below.
  constexpr std::uint32_t MaxBatchBytes = 64 * 1024;
  const std::uint32_t BatchCount = Count < MaxBatchBytes ? Count : MaxBatchBytes;
  static_assert(sizeof(std::size_t) >= sizeof(std::uint32_t));
  std::byte DummyBuffer {};
  std::byte StackBuffer[FEX::HLE::kGuestIOStackBounceSize];
  FEX::HLE::GuestIOBounceBuffer Allocation {nullptr};
  std::byte* Buffer =
    FEX::HLE::SelectGuestIOBounceBuffer(static_cast<std::size_t>(BatchCount), &DummyBuffer, StackBuffer, sizeof(StackBuffer), Allocation);
  if (!Buffer) {
    return ErrorResult(ENOMEM);
  }

  std::uint64_t Result {};
  if (!Is64Bit) {
    // Translate in the owned buffer after saving each packed record's metadata.
    // The shared native helper mutates d_reclen before advancing its source
    // cursor, which is unsafe when the input and output records alias.
    Result = Is32BitLegacy ? GetLegacyDents32(FD, Buffer, BatchCount) : GetLegacyDents(FD, Buffer, BatchCount);
  } else {
    Result = GetDents64(FD, Buffer, BatchCount);
  }

  // Both native conventions return negative errno values for failures. Do
  // not access the guest output unless the syscall produced bytes.
  if (std::bit_cast<std::int64_t>(Result) < 0) {
    return Result;
  }
  if (Result > Count) {
    return ErrorResult(EIO);
  }
  if (Result != 0) {
    constexpr std::uint64_t MaxAddress = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
    if (GuestOutput == 0 || GuestOutput > MaxAddress || Result > MaxAddress - GuestOutput ||
        Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOutput)), Buffer, static_cast<std::size_t>(Result)) != 0) {
      return ErrorResult(EFAULT);
    }
  }
  return Result;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetdents(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput, std::uint32_t Count) {
  return GetDents(Frame, FD, GuestOutput, Count, false);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetdents32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput, std::uint32_t Count) {
  return GetDents(Frame, FD, GuestOutput, Count, false, true);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetdents64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput, std::uint32_t Count) {
  return GetDents(Frame, FD, GuestOutput, Count, true);
}
