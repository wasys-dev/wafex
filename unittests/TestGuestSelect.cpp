// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestEpollInternal.h"
#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestSelect.h"
#include "FEXWasm/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <sys/time.h>
#include <unistd.h>

namespace FEXCore::CPU {
WasmGuestExecutionScope::WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept
  : PreviousFrame {Frame} {}
WasmGuestExecutionScope::~WasmGuestExecutionScope() noexcept = default;
} // namespace FEXCore::CPU

extern "C" FEX_DEFAULT_VISIBILITY int FEXWasmCopyFromUser(void* Dest, const void* Src, std::size_t Size) {
  if (Size == 0) {
    return 0;
  }
  if (!Dest || !Src) {
    return EFAULT;
  }
  std::memcpy(Dest, Src, Size);
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY int FEXWasmCopyToUser(void* Dest, const void* Src, std::size_t Size) {
  if (Size == 0) {
    return 0;
  }
  if (!Dest || !Src) {
    return EFAULT;
  }
  std::memcpy(Dest, Src, Size);
  return 0;
}

int main() {
  FEXCore::Core::CpuStateFrame Frame {};

  int PipeFds[2] {-1, -1};
  assert(::pipe2(PipeFds, O_CLOEXEC | O_NONBLOCK) == 0);
  const char Byte = 's';
  assert(::write(PipeFds[1], &Byte, 1) == 1);

  // 1. Stack-buffer 64-bit select() path (nfds <= 1024).
  std::array<std::uint64_t, 16> ReadSet64 {};
  ReadSet64[static_cast<std::size_t>(PipeFds[0]) / 64] |= (1ULL << (PipeFds[0] % 64));
  struct timeval ZeroTimeout {0, 0};
  const std::uint64_t Res64 = FEXWasmGuestSelect(
    &Frame, PipeFds[0] + 1, reinterpret_cast<std::uintptr_t>(ReadSet64.data()), 0, 0,
    reinterpret_cast<std::uintptr_t>(&ZeroTimeout));
  assert(Res64 == 1);
  assert((ReadSet64[static_cast<std::size_t>(PipeFds[0]) / 64] & (1ULL << (PipeFds[0] % 64))) != 0);

  // 2. Stack-buffer 32-bit select() path (nfds <= 1024).
  std::array<std::uint32_t, 32> ReadSet32 {};
  ReadSet32[static_cast<std::size_t>(PipeFds[0]) / 32] |= (1U << (PipeFds[0] % 32));
  struct {
    std::int32_t Seconds;
    std::int32_t Microseconds;
  } ZeroTimeout32 {0, 0};
  const std::uint64_t Res32 = FEXWasmGuestSelect32(
    &Frame, PipeFds[0] + 1, reinterpret_cast<std::uintptr_t>(ReadSet32.data()), 0, 0,
    reinterpret_cast<std::uintptr_t>(&ZeroTimeout32));
  assert(Res32 == 1);
  assert((ReadSet32[static_cast<std::size_t>(PipeFds[0]) / 32] & (1U << (PipeFds[0] % 32))) != 0);

  // 3. Edge cases: null frame, negative nfds, zero nfds.
  assert(FEXWasmGuestSelect(nullptr, 0, 0, 0, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(FEXWasmGuestSelect(&Frame, -1, 0, 0, 0, 0) == static_cast<std::uint64_t>(-EINVAL));
  assert(FEXWasmGuestSelect(&Frame, 0, 0, 0, 0, reinterpret_cast<std::uintptr_t>(&ZeroTimeout)) == 0);
  assert(FEXWasmGuestSelect32(&Frame, -1, 0, 0, 0, 0) == static_cast<std::uint64_t>(-EINVAL));
  assert(FEXWasmGuestSelect32(&Frame, 0, 0, 0, 0, reinterpret_cast<std::uintptr_t>(&ZeroTimeout32)) == 0);

  // 4. Heap-fallback 64-bit and 32-bit select() paths (nfds > 1024).
  constexpr int LargeNfds = 1025;
  std::array<std::uint64_t, 17> LargeReadSet64 {};
  LargeReadSet64[static_cast<std::size_t>(PipeFds[0]) / 64] |= (1ULL << (PipeFds[0] % 64));
  const std::uint64_t LargeRes64 = FEXWasmGuestSelect(
    &Frame, LargeNfds, reinterpret_cast<std::uintptr_t>(LargeReadSet64.data()), 0, 0,
    reinterpret_cast<std::uintptr_t>(&ZeroTimeout));
  assert(LargeRes64 == 1);
  assert((LargeReadSet64[static_cast<std::size_t>(PipeFds[0]) / 64] & (1ULL << (PipeFds[0] % 64))) != 0);

  std::array<std::uint32_t, 33> LargeReadSet32 {};
  LargeReadSet32[static_cast<std::size_t>(PipeFds[0]) / 32] |= (1U << (PipeFds[0] % 32));
  const std::uint64_t LargeRes32 = FEXWasmGuestSelect32(
    &Frame, LargeNfds, reinterpret_cast<std::uintptr_t>(LargeReadSet32.data()), 0, 0,
    reinterpret_cast<std::uintptr_t>(&ZeroTimeout32));
  assert(LargeRes32 == 1);
  assert((LargeReadSet32[static_cast<std::size_t>(PipeFds[0]) / 32] & (1U << (PipeFds[0] % 32))) != 0);

  // 5. GuestEpoll stack fast-path (<= 64 epoll_events) and RAII heap fallback (> 64).
  {
    std::array<struct epoll_event, FEX::HLE::EpollInternal::kGuestEpollStackEventCount> StackEvents {};
    FEX::HLE::EpollInternal::GuestEpollHeapAlloc HeapEvents {nullptr, &std::free};
    assert(FEX::HLE::EpollInternal::kGuestEpollStackEventCount == 64);
    assert(FEX::HLE::EpollInternal::SelectGuestEpollBuffer(0, StackEvents.data(), StackEvents.size(), HeapEvents) == StackEvents.data());
    assert(FEX::HLE::EpollInternal::SelectGuestEpollBuffer(1, StackEvents.data(), StackEvents.size(), HeapEvents) == StackEvents.data());
    assert(FEX::HLE::EpollInternal::SelectGuestEpollBuffer(64, StackEvents.data(), StackEvents.size(), HeapEvents) == StackEvents.data());
    assert(HeapEvents == nullptr);

    auto* LargeEvents = FEX::HLE::EpollInternal::SelectGuestEpollBuffer(65, StackEvents.data(), StackEvents.size(), HeapEvents);
    assert(LargeEvents != nullptr && LargeEvents != StackEvents.data() && HeapEvents.get() == LargeEvents);

    const std::size_t OverflowCount = std::numeric_limits<std::size_t>::max() / sizeof(struct epoll_event) + 1;
    assert(FEX::HLE::EpollInternal::SelectGuestEpollBuffer(OverflowCount, StackEvents.data(), StackEvents.size(), HeapEvents) == nullptr);

    const FEX::HLE::EpollInternal::LinuxX64EpollEvent GuestIn {EPOLLIN | EPOLLOUT, 0x123456789abcdef0ULL};
    const struct epoll_event Host = FEX::HLE::EpollInternal::ToHostEvent(GuestIn);
    const FEX::HLE::EpollInternal::LinuxX64EpollEvent GuestOut = FEX::HLE::EpollInternal::ToGuestEvent(Host);
    assert(GuestOut.Events == GuestIn.Events && GuestOut.Data == GuestIn.Data);
  }

  // 6. Timeout bounds/overflow, normalized usec, and 32-bit select args validation.
  {
    struct timeval NegSec {-1, 0};
    struct timeval NegUsec {0, -1};
    struct timeval OverflowTv {std::numeric_limits<time_t>::max(), 1'000'000};
    assert(FEXWasmGuestSelect(&Frame, 0, 0, 0, 0, reinterpret_cast<std::uintptr_t>(&NegSec)) ==
           static_cast<std::uint64_t>(-EINVAL));
    assert(FEXWasmGuestSelect(&Frame, 0, 0, 0, 0, reinterpret_cast<std::uintptr_t>(&NegUsec)) ==
           static_cast<std::uint64_t>(-EINVAL));
    assert(FEXWasmGuestSelect(&Frame, 0, 0, 0, 0, reinterpret_cast<std::uintptr_t>(&OverflowTv)) ==
           static_cast<std::uint64_t>(-EINVAL));

    struct timeval NormTv {0, 1'000'000};
    ReadSet64.fill(0);
    ReadSet64[static_cast<std::size_t>(PipeFds[0]) / 64] |= (1ULL << (PipeFds[0] % 64));
    assert(FEXWasmGuestSelect(&Frame, PipeFds[0] + 1, reinterpret_cast<std::uintptr_t>(ReadSet64.data()), 0, 0,
                              reinterpret_cast<std::uintptr_t>(&NormTv)) == 1);

    struct {
      std::int32_t Seconds;
      std::int32_t Microseconds;
    } NegSec32 {-1, 0}, NegUsec32 {0, -1};
    assert(FEXWasmGuestSelect32(nullptr, 0, 0, 0, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
    assert(FEXWasmGuestSelect32(&Frame, 0, 0, 0, 0, reinterpret_cast<std::uintptr_t>(&NegSec32)) ==
           static_cast<std::uint64_t>(-EINVAL));
    assert(FEXWasmGuestSelect32(&Frame, 0, 0, 0, 0, reinterpret_cast<std::uintptr_t>(&NegUsec32)) ==
           static_cast<std::uint64_t>(-EINVAL));

    assert(FEXWasmGuestSelectArgs32(nullptr, 0) == static_cast<std::uint64_t>(-EFAULT));
    assert(FEXWasmGuestSelectArgs32(&Frame, 0) == static_cast<std::uint64_t>(-EFAULT));
    assert(FEXWasmGuestSelectArgs32(&Frame, UINTPTR_MAX - 3) == static_cast<std::uint64_t>(-EFAULT));

    // 7. UINTPTR_MAX wraparound on guest fd_set and timeval pointers fails fast with -EFAULT.
    assert(FEXWasmGuestSelect(&Frame, 0, 0, 0, 0, UINTPTR_MAX - 3) == static_cast<std::uint64_t>(-EFAULT));
    assert(FEXWasmGuestSelect(&Frame, 1, UINTPTR_MAX - 3, 0, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
    assert(FEXWasmGuestSelect(&Frame, 1, 0, UINTPTR_MAX - 3, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
    assert(FEXWasmGuestSelect(&Frame, 1, 0, 0, UINTPTR_MAX - 3, 0) == static_cast<std::uint64_t>(-EFAULT));
    assert(FEXWasmGuestSelect32(&Frame, 0, 0, 0, 0, UINTPTR_MAX - 3) == static_cast<std::uint64_t>(-EFAULT));
    assert(FEXWasmGuestSelect32(&Frame, 1, UINTPTR_MAX - 3, 0, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
  }

  (void)::close(PipeFds[0]);
  (void)::close(PipeFds[1]);
  return 0;
}
