// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestInterfaceList.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <linux/sockios.h>
#include <sys/syscall.h>

namespace {
struct alignas(8) X64Ifconf {
  std::int32_t Length;
  std::uint32_t Padding;
  std::uint64_t Buffer;
};

struct alignas(8) X64IfreqStorage {
  std::array<std::byte, 40> Bytes;
};

struct GuestIfconf32 {
  std::int32_t Length;
  std::uint32_t Buffer;
};

struct GuestIfreq32Storage {
  std::array<std::byte, 16> Name;
  std::array<std::byte, 16> Address;
};

static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));
static_assert(sizeof(X64Ifconf) == 16);
static_assert(offsetof(X64Ifconf, Length) == 0);
static_assert(offsetof(X64Ifconf, Buffer) == 8);
static_assert(sizeof(X64IfreqStorage) == 40);
static_assert(sizeof(GuestIfconf32) == 8);
static_assert(offsetof(GuestIfconf32, Length) == 0);
static_assert(offsetof(GuestIfconf32, Buffer) == 4);
static_assert(sizeof(GuestIfreq32Storage) == 32);
static_assert(offsetof(GuestIfreq32Storage, Name) == 0);
static_assert(offsetof(GuestIfreq32Storage, Address) == 16);

#if !defined(SYS_ioctl)
#error "Wasm64 interface-list support requires SYS_ioctl"
#endif

