// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestKcmp.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <linux/kcmp.h>
#include <sys/epoll.h>
#include <unistd.h>

namespace FEXCore::CPU {
WasmGuestExecutionScope::WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept
  : PreviousFrame {Frame} {}
WasmGuestExecutionScope::~WasmGuestExecutionScope() noexcept = default;
} // namespace FEXCore::CPU

extern "C" int Wasm64CopyFromUser(void* Dest, const void* Src, std::size_t Size) {
  if (Src == nullptr && Size != 0) {
    return EFAULT;
  }
  if (Size != 0) {
    std::memcpy(Dest, Src, Size);
  }
  return 0;
}

extern "C" int Wasm64CopyToUser(void* Dest, const void* Src, std::size_t Size) {
  if (Dest == nullptr && Size != 0) {
    return EFAULT;
  }
  if (Size != 0) {
    std::memcpy(Dest, Src, Size);
  }
  return 0;
}

int main() {
  FEXCore::Core::CpuStateFrame Frame {};
  const std::int32_t SelfPid = static_cast<std::int32_t>(::getpid());

  // 1. Fast-fail checks: null Frame, invalid Type, null/wraparound KCMP_EPOLL_TFD slot.
  assert(WafexGuestKcmp64(nullptr, SelfPid, SelfPid, KCMP_FILE, 0, 0) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));
  assert(WafexGuestKcmp64(&Frame, SelfPid, SelfPid, -1, 0, 0) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EINVAL)));
  assert(WafexGuestKcmp64(&Frame, SelfPid, SelfPid, KCMP_EPOLL_TFD + 1, 0, 0) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EINVAL)));
  const auto FaultRes = WafexGuestKcmp64(&Frame, SelfPid, SelfPid, KCMP_EPOLL_TFD, 0, 0);
  assert(FaultRes == static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));
  assert(WafexGuestKcmp64(&Frame, SelfPid, SelfPid, KCMP_EPOLL_TFD, 0, std::numeric_limits<std::uintptr_t>::max()) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));
  assert(WafexGuestKcmp64(&Frame, SelfPid, SelfPid, std::numeric_limits<std::int32_t>::min(), 0, 0) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EINVAL)));
  // Off-by-one wraparound boundary: 12-byte slot starting at UINTPTR_MAX - 10 overflows uintptr_t.
  assert(WafexGuestKcmp64(&Frame, SelfPid, SelfPid, KCMP_EPOLL_TFD, 0,
                            std::numeric_limits<std::uintptr_t>::max() - sizeof(struct kcmp_epoll_slot) + 2) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));

  // 2. KCMP_FILE and KCMP_EPOLL_TFD on live FDs (skip gracefully if kernel returns -ENOSYS).
  int PipeFD[2] {-1, -1};
  assert(::pipe(PipeFD) == 0);
  const int DupFD = ::dup(PipeFD[0]);
  assert(DupFD >= 0);

  const auto FileSame = WafexGuestKcmp64(&Frame, SelfPid, SelfPid, KCMP_FILE,
                                           static_cast<std::uint64_t>(PipeFD[0]),
                                           static_cast<std::uint64_t>(DupFD));
  if (FileSame != static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOSYS))) {
    assert(FileSame == 0);

    const auto FileDiff = WafexGuestKcmp64(&Frame, SelfPid, SelfPid, KCMP_FILE,
                                             static_cast<std::uint64_t>(PipeFD[0]),
                                             static_cast<std::uint64_t>(PipeFD[1]));
    assert(FileDiff == 1 || FileDiff == 2);

    const int EpollFD = ::epoll_create1(EPOLL_CLOEXEC);
    assert(EpollFD >= 0);
    struct epoll_event Ev {};
    Ev.events = EPOLLIN;
    Ev.data.fd = PipeFD[0];
    assert(::epoll_ctl(EpollFD, EPOLL_CTL_ADD, PipeFD[0], &Ev) == 0);

    struct kcmp_epoll_slot Slot {};
    Slot.efd = static_cast<std::uint32_t>(EpollFD);
    Slot.tfd = static_cast<std::uint32_t>(PipeFD[0]);
    Slot.toff = 0;

    const auto EpollMatch = WafexGuestKcmp64(&Frame, SelfPid, SelfPid, KCMP_EPOLL_TFD,
                                               static_cast<std::uint64_t>(DupFD),
                                               reinterpret_cast<std::uintptr_t>(&Slot));
    if (EpollMatch != static_cast<std::uint64_t>(-static_cast<std::int64_t>(EPERM))) {
      assert(EpollMatch == 0);
    }

    ::close(EpollFD);
  }

  ::close(DupFD);
  ::close(PipeFD[0]);
  ::close(PipeFD[1]);

  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    std::ifstream In(RepoRoot / "Source/Tools/LinuxEmulation/GuestFutex.cpp");
    assert(In.is_open());
    const std::string FutexSrc((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    assert(FutexSrc.find("if (Timeout.Seconds == 0 && Timeout.Nanoseconds == 0) {\n    return 0;\n  }") != std::string::npos);
    assert(FutexSrc.find("GuestTimeout == 0 || GuestTimeout > UINTPTR_MAX || Size > UINTPTR_MAX - GuestTimeout") !=
           std::string::npos);

    std::ifstream KcmpIn(RepoRoot / "Source/Tools/LinuxEmulation/GuestKcmp.cpp");
    assert(KcmpIn.is_open());
    const std::string KcmpSrc((std::istreambuf_iterator<char>(KcmpIn)), std::istreambuf_iterator<char>());
    assert(KcmpSrc.find("errno = 0;\n  const long Result = Wafex::HostSyscall(") != std::string::npos);
    assert(KcmpSrc.find("Error == 0 ? EIO : Error") != std::string::npos);
  }

  return 0;
}
