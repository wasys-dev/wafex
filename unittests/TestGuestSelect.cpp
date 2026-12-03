// SPDX-License-Identifier: MIT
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

  (void)::close(PipeFds[0]);
  (void)::close(PipeFds[1]);
  return 0;
}
