// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "FEXWasm/GuestBlockIoctl.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <cerrno>
#include <cstdint>
#include <linux/fs.h>
#include <sys/syscall.h>
#include <unistd.h>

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
static_assert(BLKSSZGET == 0x1268);
static_assert(BLKGETSIZE64 == 0x80081272);
static_assert(BLKDISCARD == 0x1277);
static_assert(BLKIOMIN == 0x1278);
static_assert(BLKIOOPT == 0x1279);
static_assert(BLKALIGNOFF == 0x127A);
static_assert(BLKPBSZGET == 0x127B);
static_assert(BLKZEROOUT == 0x127F);

constexpr std::uint32_t I386_BLKGETSIZE64 = 0x80041272;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

long HostPointerWord(const void* Pointer) noexcept {
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(Pointer));
}

long RunBlockIoctl(std::int32_t FD, std::uint32_t Command, void* HostOutput) noexcept {
  errno = 0;
  // Keep each variadic syscall argument in a machine-word type. The guest
  // pointer is never passed to the host kernel.
  return ::syscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command), HostPointerWord(HostOutput),
                   0L, 0L, 0L);
}

template<typename GuestPointer>
std::uint64_t RunScalarMutation(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                std::uint32_t Command, GuestPointer GuestArgument) noexcept {
  std::int32_t Value {};
  void* HostArgument = &Value;
  if (FEXWasmCopyFromUser(&Value,
                          reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestArgument)), sizeof(Value)) != 0) {
    HostArgument = reinterpret_cast<void*>(UINTPTR_MAX);
  }

  const long Result = RunBlockIoctl(FD, Command, HostArgument);
  if (Result == -1) {
    return ErrorResult(errno);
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
  if (FEXWasmCopyFromUser(&Range[0], reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestArgument)),
                          sizeof(Range)) != 0) {
    HostArgument = reinterpret_cast<void*>(UINTPTR_MAX);
  }

  const long Result = RunBlockIoctl(FD, Command, HostArgument);
  if (Result == -1) {
    return ErrorResult(errno);
  }

  (void)Frame;
  return static_cast<std::uint64_t>(Result);
}

template<typename Value>
std::uint64_t RunQuery(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                       std::uint64_t GuestArgument) noexcept {
  Value Output {};
  const long Result = RunBlockIoctl(FD, Command, &Output);
  if (Result == -1) {
    return ErrorResult(errno);
  }

  if (GuestArgument > UINTPTR_MAX ||
      FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), &Output, sizeof(Output)) != 0) {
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

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  switch (Command) {
  case BLKROSET: return RunScalarMutation(Frame, FD, Command, GuestArgument);
  case BLKDISCARD:
  case BLKZEROOUT: return RunRangeMutation(Frame, FD, Command, GuestArgument);
  case BLKGETSIZE64: return RunQuery<std::uint64_t>(Frame, FD, Command, GuestArgument);
  // On the x86-64 ABI BLKGETSIZE writes an unsigned long, which is 8 bytes.
  case BLKGETSIZE: return RunQuery<unsigned long>(Frame, FD, Command, GuestArgument);
  case BLKSSZGET:
  case BLKALIGNOFF:
  case BLKROGET: return RunQuery<int>(Frame, FD, Command, GuestArgument);
  case BLKPBSZGET:
  case BLKIOMIN:
  case BLKIOOPT: return RunQuery<unsigned int>(Frame, FD, Command, GuestArgument);
  default: return ErrorResult(ENOTTY);
  }
}

template<typename Value>
std::uint64_t RunQuery32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t HostCommand,
                         std::uint32_t GuestArgument) noexcept {
  Value Output {};
  const long Result = RunBlockIoctl(FD, HostCommand, &Output);
  if (Result == -1) {
    return ErrorResult(errno);
  }

  if (FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), &Output, sizeof(Output)) != 0) {
    return ErrorResult(EFAULT);
  }
  (void)Frame;
  return static_cast<std::uint64_t>(Result);
}

std::uint64_t GuestBlockIoctl32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                                std::uint32_t GuestArgument) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  switch (Command) {
  case BLKROSET: return RunScalarMutation(Frame, FD, Command, GuestArgument);
  case BLKDISCARD:
  case BLKZEROOUT: return RunRangeMutation(Frame, FD, Command, GuestArgument);
  case I386_BLKGETSIZE64:
    return RunQuery32<std::uint64_t>(Frame, FD, BLKGETSIZE64, GuestArgument);
  case BLKGETSIZE: {
    unsigned long Output {};
    const long Result = RunBlockIoctl(FD, BLKGETSIZE, &Output);
    if (Result == -1) {
      return ErrorResult(errno);
    }
    if (Output > UINT32_MAX) {
      return ErrorResult(EOVERFLOW);
    }
    const std::uint32_t GuestOutput = static_cast<std::uint32_t>(Output);
    if (FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), &GuestOutput,
                          sizeof(GuestOutput)) != 0) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  case BLKROGET:
  case BLKSSZGET:
  case BLKALIGNOFF: return RunQuery32<int>(Frame, FD, Command, GuestArgument);
  case BLKIOMIN:
  case BLKIOOPT:
  case BLKPBSZGET: return RunQuery32<unsigned int>(Frame, FD, Command, GuestArgument);
  default: return ErrorResult(ENOTTY);
  }
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestBlockIoctl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                       std::uint64_t GuestArgument) {
  return GuestBlockIoctl(Frame, FD, Command, GuestArgument);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestBlockIoctl32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                         std::uint32_t GuestArgument) {
  return GuestBlockIoctl32(Frame, FD, Command, GuestArgument);
}
