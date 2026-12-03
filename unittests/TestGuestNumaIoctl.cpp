// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestNuma.h"
#include "FEXWasm/GuestSocketIoctl.h"
#include "FEXWasm/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <linux/sockios.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace FEXCore::CPU {
WasmGuestExecutionScope::WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept
  : PreviousFrame {Frame} {}
WasmGuestExecutionScope::~WasmGuestExecutionScope() noexcept = default;
} // namespace FEXCore::CPU

extern "C" int FEXWasmCopyFromUser(void* Dest, const void* Src, std::size_t Size) {
  if (Src == nullptr && Size != 0) {
    return EFAULT;
  }
  if (Size != 0) {
    std::memcpy(Dest, Src, Size);
  }
  return 0;
}

extern "C" int FEXWasmCopyToUser(void* Dest, const void* Src, std::size_t Size) {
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

  // 1. Socket int-pointer ioctls (FIOSETOWN, FIOGETOWN, SIOCSPGRP, SIOCGPGRP, SIOCATMARK)
  int sv[2] {-1, -1};
  assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

  int pid = static_cast<int>(::getpid());
  assert(FEXWasmGuestSocketIoctl64(&Frame, sv[0], FIOSETOWN, reinterpret_cast<std::uintptr_t>(&pid)) == 0);

  int owner = -1;
  assert(FEXWasmGuestSocketIoctl64(&Frame, sv[0], FIOGETOWN, reinterpret_cast<std::uintptr_t>(&owner)) == 0);
  assert(owner == pid);

  assert(FEXWasmGuestSocketIoctl64(&Frame, sv[0], SIOCSPGRP, reinterpret_cast<std::uintptr_t>(&pid)) == 0);
  int pgrp = -1;
  assert(FEXWasmGuestSocketIoctl64(&Frame, sv[0], SIOCGPGRP, reinterpret_cast<std::uintptr_t>(&pgrp)) == 0);
  assert(pgrp == pid);

  int atmark = -1;
  assert(FEXWasmGuestSocketIoctl64(&Frame, sv[0], SIOCATMARK, reinterpret_cast<std::uintptr_t>(&atmark)) == 0);
  assert(atmark == 0);

  // Faulting FIOSETOWN pointer must return EFAULT rather than crashing
  const auto fault_res = FEXWasmGuestSocketIoctl64(&Frame, sv[0], FIOSETOWN, 0);
  assert(fault_res == static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));

  ::close(sv[0]);
  ::close(sv[1]);

  // 2. Unhandled pointer-bearing ioctl must be rejected with -ENOTTY, including
  // legacy unencoded 0x89xx / 0x54xx ranges, while FIOCLEX (0x5451) forwards.
  constexpr std::uint32_t DummyReadIoctl = _IOR('x', 1, std::uint64_t);
  constexpr std::uint32_t DummyWriteIoctl = _IOW('x', 2, std::uint32_t);
  assert(FEXWasmGuestUnhandledIoctl(&Frame, 0, DummyReadIoctl, 0x1000) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOTTY)));
  assert(FEXWasmGuestUnhandledIoctl(&Frame, 0, DummyWriteIoctl, 0x1000) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOTTY)));
  assert(FEXWasmGuestUnhandledIoctl(&Frame, 0, 0x890B, 0x1000) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOTTY)));

  int pipefd[2] {-1, -1};
  assert(::pipe(pipefd) == 0);
  assert(FEXWasmGuestUnhandledIoctl(&Frame, pipefd[0], FIOCLEX, 0) == 0);
  ::close(pipefd[0]);
  ::close(pipefd[1]);

  // 3. GuestNuma dual-width (32-bit & 64-bit) get_mempolicy / set_mempolicy / move_pages
  std::int32_t mode32 = -1;
  std::uint32_t mask32[2] {0, 0};
  const auto gm32 = FEXWasmGuestGetMempolicy(
    &Frame, reinterpret_cast<std::uintptr_t>(&mode32),
    reinterpret_cast<std::uintptr_t>(mask32), 65, 0, 0, true);
  assert(gm32 == 0 || gm32 == static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOSYS)));

  std::int32_t mode64 = -1;
  std::uint64_t mask64 = 0;
  const auto gm64 = FEXWasmGuestGetMempolicy(
    &Frame, reinterpret_cast<std::uintptr_t>(&mode64),
    reinterpret_cast<std::uintptr_t>(&mask64), 65, 0, 0, false);
  assert(gm64 == 0 || gm64 == static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOSYS)));

  // Over-limit maxnode must return -EINVAL
  assert(FEXWasmGuestSetMempolicy(&Frame, 0, reinterpret_cast<std::uintptr_t>(mask32), 100000, true) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EINVAL)));

  // move_pages with count=0
  const auto mp0 = FEXWasmGuestMovePages(&Frame, 0, 0, 0, 0, 0, 0, true);
  assert(mp0 == 0 || mp0 == static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOSYS)));

  // Fast-fail checks: over-limit maxnode on mbind/get_mempolicy/migrate_pages, move_pages count/null, unknown socket ioctl.
  assert(FEXWasmGuestMbind(&Frame, 0, 0, 0, 0, 100000, 0, false) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EINVAL)));
  assert(FEXWasmGuestGetMempolicy(&Frame, 0, 0, 100000, 0, 0, false) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EINVAL)));
  assert(FEXWasmGuestMigratePages(&Frame, 0, 100000, 0, 0, false) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EINVAL)));
  assert(FEXWasmGuestMovePages(&Frame, 0, (1ULL << 20) + 1, 0, 0, 0, 0, false) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOMEM)));
  assert(FEXWasmGuestMovePages(&Frame, 0, 1, 0, 0, 0, 0, false) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));
  assert(FEXWasmGuestSocketIoctl64(&Frame, -1, 0x12345678u, 0) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOTTY)));

  std::printf("TestGuestNumaIoctl: all pass\n");
  return 0;
}
