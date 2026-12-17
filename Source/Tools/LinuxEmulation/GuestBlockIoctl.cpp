// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "Tools/LinuxEmulation/GuestBlockIoctl.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <linux/fs.h>
#include <linux/loop.h>
#include <sys/syscall.h>

namespace {
static_assert(sizeof(long) == 8);
static_assert(sizeof(unsigned long) == 8);
static_assert(sizeof(std::uintptr_t) == 8);
static_assert(sizeof(int) == 4);
static_assert(sizeof(unsigned int) == 4);

// These requests use the same x86-64 and Wasm64 Linux command numbers.
static_assert(BLKROSET == 0x125D);
static_assert(BLKROGET == 0x125E);
static_assert(BLKGETSIZE == 0x1260);
static_assert(BLKBSZGET == 0x80081270);
static_assert(BLKRAGET == 0x1263);
static_assert(BLKFRAGET == 0x1265);
static_assert(BLKSSZGET == 0x1268);
static_assert(BLKGETSIZE64 == 0x80081272);
static_assert(BLKDISCARD == 0x1277);
static_assert(BLKIOMIN == 0x1278);
static_assert(BLKIOOPT == 0x1279);
static_assert(BLKALIGNOFF == 0x127A);
static_assert(BLKPBSZGET == 0x127B);
static_assert(BLKROTATIONAL == 0x127E);
static_assert(BLKDISCARDZEROES == 0x127C);
static_assert(BLKZEROOUT == 0x127F);
static_assert(BLKGETDISKSEQ == 0x80081280);

static_assert(LOOP_SET_FD == 0x4C00);
static_assert(LOOP_CLR_FD == 0x4C01);
static_assert(LOOP_SET_STATUS64 == 0x4C04);
static_assert(LOOP_GET_STATUS64 == 0x4C05);
static_assert(LOOP_CHANGE_FD == 0x4C06);
static_assert(LOOP_SET_CAPACITY == 0x4C07);
static_assert(LOOP_SET_DIRECT_IO == 0x4C08);
static_assert(LOOP_SET_BLOCK_SIZE == 0x4C09);
static_assert(LOOP_CONFIGURE == 0x4C0A);
static_assert(LOOP_CTL_ADD == 0x4C80);
static_assert(LOOP_CTL_REMOVE == 0x4C81);
static_assert(LOOP_CTL_GET_FREE == 0x4C82);
// Both x86 ABIs use the same fixed-width, pointer-free layouts for these
// requests. The legacy loop_info structure has a different layout.
static_assert(sizeof(struct loop_info64) == 232);
static_assert(offsetof(struct loop_info64, lo_offset) == 24);
static_assert(offsetof(struct loop_info64, lo_flags) == 52);
static_assert(offsetof(struct loop_info64, lo_file_name) == 56);
static_assert(offsetof(struct loop_info64, lo_init) == 216);
static_assert(sizeof(struct loop_config) == 304);
static_assert(offsetof(struct loop_config, info) == 8);
static_assert(offsetof(struct loop_config, __reserved) == 240);

constexpr std::uint32_t I386_BLKGETSIZE64 = 0x80041272;
constexpr std::uint32_t I386_BLKBSZGET = 0x80041270;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

bool IsValidGuestRange(std::uint64_t Address, std::size_t Size) noexcept {
  return Size == 0 || (Address != 0 && Address <= UINTPTR_MAX - Size);
}

long HostPointerWord(const void* Pointer) noexcept {
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(Pointer));
}

long RunIoctlWord(std::int32_t FD, std::uint32_t Command, long Argument) noexcept {
  errno = 0;
  return Wafex::HostSyscall(SYS_ioctl, FD, Command, Argument);
}

long RunBlockIoctl(std::int32_t FD, std::uint32_t Command, void* HostOutput) noexcept {
  return RunIoctlWord(FD, Command, HostPointerWord(HostOutput));
}

std::uint64_t LoopIoctlResult(long Result) noexcept {
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}

template<typename Value>
std::uint64_t RunLoopInput(std::int32_t FD, std::uint32_t Command, std::uintptr_t GuestArgument) noexcept {
  Value Input {};
  void* HostArgument = &Input;
  if (!IsValidGuestRange(GuestArgument, sizeof(Input)) ||
      Wasm64CopyFromUser(&Input, reinterpret_cast<const void*>(GuestArgument), sizeof(Input)) != 0) {
    // Let Linux perform fd and permission checks before rejecting the buffer.
    HostArgument = reinterpret_cast<void*>(UINTPTR_MAX);
  }
  return LoopIoctlResult(RunBlockIoctl(FD, Command, HostArgument));
}

