// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "Tools/LinuxEmulation/GuestForkSyscall.h"

#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>

static_assert(sizeof(long) == sizeof(std::int64_t), "Wasm64 raw syscall ABI requires 64-bit machine words");
static_assert(sizeof(std::uintptr_t) == sizeof(long), "Wasm64 pointers must fit syscall machine words");

extern "C" long WafexRawLinuxSyscallV2(long Number, long Arg0, long Arg1, long Arg2, long Arg3, long Arg4, long Arg5)
  __attribute__((import_module("linux"), import_name("syscall_flags")));

extern "C" FEX_DEFAULT_VISIBILITY std::int32_t WafexCloneFork(std::uint64_t Flags) {
  // The syscall_flags import uses Linux's flags-first clone ABI. Keep all six
  // syscall argument words explicit so the import never sees the callback ABI's
  // callback/argument layout.
  const long Result = WafexRawLinuxSyscallV2(static_cast<long>(SYS_clone), static_cast<long>(Flags), 0L, 0L, 0L, 0L, 0L);

  // Linux raw syscall errors occupy [-4095, -1]. A different negative value
  // is outside the syscall ABI and must not be negated as signed overflow.
  if (Result < 0) {
    if (Result < -4095L) {
      errno = EIO;
      return -1;
    }
    errno = static_cast<int>(-Result);
    return -1;
  }

  // Linux PIDs fit pid_t/int. Preserve libc syscall's int result rather than
  // silently truncating an out-of-contract positive value.
  if (Result > INT_MAX) {
    errno = EOVERFLOW;
    return -1;
  }
  return static_cast<std::int32_t>(Result);
}

namespace FEX::HLE {

namespace {
constexpr std::size_t WasmForkStackSize = 1024 * 1024;
} // namespace

int PrepareWasmForkStack(WasmForkStack& Stack) noexcept {
  const int SavedErrno = errno;
  if (Stack.Base) {
    errno = EINVAL;
    return -1;
  }
  void* const Base = ::mmap(nullptr, WasmForkStackSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Base == MAP_FAILED) {
    return -1;
  }
  if (!Base) {
    ::munmap(Base, WasmForkStackSize);
    errno = ENOMEM;
    return -1;
  }
  Stack.Base = Base;
  errno = SavedErrno;
  return 0;
}

int CloneWasmFork(const WasmForkStack& Stack, int (*Entry)(void*), void* Arg, bool SuspendParent, int* PIDFD) noexcept {
  if (!Stack.Base || !Entry) {
    errno = EINVAL;
    return -1;
  }
  auto* const StackTop = static_cast<char*>(Stack.Base) + WasmForkStackSize;
  const int Flags = SIGCHLD | (SuspendParent ? CLONE_VFORK : 0);
  errno = 0;
  if (PIDFD) {
    static_assert(sizeof(pid_t) == sizeof(int));
    return ::clone(Entry, StackTop, Flags | CLONE_PIDFD, Arg, static_cast<pid_t*>(PIDFD),
                   static_cast<void*>(nullptr), static_cast<pid_t*>(nullptr));
  }
  return ::clone(Entry, StackTop, Flags, Arg);
}

int CloneWasmSharedVFork(const WasmForkStack& Stack, int (*Entry)(void*), void* Arg) noexcept {
  if (!Stack.Base || !Entry) {
    errno = EINVAL;
    return -1;
  }
  auto* const StackTop = static_cast<char*>(Stack.Base) + WasmForkStackSize;
  errno = 0;
  return ::clone(Entry, StackTop, SIGCHLD | CLONE_VM | CLONE_VFORK, Arg);
}

void ReleaseWasmForkStack(WasmForkStack& Stack) noexcept {
  if (!Stack.Base) {
    return;
  }
  const int SavedErrno = errno;
  ::munmap(Stack.Base, WasmForkStackSize);
  Stack.Base = nullptr;
  errno = SavedErrno;
}

} // namespace FEX::HLE
