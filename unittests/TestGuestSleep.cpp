// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestMappingSync.h"
#include "FEXWasm/GuestSleep.h"
#include "FEXWasm/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <time.h>

namespace FEXCore::CPU {
WasmGuestExecutionScope::WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept
  : PreviousFrame {Frame} {}
WasmGuestExecutionScope::~WasmGuestExecutionScope() noexcept = default;
} // namespace FEXCore::CPU

static std::uint64_t RefreshCalls = 0;

void FEXWasmRefreshSmallSharedMappingsIfDue(FEXCore::Core::CpuStateFrame* /*Frame*/, std::uint64_t /*MinIntervalNs*/) noexcept {
  // Simulate internal clock_gettime/fstat/pread clobbering errno after nanosleep.
  ++RefreshCalls;
  errno = EBADF;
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

  // Invalid tv_nsec causes host nanosleep()/clock_nanosleep() to fail with EINVAL;
  // post-sleep shared-mapping refresh must be skipped on non-EINTR errors.
  timespec InvalidReq {.tv_sec = 0, .tv_nsec = 1'000'000'000L};
  assert(FEXWasmGuestNanosleep(&Frame, reinterpret_cast<std::uintptr_t>(&InvalidReq), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(FEXWasmGuestClockNanosleep(&Frame, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&InvalidReq), 0) ==
         static_cast<std::uint64_t>(-EINVAL));

  struct {
    std::int32_t Seconds;
    std::int32_t Nanoseconds;
  } InvalidReq32 {.Seconds = 0, .Nanoseconds = 1'000'000'000};
  assert(FEXWasmGuestNanosleep32(&Frame, reinterpret_cast<std::uintptr_t>(&InvalidReq32), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(FEXWasmGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&InvalidReq32), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(RefreshCalls == 0);

  // Valid zero-length sleep succeeds cleanly and triggers post-sleep refresh.
  timespec ZeroReq {.tv_sec = 0, .tv_nsec = 0};
  assert(FEXWasmGuestNanosleep(&Frame, reinterpret_cast<std::uintptr_t>(&ZeroReq), 0) == 0);
  assert(FEXWasmGuestClockNanosleep(&Frame, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&ZeroReq), 0) == 0);
  assert(RefreshCalls == 2);

  // Null Frame and null GuestRequest fail fast with -EFAULT without refresh.
  assert(FEXWasmGuestNanosleep(nullptr, reinterpret_cast<std::uintptr_t>(&ZeroReq), 0) ==
         static_cast<std::uint64_t>(-EFAULT));
  assert(FEXWasmGuestClockNanosleep(nullptr, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&ZeroReq), 0) ==
         static_cast<std::uint64_t>(-EFAULT));
  assert(FEXWasmGuestNanosleep32(nullptr, reinterpret_cast<std::uintptr_t>(&InvalidReq32), 0) ==
         static_cast<std::uint64_t>(-EFAULT));
  assert(FEXWasmGuestClockNanosleep32(nullptr, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&InvalidReq32), 0) ==
         static_cast<std::uint64_t>(-EFAULT));
  assert(FEXWasmGuestNanosleep(&Frame, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(FEXWasmGuestClockNanosleep(&Frame, CLOCK_MONOTONIC, 0, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(FEXWasmGuestNanosleep32(&Frame, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(FEXWasmGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, 0, 0, 0) == static_cast<std::uint64_t>(-EFAULT));

  // Negative tv_sec / tv_nsec fail with -EINVAL without refresh.
  timespec NegSec {.tv_sec = -1, .tv_nsec = 0};
  timespec NegNsec {.tv_sec = 0, .tv_nsec = -1};
  assert(FEXWasmGuestNanosleep(&Frame, reinterpret_cast<std::uintptr_t>(&NegSec), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(FEXWasmGuestNanosleep(&Frame, reinterpret_cast<std::uintptr_t>(&NegNsec), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(RefreshCalls == 2);

  // 32-bit zero-length sleep and TIMER_ABSTIME (ignoring non-zero GuestRemaining) succeed and refresh.
  struct {
    std::int32_t Seconds;
    std::int32_t Nanoseconds;
  } ZeroReq32 {.Seconds = 0, .Nanoseconds = 0};
  assert(FEXWasmGuestNanosleep32(&Frame, reinterpret_cast<std::uintptr_t>(&ZeroReq32), 0) == 0);
  assert(FEXWasmGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&ZeroReq32), 0) == 0);
  assert(FEXWasmGuestClockNanosleep(&Frame, CLOCK_MONOTONIC, TIMER_ABSTIME, reinterpret_cast<std::uintptr_t>(&ZeroReq),
                                    0xdeadbeefULL) == 0);
  assert(FEXWasmGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, TIMER_ABSTIME, reinterpret_cast<std::uintptr_t>(&ZeroReq32),
                                      0xdeadbeefULL) == 0);
  assert(RefreshCalls == 6);

  // UINTPTR_MAX wraparound on GuestRequest fails fast with -EFAULT without refresh.
  assert(FEXWasmGuestNanosleep(&Frame, UINTPTR_MAX - 3, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(FEXWasmGuestClockNanosleep(&Frame, CLOCK_MONOTONIC, 0, UINTPTR_MAX - 3, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(FEXWasmGuestNanosleep32(&Frame, UINTPTR_MAX - 3, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(FEXWasmGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, 0, UINTPTR_MAX - 3, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(RefreshCalls == 6);

  // Negative 32-bit timespec fields fail with -EINVAL without refresh.
  struct {
    std::int32_t Seconds;
    std::int32_t Nanoseconds;
  } NegSec32 {.Seconds = -1, .Nanoseconds = 0};
  assert(FEXWasmGuestNanosleep32(&Frame, reinterpret_cast<std::uintptr_t>(&NegSec32), 0) == static_cast<std::uint64_t>(-EINVAL));
  assert(FEXWasmGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&NegSec32), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(RefreshCalls == 6);

  // TIMER_ABSTIME ignores wraparound GuestRemaining and still succeeds.
  assert(FEXWasmGuestClockNanosleep(&Frame, CLOCK_MONOTONIC, TIMER_ABSTIME, reinterpret_cast<std::uintptr_t>(&ZeroReq),
                                    UINTPTR_MAX - 3) == 0);
  assert(FEXWasmGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, TIMER_ABSTIME, reinterpret_cast<std::uintptr_t>(&ZeroReq32),
                                      UINTPTR_MAX - 3) == 0);
  assert(RefreshCalls == 8);

  // Relative 0-duration sleep with valid GuestRemaining succeeds without clobbering.
  timespec Rem64 {.tv_sec = 7, .tv_nsec = 9};
  struct {
    std::int32_t Seconds;
    std::int32_t Nanoseconds;
  } Rem32 {.Seconds = 7, .Nanoseconds = 9};
  assert(FEXWasmGuestNanosleep(&Frame, reinterpret_cast<std::uintptr_t>(&ZeroReq), reinterpret_cast<std::uintptr_t>(&Rem64)) == 0);
  assert(FEXWasmGuestNanosleep32(&Frame, reinterpret_cast<std::uintptr_t>(&ZeroReq32), reinterpret_cast<std::uintptr_t>(&Rem32)) == 0);
  assert(Rem64.tv_sec == 7 && Rem64.tv_nsec == 9);
  assert(Rem32.Seconds == 7 && Rem32.Nanoseconds == 9);
  assert(RefreshCalls == 10);

  // Invalid Flags (~TIMER_ABSTIME) and invalid Clock fail with -EINVAL without refresh.
  assert(FEXWasmGuestClockNanosleep(&Frame, CLOCK_MONOTONIC, 0x2, reinterpret_cast<std::uintptr_t>(&ZeroReq), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(FEXWasmGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, 0x2, reinterpret_cast<std::uintptr_t>(&ZeroReq32), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(FEXWasmGuestClockNanosleep(&Frame, -1, 0, reinterpret_cast<std::uintptr_t>(&ZeroReq), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(FEXWasmGuestClockNanosleep32(&Frame, -1, 0, reinterpret_cast<std::uintptr_t>(&ZeroReq32), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(RefreshCalls == 10);

  // Verify GuestTime.cpp, GuestIntervalTimer.cpp, and GuestPosixTimer.cpp range/errno/id guards.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    const auto ReadText = [&](const char* RelPath) {
      std::ifstream In(RepoRoot / RelPath);
      assert(In.is_open());
      return std::string((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    };

    const std::string TimeSrc = ReadText("Source/Interface/HLE/GuestTime.cpp");
    assert(TimeSrc.find("ErrnoResult()") != std::string::npos);
    assert(TimeSrc.find("GuestPointerFits") != std::string::npos);

    const std::string ItimerSrc = ReadText("Source/Interface/HLE/GuestIntervalTimer.cpp");
    assert(ItimerSrc.find("GuestRangeFits64") != std::string::npos);
    assert(ItimerSrc.find("GuestRangeFits32") != std::string::npos);
    assert(ItimerSrc.find("IsValidItimerWhich") != std::string::npos);
    assert(ItimerSrc.find("ErrnoResult()") != std::string::npos);

    const std::string PosixTimerSrc = ReadText("Source/Interface/HLE/GuestPosixTimer.cpp");
    assert(PosixTimerSrc.find("Address != 0") != std::string::npos);
    assert(PosixTimerSrc.find("if (TimerID < 0)") != std::string::npos);
    assert(PosixTimerSrc.find("ErrnoResult()") != std::string::npos);

    // Verify ThunkArguments.cpp, UserPoll.cpp, WasmThunks.cpp, GuestTimerFD.cpp, and GuestThreadTID.cpp guards.
    const std::string ThunkArgsSrc = ReadText("Source/Interface/HLE/ThunkArguments.cpp");
    assert(ThunkArgsSrc.find("Size64 > std::numeric_limits<uint64_t>::max() - Address") != std::string::npos);
    assert(ThunkArgsSrc.find("Offset > std::numeric_limits<uint64_t>::max() - GuestAddress") != std::string::npos);

    const std::string UserPollSrc = ReadText("Source/Interface/HLE/UserPoll.cpp");
    assert(UserPollSrc.find("FEXWasmUserPollCheckpoint") != std::string::npos);

    const std::string WasmThunksSrc = ReadText("Source/Interface/HLE/WasmThunks.cpp");
    assert(WasmThunksSrc.find("GuestPacket > std::numeric_limits<uint64_t>::max() - static_cast<uint64_t>(Size)") !=
           std::string::npos);

    const std::string TimerFDSrc = ReadText("Source/Interface/HLE/GuestTimerFD.cpp");
    assert(TimerFDSrc.find("if (FD < 0) {\n    return ErrorResult(EBADF);\n  }") != std::string::npos);
    assert(TimerFDSrc.find("errno = 0;") != std::string::npos);

    const std::string ThreadTIDSrc = ReadText("Source/Interface/HLE/GuestThreadTID.cpp");
    assert(ThreadTIDSrc.find("ThreadObject->Thread != Frame->Thread") != std::string::npos);
    assert(ThreadTIDSrc.find("sizeof(TID) > MaxAddress - GuestAddress") != std::string::npos);
  }

  return 0;
}