std::uint64_t RunLoopIoctl(std::int32_t FD, std::uint32_t Command, std::uintptr_t GuestArgument) noexcept {
  switch (Command) {
  case LOOP_CTL_GET_FREE:
  case LOOP_SET_CAPACITY:
  case LOOP_CLR_FD: return LoopIoctlResult(RunIoctlWord(FD, Command, 0L));
  case LOOP_CTL_ADD:
  case LOOP_CTL_REMOVE:
    // loop_add and loop_control_remove take signed int indices on both ABIs.
    return LoopIoctlResult(RunIoctlWord(FD, Command, static_cast<std::int32_t>(GuestArgument)));
  case LOOP_SET_FD:
  case LOOP_CHANGE_FD:
    // SET_FD stores arg in u32 loop_config.fd. CHANGE_FD takes an
    // unsigned int fd, which it passes to fget.
    return LoopIoctlResult(RunIoctlWord(FD, Command, static_cast<std::uint32_t>(GuestArgument)));
  case LOOP_SET_BLOCK_SIZE:
  case LOOP_SET_DIRECT_IO:
    // The driver validates block size or tests direct I/O on the whole
    // unsigned long. The i386 entrypoint has already zero-extended the word.
    return LoopIoctlResult(RunIoctlWord(FD, Command, static_cast<long>(GuestArgument)));
  case LOOP_CONFIGURE: return RunLoopInput<struct loop_config>(FD, Command, GuestArgument);
  case LOOP_SET_STATUS64: return RunLoopInput<struct loop_info64>(FD, Command, GuestArgument);
  case LOOP_GET_STATUS64: {
    struct loop_info64 Output {};
    // For a null pointer Linux returns EINVAL before checking whether the
    // loop device is bound. For other addresses it looks up status first.
    const long Result = RunBlockIoctl(FD, Command, GuestArgument == 0 ? nullptr : &Output);
    if (Result != 0 || GuestArgument == 0) {
      return LoopIoctlResult(Result);
    }
    return IsValidGuestRange(GuestArgument, sizeof(Output)) &&
               Wasm64CopyToUserPartial(reinterpret_cast<void*>(GuestArgument), &Output, sizeof(Output)) == 0
             ? 0
             : ErrorResult(EFAULT);
  }
  default: return ErrorResult(ENOTTY);
  }
}

template<typename GuestPointer>
std::uint64_t RunScalarMutation(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                std::uint32_t Command, GuestPointer GuestArgument) noexcept {
  std::int32_t Value {};
  void* HostArgument = &Value;
  if (!IsValidGuestRange(static_cast<std::uint64_t>(GuestArgument), sizeof(Value)) ||
      Wasm64CopyFromUser(&Value,
                          reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestArgument)), sizeof(Value)) != 0) {
    HostArgument = reinterpret_cast<void*>(UINTPTR_MAX);
  }

  const long Result = RunBlockIoctl(FD, Command, HostArgument);
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }

  (void)Frame;
  return static_cast<std::uint64_t>(Result);
}

template<typename GuestPointer>
std::uint64_t RunRangeMutation(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                               std::uint32_t Command, GuestPointer GuestArgument) noexcept {
  // BLKDISCARD and BLKZEROOUT use the same fixed 16-byte userspace ABI on
  // i386 and x86-64. Keep the kernel's validation and error ordering by
  // forwarding an inaccessible host pointer when guest copyin fails.
  std::uint64_t Range[2] {};
  static_assert(sizeof(Range) == 16);
  void* HostArgument = Range;
  if (!IsValidGuestRange(static_cast<std::uint64_t>(GuestArgument), sizeof(Range)) ||
      Wasm64CopyFromUser(&Range[0], reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestArgument)),
                          sizeof(Range)) != 0) {
    HostArgument = reinterpret_cast<void*>(UINTPTR_MAX);
  }

  const long Result = RunBlockIoctl(FD, Command, HostArgument);
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }

  (void)Frame;
  return static_cast<std::uint64_t>(Result);
}

template<typename Value, typename GuestValue = Value>
std::uint64_t RunQuery(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                       std::uint64_t GuestArgument) noexcept {
  Value Output {};
  // The read-ahead queries specifically return EINVAL for a null pointer.
  const long Result = RunBlockIoctl(FD, Command, GuestArgument == 0 ? nullptr : &Output);
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }

  const GuestValue GuestOutput = static_cast<GuestValue>(Output);
  if (!IsValidGuestRange(GuestArgument, sizeof(GuestOutput)) ||
      Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), &GuestOutput, sizeof(GuestOutput)) != 0) {
    return ErrorResult(EFAULT);
  }
  (void)Frame;
  return static_cast<std::uint64_t>(Result);
}

