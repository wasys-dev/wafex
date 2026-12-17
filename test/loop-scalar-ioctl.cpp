// SPDX-License-Identifier: MIT
/* Run from the private JIT root on a Linux x86-64 host.
   c++ -std=c++20 -DARCHITECTURE_wasm64=1 -ISource \
     -isystem External/FEX/FEXCore/include -isystem External/FEX/External/fmt/include \
     test/loop-scalar-ioctl.cpp Source/Tools/LinuxEmulation/GuestBlockIoctl.cpp \
     -Wl,--wrap=syscall -o /tmp/loop-scalar-ioctl && /tmp/loop-scalar-ioctl
*/
#include "Tools/LinuxEmulation/GuestBlockIoctl.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <linux/loop.h>
#include <sys/syscall.h>

namespace {
using FEXCore::Core::CpuStateFrame;
CpuStateFrame Frame {};
CpuStateFrame* CurrentFrame {};
std::int32_t ExpectedFD {};
std::uint32_t ExpectedCommand {};
unsigned long ExpectedArgument {};
long SyntheticResult {};
int SyntheticError {};
unsigned Calls {};

void Check(bool Condition, const char* Step) {
  if (!Condition) {
    std::fprintf(stderr, "loop scalar ioctl: %s\n", Step);
    std::abort();
  }
}

template<typename GuestWord>
void CheckIoctl(std::uint64_t (*Adapter)(CpuStateFrame*, std::int32_t, std::uint32_t, GuestWord),
                std::uint32_t Command, GuestWord Argument, unsigned long HostArgument,
                long HostResult = 0, int HostError = 0) {
  ExpectedCommand = Command;
  ExpectedArgument = HostArgument;
  SyntheticResult = HostResult;
  SyntheticError = HostError;
  constexpr std::int32_t FileDescriptors[] {42, -1};
  for (std::int32_t FD : FileDescriptors) {
    ExpectedFD = FD;
    Calls = 0;
    const std::uint64_t Result = Adapter(&Frame, FD, Command, Argument);
    const long ExpectedResult = FD == -1 ? -EBADF : (HostError != 0 ? -HostError : HostResult);
    Check(Result == static_cast<std::uint64_t>(ExpectedResult), "synthetic result or native EBADF");
    Check(Calls == 1 && CurrentFrame == nullptr, "single syscall and restored guest scope");
  }
}
} // namespace

FEXCore::CPU::WasmGuestExecutionScope::WasmGuestExecutionScope(CpuStateFrame* Frame) noexcept
  : PreviousFrame {CurrentFrame} {
  CurrentFrame = Frame;
}

FEXCore::CPU::WasmGuestExecutionScope::~WasmGuestExecutionScope() noexcept {
  CurrentFrame = PreviousFrame;
}

extern "C" int Wasm64CopyFromUser(void*, const void*, std::size_t) { std::abort(); }
extern "C" int Wasm64CopyToUser(void*, const void*, std::size_t) { std::abort(); }
extern "C" std::size_t Wasm64CopyToUserPartial(void*, const void*, std::size_t) { std::abort(); }

extern "C" long __real_syscall(long Number, ...);
extern "C" long __wrap_syscall(long Number, ...) {
  ++Calls;
  Check(CurrentFrame == &Frame && Number == SYS_ioctl, "Linux ioctl in guest scope");
  va_list Arguments;
  va_start(Arguments, Number);
  const long FD = va_arg(Arguments, long);
  const long Command = va_arg(Arguments, long);
  const long Argument = va_arg(Arguments, long);
  Check(FD == ExpectedFD && Command == ExpectedCommand, "fd and ioctl command word");
  Check(static_cast<unsigned long>(Argument) == ExpectedArgument, "full scalar argument word");
  for (int Index = 0; Index < 3; ++Index) {
    Check(va_arg(Arguments, long) == 0, "remaining Linux syscall arguments");
  }
  va_end(Arguments);
  if (FD == -1) {
    return __real_syscall(Number, FD, Command, Argument, 0L, 0L, 0L);
  }
  errno = SyntheticError;
  return SyntheticError != 0 ? -1 : SyntheticResult;
}

int main() {
  constexpr std::uint64_t Word64 = 0xF123'4567'7654'1000ULL;
  constexpr std::uint32_t Word32 = 0x8765'1000U;
  // The backing fd is unsigned int in Linux. Ignore the high half of
  // the x86-64 immediate and zero-extend bit 31 in both ABIs.
  CheckIoctl(WafexGuestBlockIoctl, LOOP_CHANGE_FD, std::uint64_t {0xFEDC'3210'8000'0011ULL}, 0x8000'0011UL);
  CheckIoctl(WafexGuestBlockIoctl32, LOOP_CHANGE_FD, std::uint32_t {0x8000'002AU}, 0x8000'002AUL, 0, EBADF);
  // A high-only x86-64 immediate catches truncation to a disabled request.
  // The i386 sign bit catches sign-extension and either case catches bool conversion.
  constexpr std::uint64_t DirectIO64 = 0xF123'4567'0000'0000ULL;
  constexpr std::uint32_t DirectIO32 = 0x8000'0000U;
  CheckIoctl(WafexGuestBlockIoctl, LOOP_SET_DIRECT_IO, DirectIO64, DirectIO64);
  CheckIoctl(WafexGuestBlockIoctl32, LOOP_SET_DIRECT_IO, DirectIO32, DirectIO32, 0, EINVAL);
  CheckIoctl(WafexGuestBlockIoctl, LOOP_SET_DIRECT_IO, std::uint64_t {0}, 0);
  CheckIoctl(WafexGuestBlockIoctl32, LOOP_SET_DIRECT_IO, std::uint32_t {0}, 0);
  CheckIoctl(WafexGuestBlockIoctl, LOOP_SET_CAPACITY, Word64, 0);
  CheckIoctl(WafexGuestBlockIoctl32, LOOP_SET_CAPACITY, Word32, 0);
  CheckIoctl(WafexGuestBlockIoctl, LOOP_SET_BLOCK_SIZE, Word64, Word64);
  CheckIoctl(WafexGuestBlockIoctl32, LOOP_SET_BLOCK_SIZE, Word32, Word32);
  CheckIoctl(WafexGuestBlockIoctl, LOOP_CTL_ADD, std::uint64_t {0xFEDC'1234'FFFF'FFFE}, static_cast<unsigned long>(-2L), 42);
  CheckIoctl(WafexGuestBlockIoctl32, LOOP_CTL_ADD, std::uint32_t {17}, 17, 17);
  CheckIoctl(WafexGuestBlockIoctl, LOOP_CTL_REMOVE, std::uint64_t {0xFEDC'1234'0000'002A}, 42);
  CheckIoctl(WafexGuestBlockIoctl32, LOOP_CTL_REMOVE, std::uint32_t {0x8000'0000}, static_cast<unsigned long>(-2147483648L), 0,
             EINVAL);
  std::puts("LOOP_SCALAR_IOCTL_ABI_OK");
}
