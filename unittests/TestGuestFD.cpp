// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestFD.h"
#include "FEXWasm/GuestPollBuffer.h"
#include "FEXWasm/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

namespace FEXCore::CPU {
WasmGuestExecutionScope::WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept
  : PreviousFrame {Frame} {}
WasmGuestExecutionScope::~WasmGuestExecutionScope() noexcept = default;
} // namespace FEXCore::CPU

extern "C" FEX_DEFAULT_VISIBILITY int FEXWasmValidateGuestRange(
  FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size, uint32_t /*RequiredProtection*/) {
  return (Frame != nullptr && (Size == 0 || Address != 0)) ? 0 : -EFAULT;
}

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

  // 1. Null frame / nfds==0 / null GuestFds fast paths.
  assert(FEXWasmGuestPoll(nullptr, 0, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(FEXWasmGuestPoll(&Frame, 0xdeadbeefULL, 0, 0) == 0);
  assert(FEXWasmGuestPoll(&Frame, 0, 1, 0) == static_cast<std::uint64_t>(-EFAULT));

  // 2. Pipe2 + stack-buffer poll path (nfds <= kGuestPollStackFDCount).
  int PipeFds[2] {-1, -1};
  assert(FEXWasmGuestPipe2(&Frame, reinterpret_cast<std::uintptr_t>(PipeFds), O_CLOEXEC | O_NONBLOCK) == 0);
  assert(PipeFds[0] >= 0 && PipeFds[1] >= 0);

  const char Byte = 'x';
  assert(::write(PipeFds[1], &Byte, 1) == 1);

  std::array<struct pollfd, 2> SmallFds {{
    {.fd = PipeFds[0], .events = POLLIN, .revents = 0},
    {.fd = PipeFds[1], .events = POLLOUT, .revents = 0},
  }};
  assert(FEXWasmGuestPoll(&Frame, reinterpret_cast<std::uintptr_t>(SmallFds.data()), SmallFds.size(), 0) == 2);
  assert((SmallFds[0].revents & POLLIN) != 0);
  assert((SmallFds[1].revents & POLLOUT) != 0);

  // 3. Heap-buffer poll path (nfds > kGuestPollStackFDCount).
  constexpr std::size_t LargeCount = FEX::HLE::kGuestPollStackFDCount + 2;
  std::array<struct pollfd, LargeCount> LargeFds {};
  for (std::size_t Index = 0; Index < LargeCount; ++Index) {
    LargeFds[Index].fd = -1;
    LargeFds[Index].events = POLLIN;
    LargeFds[Index].revents = 0x7fff;
  }
  LargeFds[LargeCount - 1].fd = PipeFds[0];
  LargeFds[LargeCount - 1].events = POLLIN;
  assert(FEXWasmGuestPoll(&Frame, reinterpret_cast<std::uintptr_t>(LargeFds.data()), LargeFds.size(), 0) == 1);
  assert(LargeFds[0].revents == 0);
  assert((LargeFds[LargeCount - 1].revents & POLLIN) != 0);

  // 4. Exact stack-boundary poll path (nfds == kGuestPollStackFDCount).
  std::array<struct pollfd, FEX::HLE::kGuestPollStackFDCount> BoundaryFds {};
  for (auto& Entry : BoundaryFds) {
    Entry.fd = -1;
    Entry.events = POLLIN;
    Entry.revents = 0x7fff;
  }
  BoundaryFds.back().fd = PipeFds[1];
  BoundaryFds.back().events = POLLOUT;
  assert(FEXWasmGuestPoll(&Frame, reinterpret_cast<std::uintptr_t>(BoundaryFds.data()), BoundaryFds.size(), 0) == 1);
  assert(BoundaryFds.front().revents == 0);
  assert((BoundaryFds.back().revents & POLLOUT) != 0);

  (void)::close(PipeFds[0]);
  (void)::close(PipeFds[1]);
  return 0;
}
