// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestKcmp.h"
#include "Tools/LinuxEmulation/SyscallSoundnessValidation.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sys/syscall.h>

namespace {
constexpr std::int32_t KcmpEpollTfd = 7;

struct X86KcmpEpollSlot {
  std::uint32_t Efd;
  std::uint32_t Tfd;
  std::uint32_t Toff;
};

static_assert(sizeof(X86KcmpEpollSlot) == 12);
static_assert(offsetof(X86KcmpEpollSlot, Efd) == 0);
static_assert(offsetof(X86KcmpEpollSlot, Tfd) == 4);
static_assert(offsetof(X86KcmpEpollSlot, Toff) == 8);

#if !defined(SYS_kcmp)
#error "Wasm64 kcmp adapter requires SYS_kcmp"
#endif

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

bool CopyFromGuest(void* HostBuffer, std::uint64_t GuestAddress, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress > std::numeric_limits<std::uintptr_t>::max() ||
      Size - 1 > std::numeric_limits<std::uintptr_t>::max() - static_cast<std::uintptr_t>(GuestAddress)) {
    return false;
  }
  return Wasm64CopyFromUser(HostBuffer, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), Size) == 0;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestKcmp64(
  FEXCore::Core::CpuStateFrame* Frame,
  std::int32_t Pid1,
  std::int32_t Pid2,
  std::int32_t Type,
  std::uint64_t Idx1,
  std::uint64_t Idx2) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (Type < 0 || Type > KcmpEpollTfd) {
    return ErrorResult(EINVAL);
  }
  if (Type == KcmpEpollTfd &&
      (Idx2 == 0 || Idx2 > std::numeric_limits<std::uintptr_t>::max() ||
       sizeof(X86KcmpEpollSlot) - 1 > std::numeric_limits<std::uintptr_t>::max() - static_cast<std::uintptr_t>(Idx2))) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope(Frame);

  X86KcmpEpollSlot Slot {};
  long KernelIdx2 = static_cast<long>(Idx2);
  if (Type == KcmpEpollTfd) {
    if (!CopyFromGuest(&Slot, Idx2, sizeof(Slot))) {
      return ErrorResult(EFAULT);
    }
    KernelIdx2 = static_cast<long>(reinterpret_cast<std::uintptr_t>(&Slot));
  }

  errno = 0;
  const long Result = Wafex::HostSyscall(
    SYS_kcmp,
    static_cast<long>(Pid1),
    static_cast<long>(Pid2),
    static_cast<long>(Type),
    static_cast<long>(Idx1),
    KernelIdx2);
  if (Result < 0) {
    return ErrorResult(FEX::HLE::NormalizeHostErrno(errno));
  }
  return static_cast<std::uint64_t>(Result);
}