std::uint64_t NegativeErrno(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

void* InvalidHostPointer() noexcept {
  return reinterpret_cast<void*>(std::numeric_limits<std::uintptr_t>::max());
}

bool GuestRangeFits(std::uint64_t Address, std::size_t Size) noexcept {
  return Address != 0 && Address <= std::numeric_limits<std::uintptr_t>::max() &&
         Size <= std::numeric_limits<std::uintptr_t>::max() - static_cast<std::uintptr_t>(Address);
}

std::uint64_t FinishSyscall(long Result) noexcept {
  if (Result == -1) {
    const int Error = errno;
    return NegativeErrno(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}

long RawIfconfIoctl(std::int32_t FD, void* Argument) noexcept {
  errno = 0;
  return Wafex::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(SIOCGIFCONF),
                              static_cast<long>(reinterpret_cast<std::uintptr_t>(Argument)));
}

} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestInterfaceList64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestIfconfAddress) {
  if (Frame == nullptr) {
    return NegativeErrno(EFAULT);
  }
  if (FD < 0) {
    return NegativeErrno(EBADF);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  X64Ifconf Ifconf {};
  if (!GuestRangeFits(GuestIfconfAddress, sizeof(Ifconf)) ||
      Wasm64CopyFromUser(&Ifconf, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestIfconfAddress)), sizeof(Ifconf)) != 0) {
    return FinishSyscall(RawIfconfIoctl(FD, InvalidHostPointer()));
  }

  const std::uint64_t GuestBuffer = Ifconf.Buffer;
  const std::int32_t RequestedLength = Ifconf.Length;
  std::array<std::byte, sizeof(X64IfreqStorage)> DummyBuffer {};
  alignas(X64IfreqStorage) std::array<std::byte, 512> StackBuffer {};
  std::unique_ptr<std::byte, decltype(&std::free)> OwnedBuffer {nullptr, &std::free};
  void* HostBuffer = nullptr;

  if (GuestBuffer != 0) {
    // Keep a non-null host pointer for non-null guest buffers even when the
    // requested length is too small or negative. The kernel distinguishes
    // that case from the NULL-buffer size-query form.
    HostBuffer = DummyBuffer.data();
    if (RequestedLength >= static_cast<std::int32_t>(sizeof(X64IfreqStorage))) {
      const auto BufferSize = static_cast<std::size_t>(RequestedLength);
      if (BufferSize <= StackBuffer.size()) {
        HostBuffer = StackBuffer.data();
      } else {
        OwnedBuffer.reset(static_cast<std::byte*>(std::malloc(BufferSize)));
        if (!OwnedBuffer) {
          return NegativeErrno(ENOMEM);
        }
        HostBuffer = OwnedBuffer.get();
      }
    }
  }

  Ifconf.Buffer = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(HostBuffer));
  const auto Result = RawIfconfIoctl(FD, &Ifconf);
  const auto GuestResult = FinishSyscall(Result);
  if (Result != 0) {
    return GuestResult;
  }

  const std::int32_t ReturnedLength = Ifconf.Length;
  if (ReturnedLength < 0) {
    return NegativeErrno(EIO);
  }

  if (GuestBuffer != 0) {
    if ((RequestedLength <= 0 && ReturnedLength != 0) || (RequestedLength > 0 && ReturnedLength > RequestedLength) ||
        ReturnedLength % static_cast<std::int32_t>(sizeof(X64IfreqStorage)) != 0) {
      return NegativeErrno(EIO);
    }

    const std::size_t OutputSize = static_cast<std::size_t>(ReturnedLength);
    for (std::size_t Offset = 0; Offset < OutputSize; Offset += sizeof(X64IfreqStorage)) {
      if (GuestBuffer > std::numeric_limits<std::uintptr_t>::max() ||
          Offset > std::numeric_limits<std::uintptr_t>::max() - static_cast<std::uintptr_t>(GuestBuffer)) {
        return NegativeErrno(EFAULT);
      }
      const auto Destination = static_cast<std::uintptr_t>(GuestBuffer) + Offset;
      if (sizeof(X64IfreqStorage) - 1 > std::numeric_limits<std::uintptr_t>::max() - Destination) {
        return NegativeErrno(EFAULT);
      }

      const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(Destination),
                                              static_cast<const std::byte*>(HostBuffer) + Offset, sizeof(X64IfreqStorage));
      if (CopyError != 0) {
        // The kernel preserves already copied records but skips ifc_len when
        // a later ifreq copy faults. Keep the same prefix behavior.
        return NegativeErrno(EFAULT);
      }
    }
  }

  // dev_ifconf writes only ifc_len after all nested records succeed. Leave
  // outer padding and the original nested guest pointer untouched.
  const int CopyError =
    Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestIfconfAddress)), &ReturnedLength, sizeof(ReturnedLength));
  return CopyError == 0 ? GuestResult : NegativeErrno(EFAULT);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestInterfaceList32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestIfconfAddress) {
  if (Frame == nullptr) {
    return NegativeErrno(EFAULT);
  }
  if (FD < 0) {
    return NegativeErrno(EBADF);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  GuestIfconf32 GuestIfconf {};
  if (!GuestRangeFits(GuestIfconfAddress, sizeof(GuestIfconf)) ||
      Wasm64CopyFromUser(&GuestIfconf, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestIfconfAddress)), sizeof(GuestIfconf)) != 0) {
    // ioctl validates the descriptor before copying the outer ifconf. Leave
    // that decision to the real host syscall when the guest input is bad.
    return FinishSyscall(RawIfconfIoctl(FD, InvalidHostPointer()));
  }

  const std::uint32_t GuestBuffer = GuestIfconf.Buffer;
  const std::int32_t RequestedLength = GuestIfconf.Length;
  std::array<std::byte, sizeof(X64IfreqStorage)> DummyBuffer {};
  std::unique_ptr<std::byte, decltype(&std::free)> OwnedBuffer {nullptr, &std::free};
  X64Ifconf HostIfconf {};
  std::int32_t ReturnedGuestLength {};

  if (GuestBuffer == 0) {
    // A null guest buffer is the traditional required-size query. The host
    // reports bytes in its 40-byte ifreq ABI; convert complete records below.
    HostIfconf.Length = RequestedLength;
    HostIfconf.Buffer = 0;
    const long Result = RawIfconfIoctl(FD, &HostIfconf);
    const std::uint64_t GuestResult = FinishSyscall(Result);
    if (Result != 0) {
      return GuestResult;
    }
    if (HostIfconf.Length < 0 || HostIfconf.Length % static_cast<std::int32_t>(sizeof(X64IfreqStorage)) != 0) {
      return NegativeErrno(EIO);
    }
    const std::int64_t Records = HostIfconf.Length / static_cast<std::int32_t>(sizeof(X64IfreqStorage));
    ReturnedGuestLength = static_cast<std::int32_t>(Records * sizeof(GuestIfreq32Storage));
  } else if (RequestedLength < static_cast<std::int32_t>(sizeof(GuestIfreq32Storage))) {
    // Preserve non-null/short-buffer behavior without allocating. No complete
    // guest ifreq fits; the host's 40-byte record size will also emit none.
    HostIfconf.Length = RequestedLength;
    HostIfconf.Buffer = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(DummyBuffer.data()));
    const long Result = RawIfconfIoctl(FD, &HostIfconf);
    const std::uint64_t GuestResult = FinishSyscall(Result);
    if (Result != 0) {
      return GuestResult;
    }
    if (HostIfconf.Length != 0) {
      return NegativeErrno(EIO);
    }
    ReturnedGuestLength = 0;
  } else {
    // Query the actual host record count first. This validates FD/ioctl before
    // allocation and bounds staging memory by interfaces currently present,
    // not by an arbitrarily large guest ifc_len.
    X64Ifconf Query {};
    Query.Length = 0;
    Query.Buffer = 0;
    long Result = RawIfconfIoctl(FD, &Query);
    std::uint64_t GuestResult = FinishSyscall(Result);
    if (Result != 0) {
      return GuestResult;
    }
    if (Query.Length < 0 || Query.Length % static_cast<std::int32_t>(sizeof(X64IfreqStorage)) != 0) {
      return NegativeErrno(EIO);
    }

    const std::uint64_t HostRecordCount = static_cast<std::uint32_t>(Query.Length) / sizeof(X64IfreqStorage);
    const std::uint64_t GuestRecordCapacity = static_cast<std::uint32_t>(RequestedLength) / sizeof(GuestIfreq32Storage);
    const std::uint64_t RecordsToStage = HostRecordCount < GuestRecordCapacity ? HostRecordCount : GuestRecordCapacity;
    const std::uint64_t HostCapacity64 = RecordsToStage * sizeof(X64IfreqStorage);
    if (HostCapacity64 > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()) ||
        HostCapacity64 > std::numeric_limits<std::size_t>::max()) {
      return NegativeErrno(EOVERFLOW);
    }

    alignas(X64IfreqStorage) std::array<std::byte, 512> StackBuffer32 {};
    void* HostBuffer32 = DummyBuffer.data();
    if (HostCapacity64 != 0) {
      const auto BufferSize = static_cast<std::size_t>(HostCapacity64);
      if (BufferSize <= StackBuffer32.size()) {
        HostBuffer32 = StackBuffer32.data();
      } else {
        OwnedBuffer.reset(static_cast<std::byte*>(std::malloc(BufferSize)));
        if (!OwnedBuffer) {
          return NegativeErrno(ENOMEM);
        }
        HostBuffer32 = OwnedBuffer.get();
      }
    }

    HostIfconf.Length = static_cast<std::int32_t>(HostCapacity64);
    HostIfconf.Buffer = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(HostBuffer32));
    Result = RawIfconfIoctl(FD, &HostIfconf);
    GuestResult = FinishSyscall(Result);
    if (Result != 0) {
      return GuestResult;
    }
    if (HostIfconf.Length < 0 || HostIfconf.Length > static_cast<std::int32_t>(HostCapacity64) ||
        HostIfconf.Length % static_cast<std::int32_t>(sizeof(X64IfreqStorage)) != 0) {
      return NegativeErrno(EIO);
    }

    const std::size_t HostBytes = static_cast<std::size_t>(HostIfconf.Length);
    const std::size_t HostRecordSize = sizeof(X64IfreqStorage);
    const std::size_t GuestRecordSize = sizeof(GuestIfreq32Storage);
    const std::size_t GuestRecordCount = HostBytes / HostRecordSize;
    for (std::size_t Index = 0; Index < GuestRecordCount; ++Index) {
      const std::uint64_t Offset = Index * GuestRecordSize;
      if (Offset > std::numeric_limits<std::uint32_t>::max() || GuestBuffer > std::numeric_limits<std::uint32_t>::max() - Offset ||
          GuestRecordSize - 1 > std::numeric_limits<std::uint32_t>::max() - (GuestBuffer + Offset)) {
        return NegativeErrno(EFAULT);
      }

      const auto Destination = static_cast<std::uintptr_t>(static_cast<std::uint64_t>(GuestBuffer) + Offset);
      const auto* Source = static_cast<const std::byte*>(HostBuffer32) + Index * HostRecordSize;
      if (Wasm64CopyToUser(reinterpret_cast<void*>(Destination), Source, GuestRecordSize) != 0) {
        // Match dev_ifconf's prefix behavior: retain already copied records,
        // but do not update the outer length after a nested copy fault.
        return NegativeErrno(EFAULT);
      }
    }

    const std::int64_t GuestLength = static_cast<std::int64_t>(GuestRecordCount) * GuestRecordSize;
    if (GuestLength > std::numeric_limits<std::int32_t>::max()) {
      return NegativeErrno(EOVERFLOW);
    }
    ReturnedGuestLength = static_cast<std::int32_t>(GuestLength);
  }

  // Update only ifc_len after all nested records succeed. Leave the guest
  // buffer pointer and outer padding untouched.
  const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestIfconfAddress)), &ReturnedGuestLength,
                                          sizeof(ReturnedGuestLength));
  return CopyError == 0 ? 0 : NegativeErrno(EFAULT);
}
