// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSyslog.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "LinuxSyscalls/Syscalls.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <sys/syscall.h>
#include <unistd.h>

static_assert(sizeof(long) == sizeof(std::int64_t), "Wasm64 syslog syscall ABI uses 64-bit machine words");
static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 syslog ABI uses 64-bit pointers");

namespace {
constexpr std::int32_t SyslogActionRead = 2;
constexpr std::int32_t SyslogActionReadAll = 3;
constexpr std::int32_t SyslogActionReadClear = 4;
constexpr long InvalidUserPointer = -1L;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

std::uint64_t SyscallResult(long Result) noexcept {
  if (Result < 0) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  return static_cast<std::uint64_t>(Result);
}

bool IsReadAction(std::int32_t Type) noexcept {
  return Type == SyslogActionRead || Type == SyslogActionReadAll || Type == SyslogActionReadClear;
}

bool IsGuestTaskRange(std::uint64_t Address, std::size_t Size, std::uint64_t Limit) noexcept {
  const std::uint64_t Length = static_cast<std::uint64_t>(Size);
  return Address < Limit && Length <= Limit - Address;
}

long SyslogRaw(std::int32_t Type, long Buffer, std::int32_t Length) noexcept {
  errno = 0;
  return ::syscall(static_cast<long>(SYS_syslog), static_cast<long>(Type), Buffer, static_cast<long>(Length), 0L, 0L, 0L);
}

std::uint64_t GuestSyslog(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Type, std::uint64_t GuestBuffer, std::int32_t Length,
                          std::uint64_t GuestAddressLimit) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Actions without an output buffer must not inspect the guest pointer or
  // allocate. Passing NULL is equivalent because these actions ignore buf.
  if (!IsReadAction(Type)) {
    return SyscallResult(SyslogRaw(Type, 0L, Length));
  }

  // The kernel checks permissions before validating buffer/length. Preserve
  // NULL and non-NULL pointer distinctions without reading guest memory.
  if (GuestBuffer == 0) {
    return SyscallResult(SyslogRaw(Type, 0L, Length));
  }
  if (Length <= 0) {
    std::uint8_t NonNullDummy {};
    const long HostBuffer = static_cast<long>(reinterpret_cast<std::uintptr_t>(&NonNullDummy));
    return SyscallResult(SyslogRaw(Type, HostBuffer, Length));
  }

  const auto Amount = static_cast<std::size_t>(Length);
  if (!IsGuestTaskRange(GuestBuffer, Amount, GuestAddressLimit)) {
    // Let the syscall report the numeric access_ok failure after its permission
    // check. Guest mapping faults are deferred until actual output copyout.
    return SyscallResult(SyslogRaw(Type, InvalidUserPointer, Length));
  }

  constexpr std::size_t kStackSyslogBytes = 512;
  std::uint8_t StackBuffer[kStackSyslogBytes];
  std::unique_ptr<std::uint8_t, decltype(&std::free)> HeapBuffer {nullptr, &std::free};
  std::uint8_t* BufferPtr = StackBuffer;
  if (Amount > sizeof(StackBuffer)) {
    HeapBuffer.reset(static_cast<std::uint8_t*>(std::malloc(Amount)));
    if (!HeapBuffer) {
      return ErrorResult(ENOMEM);
    }
    BufferPtr = HeapBuffer.get();
  }

  // The kernel sees a host-owned output area for this single operation. Its
  // read cursor/clear side effects are committed before guest copyout and are
  // intentionally not rolled back if that later copy faults.
  const long HostBuffer = static_cast<long>(reinterpret_cast<std::uintptr_t>(BufferPtr));
  const long Result = SyslogRaw(Type, HostBuffer, Length);
  if (Result < 0) {
    return SyscallResult(Result);
  }
  if (static_cast<std::uint64_t>(Result) > Amount) {
    return ErrorResult(EIO);
  }
  if (Result == 0) {
    return 0;
  }

  const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestBuffer)), BufferPtr,
                                          static_cast<std::size_t>(Result));
  return CopyError == 0 ? static_cast<std::uint64_t>(Result) : ErrorResult(CopyError);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSyslog64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Type, std::uint64_t GuestBuffer, std::int32_t Length) {
  return GuestSyslog(Frame, Type, GuestBuffer, Length, FEX::HLE::SyscallHandler::TASK_MAX_64BIT);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSyslog32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Type, std::uint32_t GuestBuffer, std::int32_t Length) {
  constexpr std::uint64_t GuestAddressLimit32 = std::uint64_t {1} << 32;
  return GuestSyslog(Frame, Type, GuestBuffer, Length, GuestAddressLimit32);
}
