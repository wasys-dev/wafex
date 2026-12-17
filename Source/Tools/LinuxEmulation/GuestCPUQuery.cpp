// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestCPUQuery.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <cerrno>
#include <cstdint>
#include <limits>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

bool CopyToGuest(std::uint64_t Address, const std::uint32_t* Value) noexcept {
  constexpr std::uint64_t MaxAddress = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
  if (Address == 0 || Address > MaxAddress || sizeof(*Value) > MaxAddress - Address) {
    return false;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), Value, sizeof(*Value)) == 0;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetcpu64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t CpuOut, std::uint64_t NodeOut, std::uint64_t Cache) {
  // Linux retains the third argument for ABI compatibility, but currently ignores it.
  // In particular, it is not a guest pointer that needs to be translated.
  (void)Cache;

  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  std::uint32_t CPU {};
  std::uint32_t Node {};
  const auto HostCPU = CpuOut == 0 ? 0L : static_cast<long>(reinterpret_cast<std::uintptr_t>(&CPU));
  const auto HostNode = NodeOut == 0 ? 0L : static_cast<long>(reinterpret_cast<std::uintptr_t>(&Node));

  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_getcpu, HostCPU, HostNode);
  if (Result < 0) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }

  // Preserve Linux's observable copy order, including partial output if the second
  // pointer faults and the case where both guest pointers alias.
  if (CpuOut != 0 && !CopyToGuest(CpuOut, &CPU)) {
    return ErrorResult(EFAULT);
  }
  if (NodeOut != 0 && !CopyToGuest(NodeOut, &Node)) {
    return ErrorResult(EFAULT);
  }
  return 0;
}
