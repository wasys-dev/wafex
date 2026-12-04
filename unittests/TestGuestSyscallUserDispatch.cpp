// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestSyscallUserDispatch.h"
#include "FEXWasm/UserMemory.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

#define CHECK(cond)                                                                  \
  do {                                                                               \
    if (!(cond)) {                                                                   \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      std::abort();                                                                  \
    }                                                                                \
  } while (0)

namespace {
uint64_t g_fault_addr = 0;
} // namespace

extern "C" int FEXWasmCopyFromUser(void* Dest, const void* Src, std::size_t Size) {
  const auto Addr = static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(Src));
  if (!Src || (g_fault_addr != 0 && Addr == g_fault_addr)) {
    return -EFAULT;
  }
  std::memcpy(Dest, Src, Size);
  return 0;
}

int main() {
  auto* FrameA = reinterpret_cast<FEXCore::Core::CpuStateFrame*>(uintptr_t{0x1001});
  auto* FrameB = reinterpret_cast<FEXCore::Core::CpuStateFrame*>(uintptr_t{0x2002});

  // Disabled by default.
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x400000ULL) == 0);

  // Invalid mode or overflow rejected with -EINVAL.
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 2, 0, 0, 0) == static_cast<uint64_t>(-EINVAL));
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 1, std::numeric_limits<uint64_t>::max() - 8, 16, 0) ==
        static_cast<uint64_t>(-EINVAL));
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 0, 0x1000, 0, 0) == static_cast<uint64_t>(-EINVAL));
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 0, 0, 0x1000, 0) == static_cast<uint64_t>(-EINVAL));
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 0, 0, 0, 0x1000) == static_cast<uint64_t>(-EINVAL));

  // Unreadable selector fails validation.
  uint8_t selector = 1;
  g_fault_addr = static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(&selector));
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 1, 0x700000ULL, 0x1000ULL, g_fault_addr) ==
        static_cast<uint64_t>(-EINVAL));
  g_fault_addr = 0;

  // Enable SUD with allowed dispatcher range [0x700000, 0x701000) and selector.
  const uint64_t SelAddr = static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(&selector));
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 1, 0x700000ULL, 0x1000ULL, SelAddr) == 0);

  // Inside allowed range -> always allowed regardless of selector.
  selector = 1;
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x700000ULL) == 0);
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x700FFFULL) == 0);

  // Outside allowed range -> follows selector (1 = block/SIGSYS, 0 = allow, 2 = block/SIGSYS).
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x701000ULL) == 1);
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x400000ULL) == 1);
  selector = 0;
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x400000ULL) == 0);
  selector = 2;
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x400000ULL) == 1);

  // Per-thread isolation: FrameB is unaffected by FrameA.
  CHECK(FEXWasmTrySyscallUserDispatch(FrameB, 0x400000ULL) == 0);

  // Clear / PR_SYS_DISPATCH_OFF disables SUD.
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 0, 0, 0, 0) == 0);
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x400000ULL) == 0);

  // Clear on thread exit/exec.
  selector = 1;
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 1, 0, 0, SelAddr) == 0);
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x400000ULL) == 1);
  FEXWasmClearSyscallUserDispatchForThread(FrameA);
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x400000ULL) == 0);

  // SelectorGuestAddr == 0 with PR_SYS_DISPATCH_ON always dispatches outside allowed range.
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 1, 0x700000ULL, 0x1000ULL, 0) == 0);
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x700500ULL) == 0);
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x400000ULL) == 1);
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 0, 0, 0, 0) == 0);
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x400000ULL) == 0);

  // Exact UINT64_MAX boundary: Offset + Length == UINT64_MAX is valid; +1 overflows.
  const uint64_t MaxOffset = std::numeric_limits<uint64_t>::max() - 16ULL;
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 1, MaxOffset, 17ULL, 0) == static_cast<uint64_t>(-EINVAL));
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 1, MaxOffset, 16ULL, 0) == 0);
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, std::numeric_limits<uint64_t>::max() - 1ULL) == 0);
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, std::numeric_limits<uint64_t>::max()) == 1);
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 0, 0, 0, 0) == 0);

  // Length == 0 with non-zero Offset has an empty allowed range and still checks selector.
  selector = 1;
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 1, 0x700000ULL, 0, SelAddr) == 0);
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x700000ULL) == 1);
  // Selector fault at dispatch time safely triggers user dispatch (returns 1).
  g_fault_addr = SelAddr;
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x400000ULL) == 1);
  g_fault_addr = 0;
  FEXWasmClearSyscallUserDispatchForThread(FrameA);

  // Null Frame uses TLS fallback isolated from FrameA.
  CHECK(FEXWasmTrySyscallUserDispatch(nullptr, 0x400000ULL) == 0);
  CHECK(FEXWasmSetSyscallUserDispatch64(nullptr, 1, 0x800000ULL, 0x1000ULL, 0) == 0);
  CHECK(FEXWasmTrySyscallUserDispatch(nullptr, 0x800500ULL) == 0);
  CHECK(FEXWasmTrySyscallUserDispatch(nullptr, 0x400000ULL) == 1);
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x400000ULL) == 0);
  FEXWasmClearSyscallUserDispatchForThread(nullptr);
  CHECK(FEXWasmTrySyscallUserDispatch(nullptr, 0x400000ULL) == 0);

  // WoW64 Compat32 scenario: 64-bit dispatcher range (> 4 GiB) allows 64-bit dispatcher PC
  // while dispatching 32-bit guest PCs (< 4 GiB) according to selector.
  selector = 1;
  constexpr uint64_t Wow64DispatcherBase = 0x7F00'0000'0000ULL;
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 1, Wow64DispatcherBase, 0x10000ULL, SelAddr) == 0);
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, Wow64DispatcherBase + 0x1234ULL) == 0);
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x0040'1000ULL) == 1);
  selector = 0;
  CHECK(FEXWasmTrySyscallUserDispatch(FrameA, 0x0040'1000ULL) == 0);
  FEXWasmClearSyscallUserDispatchForThread(FrameA);

  // Faulting selector at UINTPTR_MAX is rejected with -EINVAL.
  g_fault_addr = std::numeric_limits<std::uintptr_t>::max();
  CHECK(FEXWasmSetSyscallUserDispatch64(FrameA, 1, 0x700000ULL, 0x1000ULL, g_fault_addr) ==
        static_cast<uint64_t>(-EINVAL));
  g_fault_addr = 0;

  return 0;
}