std::uint64_t GuestBlockIoctl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                              std::uint64_t GuestArgument) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  switch (Command) {
  case LOOP_CTL_ADD:
  case LOOP_CTL_REMOVE:
  case LOOP_CTL_GET_FREE:
  case LOOP_CLR_FD:
  case LOOP_SET_FD:
  case LOOP_CONFIGURE:
  case LOOP_GET_STATUS64:
  case LOOP_CHANGE_FD:
  case LOOP_SET_CAPACITY:
  case LOOP_SET_DIRECT_IO:
  case LOOP_SET_BLOCK_SIZE:
  case LOOP_SET_STATUS64: return RunLoopIoctl(FD, Command, GuestArgument);
  case BLKROSET: return RunScalarMutation(Frame, FD, Command, GuestArgument);
  case BLKDISCARD:
  case BLKZEROOUT: return RunRangeMutation(Frame, FD, Command, GuestArgument);
  case BLKGETSIZE64:
  case BLKGETDISKSEQ: return RunQuery<std::uint64_t>(Frame, FD, Command, GuestArgument);
  case BLKROTATIONAL: return RunQuery<std::uint16_t>(Frame, FD, Command, GuestArgument);
  // On the x86-64 ABI BLKGETSIZE writes an unsigned long, which is 8 bytes.
  case BLKGETSIZE:
  case BLKRAGET:
  case BLKFRAGET: return RunQuery<unsigned long>(Frame, FD, Command, GuestArgument);
  // Linux encodes BLKBSZGET with native size_t but writes an int.
  case BLKSSZGET:
  case BLKALIGNOFF:
  case BLKBSZGET:
  case BLKROGET: return RunQuery<int>(Frame, FD, Command, GuestArgument);
  case BLKPBSZGET:
  case BLKDISCARDZEROES:
  case BLKIOMIN:
  case BLKIOOPT: return RunQuery<unsigned int>(Frame, FD, Command, GuestArgument);
  default: return ErrorResult(ENOTTY);
  }
}

template<typename Value>
std::uint64_t RunQuery32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t HostCommand,
                         std::uint32_t GuestArgument) noexcept {
  return RunQuery<Value>(Frame, FD, HostCommand, GuestArgument);
}

std::uint64_t GuestBlockIoctl32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                                std::uint32_t GuestArgument) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  switch (Command) {
  case LOOP_CTL_ADD:
  case LOOP_CTL_REMOVE:
  case LOOP_CTL_GET_FREE:
  case LOOP_CLR_FD:
  case LOOP_SET_FD:
  case LOOP_CONFIGURE:
  case LOOP_GET_STATUS64:
  case LOOP_CHANGE_FD:
  case LOOP_SET_CAPACITY:
  case LOOP_SET_DIRECT_IO:
  case LOOP_SET_BLOCK_SIZE:
  case LOOP_SET_STATUS64: return RunLoopIoctl(FD, Command, GuestArgument);
  case BLKROSET: return RunScalarMutation(Frame, FD, Command, GuestArgument);
  case BLKDISCARD:
  case BLKZEROOUT: return RunRangeMutation(Frame, FD, Command, GuestArgument);
  case I386_BLKGETSIZE64:
    return RunQuery32<std::uint64_t>(Frame, FD, BLKGETSIZE64, GuestArgument);
  case I386_BLKBSZGET:
    // Linux compat BLKBSZGET_32 returns the logical block size, like BLKSSZGET;
    // use that host command to preserve the 4-byte compat copyout.
    return RunQuery32<int>(Frame, FD, BLKSSZGET, GuestArgument);
  case BLKGETDISKSEQ: return RunQuery32<std::uint64_t>(Frame, FD, Command, GuestArgument);
  case BLKROTATIONAL: return RunQuery32<std::uint16_t>(Frame, FD, Command, GuestArgument);
  case BLKGETSIZE: {
    unsigned long Output {};
    const long Result = RunBlockIoctl(FD, BLKGETSIZE, &Output);
    if (Result == -1) {
      const int Error = errno;
      return ErrorResult(Error == 0 ? EIO : Error);
    }
    if (Output > UINT32_MAX) {
      return ErrorResult(EOVERFLOW);
    }
    const std::uint32_t GuestOutput = static_cast<std::uint32_t>(Output);
    if (!IsValidGuestRange(GuestArgument, sizeof(GuestOutput)) ||
        Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), &GuestOutput,
                          sizeof(GuestOutput)) != 0) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  case BLKROGET:
  case BLKSSZGET:
  case BLKALIGNOFF: return RunQuery32<int>(Frame, FD, Command, GuestArgument);
  case BLKRAGET:
  case BLKFRAGET: return RunQuery<unsigned long, std::uint32_t>(Frame, FD, Command, GuestArgument);
  case BLKIOMIN:
  case BLKIOOPT:
  case BLKDISCARDZEROES:
  case BLKPBSZGET: return RunQuery32<unsigned int>(Frame, FD, Command, GuestArgument);
  default: return ErrorResult(ENOTTY);
  }
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestBlockIoctl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                       std::uint64_t GuestArgument) {
  return GuestBlockIoctl(Frame, FD, Command, GuestArgument);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestBlockIoctl32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                         std::uint32_t GuestArgument) {
  return GuestBlockIoctl32(Frame, FD, Command, GuestArgument);
}
