// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/HostSyscall.h"

#include <array>
#include <cassert>
#include <cstdarg>
#include <sys/syscall.h>

namespace {
constexpr long CaptureWords = -1;
std::array<long, 6> Arguments {};
}

extern "C" long __real_syscall(long Number, ...);

extern "C" long __wrap_syscall(long Number, ...) {
  va_list List;
  va_start(List, Number);
  for (long& Argument : Arguments) {
    Argument = va_arg(List, long);
  }
  va_end(List);

  if (Number == CaptureWords) {
    return 17;
  }
  return __real_syscall(Number, Arguments[0], Arguments[1], Arguments[2], Arguments[3], Arguments[4], Arguments[5]);
}

int main() {
  assert(Wafex::HostSyscall(CaptureWords) == 17);
  assert((Arguments == std::array<long, 6> {}));
  assert(Wafex::HostSyscall(CaptureWords, -3, 4294967296L) == 17);
  assert((Arguments == std::array<long, 6> {-3, 4294967296L, 0, 0, 0, 0}));
  assert(Wafex::HostSyscall(CaptureWords, 1, 2, 3, 4, 5, -6) == 17);
  assert((Arguments == std::array<long, 6> {1, 2, 3, 4, 5, -6}));
  assert(Wafex::HostSyscall(SYS_getpid) == ::getpid());
}
