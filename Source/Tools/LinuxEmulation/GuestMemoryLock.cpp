// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestMemoryLock.h"

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/GuestMemory.h"
#include "wafex/GuestPathCopy.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <linux/limits.h>

namespace {
constexpr std::uint64_t GuestPageSize = 4096;
constexpr std::uint64_t GuestPageMask = GuestPageSize - 1;
constexpr std::uint64_t GuestTaskAddressLimit = std::uint64_t {1} << 48;
constexpr std::uint32_t GuestMlockOnFault = 0x01;

#if !defined(ARCHITECTURE_wasm64)
thread_local FEXCore::CPU::WasmGuestAddressSpace* g_TestAddressSpace = nullptr;
#endif

FEXCore::CPU::WasmGuestAddressSpace* ResolveAddressSpace(FEXCore::Core::CpuStateFrame* Frame) noexcept {
#if defined(ARCHITECTURE_wasm64)
  return Frame != nullptr ? Frame->WasmAddressSpace : nullptr;
#else
  (void)Frame;
  return g_TestAddressSpace;
#endif
}

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

bool ComputePageAlignedRange(std::uint64_t Addr, std::uint64_t Len, std::uint64_t& OutStart, std::uint64_t& OutLen) noexcept {
  if (Len == 0) {
    OutStart = Addr & ~GuestPageMask;
    OutLen = 0;
    return true;
  }
  if (Len > std::numeric_limits<std::uint64_t>::max() - Addr) {
    return false;
  }
  const std::uint64_t End = Addr + Len;
  if (End > std::numeric_limits<std::uint64_t>::max() - GuestPageMask) {
    return false;
  }
  const std::uint64_t RoundedEnd = (End + GuestPageMask) & ~GuestPageMask;
  const std::uint64_t AlignedStart = Addr & ~GuestPageMask;
  if (RoundedEnd > GuestTaskAddressLimit || RoundedEnd < AlignedStart) {
    return false;
  }
  OutStart = AlignedStart;
  OutLen = RoundedEnd - AlignedStart;
  return true;
}

std::uint64_t ValidateMappedRange(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len) noexcept {
  if (Len == 0) {
    return 0;
  }
  std::uint64_t AlignedStart {};
  std::uint64_t AlignedLen {};
  if (!ComputePageAlignedRange(Addr, Len, AlignedStart, AlignedLen)) {
    return ErrorResult(ENOMEM);
  }
  auto* AddressSpace = ResolveAddressSpace(Frame);
  if (AddressSpace == nullptr) {
    return ErrorResult(ENOMEM);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  FEXCore::CPU::WasmGuestMemoryGuard Guard;
  const auto Check = AddressSpace->CheckLocked(AlignedStart, AlignedLen, 0, Guard);
  if (Check.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None) {
    return ErrorResult(ENOMEM);
  }
  return 0;
}

int ValidateGuestString(std::uint64_t GuestAddress) noexcept {
  if (GuestAddress == 0 || GuestAddress > std::numeric_limits<std::uintptr_t>::max()) {
    return EFAULT;
  }
  char Scratch[PATH_MAX];
  return FEX::HLE::CopyGuestPathChunked(GuestAddress, Scratch, sizeof(Scratch),
                                        [](std::uint64_t Address, char* Dst, std::size_t Size) noexcept {
                                          return Wasm64CopyFromUser(Dst, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address)),
                                                                     Size);
                                        });
}
} // namespace

#if !defined(ARCHITECTURE_wasm64)
namespace Wafex {
void SetGuestMemoryLockTestAddressSpace(FEXCore::CPU::WasmGuestAddressSpace* AddressSpace) noexcept {
  g_TestAddressSpace = AddressSpace;
}
} // namespace Wafex
#endif

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMlock64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len) {
  return ValidateMappedRange(Frame, Addr, Len);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMunlock64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len) {
  return ValidateMappedRange(Frame, Addr, Len);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMlock264(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len, std::uint32_t Flags) {
  if ((Flags & ~GuestMlockOnFault) != 0) {
    return ErrorResult(EINVAL);
  }
  return ValidateMappedRange(Frame, Addr, Len);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSetMempolicyHomeNode64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Start, std::uint64_t Len,
  std::uint64_t HomeNode, std::uint64_t Flags) {
  if ((Start & GuestPageMask) != 0 || Flags != 0 || HomeNode != 0) {
    return ErrorResult(EINVAL);
  }
  return ValidateMappedRange(Frame, Start, Len);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestAcct64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestFilename) {
  if (GuestFilename == 0) {
    return ErrorResult(EPERM);
  }
  if (Frame == nullptr || GuestFilename > std::numeric_limits<std::uintptr_t>::max()) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  const int Err = ValidateGuestString(GuestFilename);
  if (Err != 0) {
    return ErrorResult(Err);
  }
  return ErrorResult(EPERM);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSwapon64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::int32_t SwapFlags) {
  (void)SwapFlags;
  if (Frame == nullptr || GuestPath == 0 || GuestPath > std::numeric_limits<std::uintptr_t>::max()) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  const int Err = ValidateGuestString(GuestPath);
  if (Err != 0) {
    return ErrorResult(Err);
  }
  return ErrorResult(EPERM);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSwapoff64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath) {
  if (Frame == nullptr || GuestPath == 0 || GuestPath > std::numeric_limits<std::uintptr_t>::max()) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  const int Err = ValidateGuestString(GuestPath);
  if (Err != 0) {
    return ErrorResult(Err);
  }
  return ErrorResult(EPERM);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMseal64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len, std::uint64_t Flags) {
  (void)Frame;
  (void)Addr;
  (void)Len;
  (void)Flags;
  return ErrorResult(ENOSYS);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestPkeyMprotect64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len,
  std::int32_t Prot, std::int32_t Pkey) {
  (void)Frame;
  (void)Addr;
  (void)Len;
  (void)Prot;
  if (Pkey != 0) {
    return ErrorResult(EINVAL);
  }
  return ErrorResult(ENOSYS);
}
