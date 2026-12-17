// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestCapabilities.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
constexpr uint32_t CapabilityVersion1 = 0x19980330;
constexpr uint32_t CapabilityVersion2 = 0x20071026;
constexpr uint32_t CapabilityVersion3 = 0x20080522;
constexpr uint32_t KernelCapabilityVersion = CapabilityVersion3;

struct CapabilityHeader {
  uint32_t Version;
  int32_t PID;
};

struct CapabilityData {
  uint32_t Effective;
  uint32_t Permitted;
  uint32_t Inheritable;
};

static_assert(sizeof(void*) == sizeof(uint64_t));
static_assert(sizeof(unsigned long) == sizeof(uint64_t));
static_assert(sizeof(CapabilityHeader) == 8);
static_assert(offsetof(CapabilityHeader, Version) == 0);
static_assert(offsetof(CapabilityHeader, PID) == 4);
static_assert(sizeof(CapabilityData) == 12);
static_assert(offsetof(CapabilityData, Effective) == 0);
static_assert(offsetof(CapabilityData, Permitted) == 4);
static_assert(offsetof(CapabilityData, Inheritable) == 8);

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

unsigned DataWordCount(uint32_t Version) noexcept {
  switch (Version) {
  case CapabilityVersion1:
    return 1;
  case CapabilityVersion2:
  case CapabilityVersion3:
    return 2;
  default:
    return 0;
  }
}

bool ValidateGuestBuffer(uint64_t GuestAddress, size_t Size) noexcept {
  constexpr uint64_t MaxAddress = static_cast<uint64_t>(std::numeric_limits<uintptr_t>::max());
  return GuestAddress != 0 && GuestAddress <= MaxAddress && Size <= MaxAddress - GuestAddress;
}

bool CopyFromGuest(uint64_t GuestAddress, void* Destination, size_t Size) noexcept {
  if (!ValidateGuestBuffer(GuestAddress, Size)) {
    return false;
  }
  return Wasm64CopyFromUser(Destination, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestAddress)), Size) == 0;
}

bool CopyToGuest(uint64_t GuestAddress, const void* Source, size_t Size) noexcept {
  if (!ValidateGuestBuffer(GuestAddress, Size)) {
    return false;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestAddress)), Source, Size) == 0;
}

bool ReadHeaderVersion(uint64_t GuestHeader, uint32_t& Version) noexcept {
  return CopyFromGuest(GuestHeader, &Version, sizeof(Version));
}

bool ReadHeaderPID(uint64_t GuestHeader, int32_t& PID) noexcept {
  if (GuestHeader > UINT64_MAX - offsetof(CapabilityHeader, PID)) {
    return false;
  }
  return CopyFromGuest(GuestHeader + offsetof(CapabilityHeader, PID), &PID, sizeof(PID));
}

uint64_t ReportUnknownVersion(uint64_t GuestHeader, uint64_t GuestData, bool Capget) noexcept {
  if (!CopyToGuest(GuestHeader, &KernelCapabilityVersion, sizeof(KernelCapabilityVersion))) {
    return ErrorResult(EFAULT);
  }
  if (Capget && GuestData == 0) {
    return 0;
  }
  return ErrorResult(EINVAL);
}

uint64_t CaptureSyscallError() noexcept {
  const int Error = errno;
  return ErrorResult(Error != 0 ? Error : EIO);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestCapget64(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestHeader,
                                                                  uint64_t GuestData) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  uint32_t Version {};
  if (!ReadHeaderVersion(GuestHeader, Version)) {
    return ErrorResult(EFAULT);
  }
  const unsigned WordCount = DataWordCount(Version);
  if (WordCount == 0) {
    return ReportUnknownVersion(GuestHeader, GuestData, true);
  }
  // The kernel does not read header.pid when the data pointer is NULL.
  if (GuestData == 0) {
    return 0;
  }

  int32_t PID {};
  if (!ReadHeaderPID(GuestHeader, PID)) {
    return ErrorResult(EFAULT);
  }
  if (PID < 0) {
    return ErrorResult(EINVAL);
  }

  CapabilityHeader Header {Version, PID};
  std::array<CapabilityData, 2> Data {};
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_capget, static_cast<long>(reinterpret_cast<uintptr_t>(&Header)),
                                          static_cast<long>(reinterpret_cast<uintptr_t>(Data.data())));
  if (Result == -1) {
    return CaptureSyscallError();
  }

  const size_t DataSize = WordCount * sizeof(CapabilityData);
  if (!CopyToGuest(GuestData, Data.data(), DataSize)) {
    return ErrorResult(EFAULT);
  }
  return static_cast<uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestCapset64(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestHeader,
                                                                  uint64_t GuestData) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  uint32_t Version {};
  if (!ReadHeaderVersion(GuestHeader, Version)) {
    return ErrorResult(EFAULT);
  }
  const unsigned WordCount = DataWordCount(Version);
  if (WordCount == 0) {
    return ReportUnknownVersion(GuestHeader, GuestData, false);
  }

  int32_t PID {};
  if (!ReadHeaderPID(GuestHeader, PID)) {
    return ErrorResult(EFAULT);
  }
  if (PID != 0) {
    errno = 0;
    const long CurrentPID = Wafex::HostSyscall(SYS_getpid);
    if (CurrentPID == -1) {
      return CaptureSyscallError();
    }
    if (PID != CurrentPID) {
      return ErrorResult(EPERM);
    }
  }

  std::array<CapabilityData, 2> Data {};
  const size_t DataSize = WordCount * sizeof(CapabilityData);
  if (!CopyFromGuest(GuestData, Data.data(), DataSize)) {
    return ErrorResult(EFAULT);
  }

  CapabilityHeader Header {Version, PID};
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_capset, static_cast<long>(reinterpret_cast<uintptr_t>(&Header)),
                                          static_cast<long>(reinterpret_cast<uintptr_t>(Data.data())));
  if (Result == -1) {
    return CaptureSyscallError();
  }
  return static_cast<uint64_t>(Result);
}
