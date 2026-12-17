// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestLegacyUname.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "Common/Linux/LinuxVersion.h"
#include "LinuxSyscalls/Syscalls.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <linux/utsname.h>
#include <sys/utsname.h>

#include <git_version.h>

namespace {
template<std::size_t FieldSize>
struct LegacyUtsname {
  char Sysname[FieldSize];
  char Nodename[FieldSize];
  char Release[FieldSize];
  char Version[FieldSize];
  char Machine[FieldSize];
};

static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(LegacyUtsname<__OLD_UTS_LEN + 1>) == 45);
static_assert(offsetof(LegacyUtsname<__OLD_UTS_LEN + 1>, Nodename) == 9);
static_assert(offsetof(LegacyUtsname<__OLD_UTS_LEN + 1>, Release) == 18);
static_assert(offsetof(LegacyUtsname<__OLD_UTS_LEN + 1>, Version) == 27);
static_assert(offsetof(LegacyUtsname<__OLD_UTS_LEN + 1>, Machine) == 36);
static_assert(sizeof(LegacyUtsname<__NEW_UTS_LEN + 1>) == 325);
static_assert(offsetof(LegacyUtsname<__NEW_UTS_LEN + 1>, Nodename) == 65);
static_assert(offsetof(LegacyUtsname<__NEW_UTS_LEN + 1>, Release) == 130);
static_assert(offsetof(LegacyUtsname<__NEW_UTS_LEN + 1>, Version) == 195);
static_assert(offsetof(LegacyUtsname<__NEW_UTS_LEN + 1>, Machine) == 260);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

template<std::size_t FieldSize, std::size_t CopySize>
LegacyUtsname<FieldSize> BuildGuestUtsname() noexcept {
  LegacyUtsname<FieldSize> Guest {};
  struct utsname Host {};
  const bool HostUnameAvailable = ::uname(&Host) == 0;

  std::strncpy(Guest.Sysname, "Linux", CopySize);
  if (HostUnameAvailable) {
    // Keep FEX's existing hostname source and copy length. Zero-initializing
    // the compat result leaves the field terminated when the source is short.
    std::memcpy(Guest.Nodename, Host.nodename, CopySize);
  } else {
    std::strncpy(Guest.Nodename, "FEXCore", CopySize);
  }

  const auto* Handler = FEX::HLE::_SyscallHandler;
  const std::uint32_t GuestVersion = Handler->GetGuestKernelVersion();
  std::snprintf(Guest.Release, CopySize, "%d.%d.%d", FEX::LinuxVersion::KernelMajor(GuestVersion),
                FEX::LinuxVersion::KernelMinor(GuestVersion), FEX::LinuxVersion::KernelPatch(GuestVersion));

  constexpr char Version[] = "#" GIT_DESCRIBE_STRING " SMP " __DATE__ " " __TIME__;
  std::strncpy(Guest.Version, Version, CopySize);
  std::strncpy(Guest.Machine, "x86_64", CopySize);
  return Guest;
}

template<typename T>
std::uint64_t CopyUtsnameToGuest(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t GuestOutput, const T& GuestUtsname) noexcept {
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  if (GuestOutput == 0 || sizeof(GuestUtsname) - 1 > UINT32_MAX - GuestOutput) {
    return ErrorResult(EFAULT);
  }
  auto* Output = reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOutput));
  return Wasm64CopyToUser(Output, &GuestUtsname, sizeof(GuestUtsname)) == 0 ? 0 : ErrorResult(EFAULT);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestOldoldUname32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t GuestOutput) {
  if (Frame == nullptr || FEX::HLE::_SyscallHandler == nullptr) {
    return ErrorResult(EFAULT);
  }
  const auto Guest = BuildGuestUtsname<__OLD_UTS_LEN + 1, __OLD_UTS_LEN>();
  return CopyUtsnameToGuest(Frame, GuestOutput, Guest);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestOldUname32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t GuestOutput) {
  if (Frame == nullptr || FEX::HLE::_SyscallHandler == nullptr) {
    return ErrorResult(EFAULT);
  }
  const auto Guest = BuildGuestUtsname<__NEW_UTS_LEN + 1, __NEW_UTS_LEN>();
  return CopyUtsnameToGuest(Frame, GuestOutput, Guest);
}
