// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestFD.h"
#include "Tools/LinuxEmulation/GuestFDKindCache.h"

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "wafex/GuestPollBuffer.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <poll.h>
#include <sys/resource.h>
#include <unistd.h>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm FD helpers require 64-bit guest pointers");
static_assert(sizeof(int) == 4, "Linux x86 pipe descriptors are 32-bit");
static_assert(sizeof(struct pollfd) == 8, "Linux x86 pollfd must be 8 bytes");
static_assert(offsetof(struct pollfd, fd) == 0);
static_assert(offsetof(struct pollfd, events) == 4);
static_assert(offsetof(struct pollfd, revents) == 6);
static_assert(sizeof(((struct pollfd*)nullptr)->events) == 2);
static_assert(sizeof(((struct pollfd*)nullptr)->revents) == 2);

namespace {
using namespace FEXCore;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

bool ValidateGuestRange(Core::CpuStateFrame* Frame, std::uint64_t Address, std::size_t Size, std::uint32_t Protection) noexcept {
  if ((Size != 0 && Address == 0) || Address > UINTPTR_MAX || Size > UINTPTR_MAX - Address) {
    return false;
  }
  return WafexValidateGuestRange(Frame, Address, Size, Protection) == 0;
}

template<typename CreatePipe>
std::uint64_t GuestPipe(Core::CpuStateFrame* Frame, std::uint64_t GuestFds, CreatePipe&& Create) noexcept {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }

  CPU::WasmGuestExecutionScope GuestScope {Frame};
  if (!ValidateGuestRange(Frame, GuestFds, sizeof(int) * 2, CPU::WasmGuestAddressSpace::Write)) {
    return ErrorResult(EFAULT);
  }

  int HostFds[2] {-1, -1};
  errno = 0;
  if (Create(HostFds) == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }

  if (Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestFds)), HostFds, sizeof(HostFds)) != 0) {
    // A successful pipe syscall transfers ownership of both descriptors to
    // the guest. If publishing their numbers fails, revoke that ownership.
    FEX::HLE::WafexInvalidateGuestFDKind(HostFds[0]);
    FEX::HLE::WafexInvalidateGuestFDKind(HostFds[1]);
    (void)::close(HostFds[0]);
    (void)::close(HostFds[1]);
    return ErrorResult(EFAULT);
  }
  FEX::HLE::WafexSetCachedGuestFDKind(HostFds[0], FEX::HLE::GuestFDKind::NonRegular);
  FEX::HLE::WafexSetCachedGuestFDKind(HostFds[1], FEX::HLE::GuestFDKind::NonRegular);
  return 0;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestPoll(Core::CpuStateFrame* Frame, std::uint64_t GuestFds, std::uint32_t Nfds, std::int32_t Timeout) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }

  CPU::WasmGuestExecutionScope GuestScope {Frame};
  if (Nfds == 0) {
    // Linux ignores fds entirely for nfds==0, including a non-null garbage
    // value. Keep the real host behavior for timeout and signal interruption.
    errno = 0;
    const int Result = ::poll(nullptr, 0, Timeout);
    if (Result == -1) {
      const int Error = errno;
      return ErrorResult(Error == 0 ? EIO : Error);
    }
    return static_cast<std::uint64_t>(Result);
  }

  if (Nfds > FEX::HLE::kGuestPollStackFDCount) {
    struct rlimit Limit {};
    errno = 0;
    if (::getrlimit(RLIMIT_NOFILE, &Limit) == -1) {
      const int Error = errno;
      return ErrorResult(Error == 0 ? EIO : Error);
    }
    if (static_cast<std::uint64_t>(Nfds) > static_cast<std::uint64_t>(Limit.rlim_cur)) {
      return ErrorResult(EINVAL);
    }
  }

  if (static_cast<std::size_t>(Nfds) > std::numeric_limits<std::size_t>::max() / sizeof(struct pollfd)) {
    return ErrorResult(EINVAL);
  }
  const std::size_t DescriptorBytes = static_cast<std::size_t>(Nfds) * sizeof(struct pollfd);
  if (!ValidateGuestRange(Frame, GuestFds, DescriptorBytes, CPU::WasmGuestAddressSpace::Write)) {
    return ErrorResult(EFAULT);
  }
  std::array<struct pollfd, FEX::HLE::kGuestPollStackFDCount> StackDescriptors;
  FEX::HLE::GuestPollHeapAlloc HeapDescriptors {nullptr, &std::free};
  struct pollfd* Descriptors =
    FEX::HLE::SelectGuestPollBuffer(Nfds, StackDescriptors.data(), StackDescriptors.size(), HeapDescriptors);
  if (!Descriptors) {
    return ErrorResult(ENOMEM);
  }
  if (Wasm64CopyFromUser(Descriptors, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestFds)), DescriptorBytes) != 0) {
    return ErrorResult(EFAULT);
  }

  // poll may block. Never hold the guest-memory guard across this host call.
  errno = 0;
  const int Result = ::poll(Descriptors, static_cast<nfds_t>(Nfds), Timeout);
  const int RawError = Result == -1 ? errno : 0;
  const int PollError = Result == -1 ? (RawError == 0 ? EIO : RawError) : 0;

  // Linux copies revents when poll succeeds or is interrupted by a signal.
  // Write only that field so guest fd/events values remain intact.
  if (Result >= 0 || PollError == EINTR) {
    for (std::uint32_t Index = 0; Index < Nfds; ++Index) {
      const std::size_t Offset = static_cast<std::size_t>(Index) * sizeof(struct pollfd) + offsetof(struct pollfd, revents);
      const std::uint64_t GuestRevents = GuestFds + Offset;
      const auto* Revents = reinterpret_cast<const std::byte*>(Descriptors + Index) + offsetof(struct pollfd, revents);
      if (Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestRevents)), Revents, sizeof(Descriptors->revents)) != 0) {
        return ErrorResult(EFAULT);
      }
    }
  }

  return Result == -1 ? ErrorResult(PollError) : static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestPipe(Core::CpuStateFrame* Frame, std::uint64_t GuestFds) {
  return GuestPipe(Frame, GuestFds, [](int FDs[2]) { return ::pipe(FDs); });
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestPipe2(Core::CpuStateFrame* Frame, std::uint64_t GuestFds, std::int32_t Flags) {
  return GuestPipe(Frame, GuestFds, [Flags](int FDs[2]) { return ::pipe2(FDs, Flags); });
}
