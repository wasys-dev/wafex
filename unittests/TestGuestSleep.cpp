// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestMappingSync.h"
#include "Tools/LinuxEmulation/GuestSleep.h"
#include "Tools/LinuxEmulation/ThunkDirtyRunQueue.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <cassert>
#include <cerrno>
#include <array>
#include <cstdint>
#include <new>
#include <utility>
#include <vector>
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

void WafexRefreshSmallSharedMappingsIfDue(FEXCore::Core::CpuStateFrame* /*Frame*/, std::uint64_t /*MinIntervalNs*/) noexcept {
  // Simulate internal clock_gettime/fstat/pread clobbering errno after nanosleep.
  ++RefreshCalls;
  errno = EBADF;
}

extern "C" FEX_DEFAULT_VISIBILITY int Wasm64CopyFromUser(void* Dest, const void* Src, std::size_t Size) {
  if (Size == 0) {
    return 0;
  }
  if (!Dest || !Src) {
    return EFAULT;
  }
  std::memcpy(Dest, Src, Size);
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY int Wasm64CopyToUser(void* Dest, const void* Src, std::size_t Size) {
  if (Size == 0) {
    return 0;
  }
  if (!Dest || !Src) {
    return EFAULT;
  }
  std::memcpy(Dest, Src, Size);
  return 0;
}

namespace {
struct TestAllocBudget {
  int Remaining {1};
};

template<typename T>
struct TestFailingAllocator {
  using value_type = T;
  TestAllocBudget* Budget {nullptr};

  explicit TestFailingAllocator(TestAllocBudget* B = nullptr) noexcept
    : Budget {B} {}

  template<typename U>
  TestFailingAllocator(const TestFailingAllocator<U>& Other) noexcept
    : Budget {Other.Budget} {}

  T* allocate(std::size_t N) {
    if (Budget != nullptr && Budget->Remaining <= 0) {
      throw std::bad_alloc {};
    }
    if (Budget != nullptr) {
      --Budget->Remaining;
    }
    return static_cast<T*>(::operator new(N * sizeof(T)));
  }

  void deallocate(T* P, std::size_t) noexcept {
    ::operator delete(P);
  }

  template<typename U>
  bool operator==(const TestFailingAllocator<U>& Other) const noexcept {
    return Budget == Other.Budget;
  }
};
} // namespace

int main() {
  FEXCore::Core::CpuStateFrame Frame {};

  // Invalid tv_nsec causes host nanosleep()/clock_nanosleep() to fail with EINVAL;
  // post-sleep shared-mapping refresh must be skipped on non-EINTR errors.
  timespec InvalidReq {.tv_sec = 0, .tv_nsec = 1'000'000'000L};
  assert(WafexGuestNanosleep(&Frame, reinterpret_cast<std::uintptr_t>(&InvalidReq), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(WafexGuestClockNanosleep(&Frame, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&InvalidReq), 0) ==
         static_cast<std::uint64_t>(-EINVAL));

  struct {
    std::int32_t Seconds;
    std::int32_t Nanoseconds;
  } InvalidReq32 {.Seconds = 0, .Nanoseconds = 1'000'000'000};
  assert(WafexGuestNanosleep32(&Frame, reinterpret_cast<std::uintptr_t>(&InvalidReq32), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(WafexGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&InvalidReq32), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(RefreshCalls == 0);

  // Valid zero-length sleep succeeds cleanly and triggers post-sleep refresh.
  timespec ZeroReq {.tv_sec = 0, .tv_nsec = 0};
  assert(WafexGuestNanosleep(&Frame, reinterpret_cast<std::uintptr_t>(&ZeroReq), 0) == 0);
  assert(WafexGuestClockNanosleep(&Frame, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&ZeroReq), 0) == 0);
  assert(RefreshCalls == 2);

  // Null Frame and null GuestRequest fail fast with -EFAULT without refresh.
  assert(WafexGuestNanosleep(nullptr, reinterpret_cast<std::uintptr_t>(&ZeroReq), 0) ==
         static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestClockNanosleep(nullptr, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&ZeroReq), 0) ==
         static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestNanosleep32(nullptr, reinterpret_cast<std::uintptr_t>(&InvalidReq32), 0) ==
         static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestClockNanosleep32(nullptr, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&InvalidReq32), 0) ==
         static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestNanosleep(&Frame, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestClockNanosleep(&Frame, CLOCK_MONOTONIC, 0, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestNanosleep32(&Frame, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, 0, 0, 0) == static_cast<std::uint64_t>(-EFAULT));

  // Negative tv_sec / tv_nsec fail with -EINVAL without refresh.
  timespec NegSec {.tv_sec = -1, .tv_nsec = 0};
  timespec NegNsec {.tv_sec = 0, .tv_nsec = -1};
  assert(WafexGuestNanosleep(&Frame, reinterpret_cast<std::uintptr_t>(&NegSec), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(WafexGuestNanosleep(&Frame, reinterpret_cast<std::uintptr_t>(&NegNsec), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(RefreshCalls == 2);

  // 32-bit zero-length sleep and TIMER_ABSTIME (ignoring non-zero GuestRemaining) succeed and refresh.
  struct {
    std::int32_t Seconds;
    std::int32_t Nanoseconds;
  } ZeroReq32 {.Seconds = 0, .Nanoseconds = 0};
  assert(WafexGuestNanosleep32(&Frame, reinterpret_cast<std::uintptr_t>(&ZeroReq32), 0) == 0);
  assert(WafexGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&ZeroReq32), 0) == 0);
  assert(WafexGuestClockNanosleep(&Frame, CLOCK_MONOTONIC, TIMER_ABSTIME, reinterpret_cast<std::uintptr_t>(&ZeroReq),
                                    0xdeadbeefULL) == 0);
  assert(WafexGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, TIMER_ABSTIME, reinterpret_cast<std::uintptr_t>(&ZeroReq32),
                                      0xdeadbeefULL) == 0);
  assert(RefreshCalls == 6);

  // UINTPTR_MAX wraparound on GuestRequest fails fast with -EFAULT without refresh.
  assert(WafexGuestNanosleep(&Frame, UINTPTR_MAX - 3, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestClockNanosleep(&Frame, CLOCK_MONOTONIC, 0, UINTPTR_MAX - 3, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestNanosleep32(&Frame, UINTPTR_MAX - 3, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, 0, UINTPTR_MAX - 3, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(RefreshCalls == 6);

  // Negative 32-bit timespec fields fail with -EINVAL without refresh.
  struct {
    std::int32_t Seconds;
    std::int32_t Nanoseconds;
  } NegSec32 {.Seconds = -1, .Nanoseconds = 0};
  assert(WafexGuestNanosleep32(&Frame, reinterpret_cast<std::uintptr_t>(&NegSec32), 0) == static_cast<std::uint64_t>(-EINVAL));
  assert(WafexGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, 0, reinterpret_cast<std::uintptr_t>(&NegSec32), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(RefreshCalls == 6);

  // TIMER_ABSTIME ignores wraparound GuestRemaining and still succeeds.
  assert(WafexGuestClockNanosleep(&Frame, CLOCK_MONOTONIC, TIMER_ABSTIME, reinterpret_cast<std::uintptr_t>(&ZeroReq),
                                    UINTPTR_MAX - 3) == 0);
  assert(WafexGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, TIMER_ABSTIME, reinterpret_cast<std::uintptr_t>(&ZeroReq32),
                                      UINTPTR_MAX - 3) == 0);
  assert(RefreshCalls == 8);

  // Relative 0-duration sleep with valid GuestRemaining succeeds without clobbering.
  timespec Rem64 {.tv_sec = 7, .tv_nsec = 9};
  struct {
    std::int32_t Seconds;
    std::int32_t Nanoseconds;
  } Rem32 {.Seconds = 7, .Nanoseconds = 9};
  assert(WafexGuestNanosleep(&Frame, reinterpret_cast<std::uintptr_t>(&ZeroReq), reinterpret_cast<std::uintptr_t>(&Rem64)) == 0);
  assert(WafexGuestNanosleep32(&Frame, reinterpret_cast<std::uintptr_t>(&ZeroReq32), reinterpret_cast<std::uintptr_t>(&Rem32)) == 0);
  assert(Rem64.tv_sec == 7 && Rem64.tv_nsec == 9);
  assert(Rem32.Seconds == 7 && Rem32.Nanoseconds == 9);
  assert(RefreshCalls == 10);

  // Invalid Flags (~TIMER_ABSTIME) and invalid Clock fail with -EINVAL without refresh.
  assert(WafexGuestClockNanosleep(&Frame, CLOCK_MONOTONIC, 0x2, reinterpret_cast<std::uintptr_t>(&ZeroReq), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(WafexGuestClockNanosleep32(&Frame, CLOCK_MONOTONIC, 0x2, reinterpret_cast<std::uintptr_t>(&ZeroReq32), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(WafexGuestClockNanosleep(&Frame, -1, 0, reinterpret_cast<std::uintptr_t>(&ZeroReq), 0) ==
         static_cast<std::uint64_t>(-EINVAL));
  assert(WafexGuestClockNanosleep32(&Frame, -1, 0, reinterpret_cast<std::uintptr_t>(&ZeroReq32), 0) ==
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

    const std::string TimeSrc = ReadText("Source/Tools/LinuxEmulation/GuestTime.cpp");
    assert(TimeSrc.find("ErrnoResult()") != std::string::npos);
    assert(TimeSrc.find("GuestPointerFits") != std::string::npos);

    const std::string ItimerSrc = ReadText("Source/Tools/LinuxEmulation/GuestIntervalTimer.cpp");
    assert(ItimerSrc.find("GuestRangeFits64") != std::string::npos);
    assert(ItimerSrc.find("GuestRangeFits32") != std::string::npos);
    assert(ItimerSrc.find("IsValidItimerWhich") != std::string::npos);
    assert(ItimerSrc.find("ErrnoResult()") != std::string::npos);

    const std::string PosixTimerSrc = ReadText("Source/Tools/LinuxEmulation/GuestPosixTimer.cpp");
    assert(PosixTimerSrc.find("Address != 0") != std::string::npos);
    assert(PosixTimerSrc.find("if (TimerID < 0)") != std::string::npos);
    assert(PosixTimerSrc.find("ErrnoResult()") != std::string::npos);

    // Verify ThunkArguments.cpp, UserPoll.cpp, WasmThunks.cpp, GuestTimerFD.cpp, and GuestThreadTID.cpp guards.
    const std::string ThunkArgsSrc = ReadText("Source/Tools/LinuxEmulation/ThunkArguments.cpp");
    assert(ThunkArgsSrc.find("Size64 > std::numeric_limits<uint64_t>::max() - Address") != std::string::npos);
    assert(ThunkArgsSrc.find("Offset > std::numeric_limits<uint64_t>::max() - GuestAddress") != std::string::npos);

    const std::string UserPollSrc = ReadText("Source/Interface/Core/Runtime/UserPoll.cpp");
    assert(UserPollSrc.find("WafexUserPollCheckpoint") != std::string::npos);

    const std::string WasmThunksSrc = ReadText("Source/Tools/LinuxEmulation/WasmThunks.cpp");
    assert(WasmThunksSrc.find("GuestPacket > std::numeric_limits<uint64_t>::max() - static_cast<uint64_t>(Size)") !=
           std::string::npos);

    const std::string TimerFDSrc = ReadText("Source/Tools/LinuxEmulation/GuestTimerFD.cpp");
    assert(TimerFDSrc.find("if (FD < 0) {\n    return ErrorResult(EBADF);\n  }") != std::string::npos);
    assert(TimerFDSrc.find("errno = 0;") != std::string::npos);

    const std::string ThreadTIDSrc = ReadText("Source/Tools/LinuxEmulation/GuestThreadTID.cpp");
    assert(ThreadTIDSrc.find("ThreadObject->Thread != Frame->Thread") != std::string::npos);
    assert(ThreadTIDSrc.find("sizeof(TID) > MaxAddress - GuestAddress") != std::string::npos);
  }


  // Behavioral checks for ThunkDirtyRunQueue (coalescing, partial-failure
  // notification preservation, re-entrancy safety, and noexcept OOM handling).
  {
    using FEX::HLE::ThunkDirtyRunQueue::BasicRunRecorder;
    using FEX::HLE::ThunkDirtyRunQueue::DispatchRuns;
    using FEX::HLE::ThunkDirtyRunQueue::Run;
    using FEX::HLE::ThunkDirtyRunQueue::RunRecorder;

    // 1. Contiguous dirty spans coalesce; clean spans and zero-len calls split/no-op.
    {
      std::array<std::uint8_t, 4 * 4096> Guest {};
      std::array<std::uint8_t, 4 * 4096> Host {};
      Guest[0] = 0x11;
      Guest[4096] = 0x22;
      Guest[3 * 4096] = 0x33;

      std::vector<Run> Cache;
      RunRecorder Rec {Cache};
      assert(Rec.DiffAndCopy(Guest.data(), Host.data(), 0, 4096));
      assert(Rec.DiffAndCopy(Guest.data() + 4096, Host.data(), 4096, 4096));
      assert(Rec.DiffAndCopy(Guest.data() + 2 * 4096, Host.data(), 2 * 4096, 4096));
      assert(Rec.DiffAndCopy(Guest.data() + 3 * 4096, Host.data(), 3 * 4096, 4096));
      assert(Rec.DiffAndCopy(Guest.data(), Host.data(), 0, 0));

      std::vector<Run> Seen;
      DispatchRuns(Cache, [&](std::size_t Off, std::size_t Len) noexcept { Seen.emplace_back(Off, Len); });
      assert(Cache.empty());
      assert(Seen.size() == 2);
      assert(Seen[0] == (Run {0, 8192}));
      assert(Seen[1] == (Run {3 * 4096, 4096}));
      assert(Host == Guest);
    }

    // 2. Non-contiguous Pos without an explicit Break() must start a new run.
    {
      std::array<std::uint8_t, 3 * 4096> Guest {};
      std::array<std::uint8_t, 3 * 4096> Host {};
      Guest[0] = 0xAA;
      Guest[2 * 4096] = 0xBB;

      std::vector<Run> Cache;
      RunRecorder Rec {Cache};
      assert(Rec.DiffAndCopy(Guest.data(), Host.data(), 0, 4096));
      assert(Rec.DiffAndCopy(Guest.data() + 2 * 4096, Host.data(), 2 * 4096, 4096));

      std::vector<Run> Seen;
      DispatchRuns(Cache, [&](std::size_t Off, std::size_t Len) noexcept { Seen.emplace_back(Off, Len); });
      assert(Seen.size() == 2);
      assert(Seen[0] == (Run {0, 4096}));
      assert(Seen[1] == (Run {2 * 4096, 4096}));
    }

    // 3. Partial failure after copying page 0 must still notify page 0 and
    // leave page 1 untouched so retry notifies only page 1.
    {
      std::array<std::uint8_t, 2 * 4096> Guest {};
      std::array<std::uint8_t, 2 * 4096> Host {};
      Guest[10] = 0x5A;
      Guest[4096 + 10] = 0xA5;

      std::vector<Run> Cache;
      std::vector<Run> FirstSeen;
      {
        RunRecorder Rec {Cache};
        assert(Rec.DiffAndCopy(Guest.data(), Host.data(), 0, 4096));
        Rec.Break();
      }
      DispatchRuns(Cache, [&](std::size_t Off, std::size_t Len) noexcept { FirstSeen.emplace_back(Off, Len); });
      assert(FirstSeen.size() == 1 && FirstSeen[0] == (Run {0, 4096}));
      assert(Host[10] == 0x5A);
      assert(Host[4096 + 10] == 0x00);

      std::vector<Run> RetrySeen;
      {
        RunRecorder Rec {Cache};
        assert(Rec.DiffAndCopy(Guest.data(), Host.data(), 0, 4096));
        assert(Rec.DiffAndCopy(Guest.data() + 4096, Host.data(), 4096, 4096));
      }
      DispatchRuns(Cache, [&](std::size_t Off, std::size_t Len) noexcept { RetrySeen.emplace_back(Off, Len); });
      assert(RetrySeen.size() == 1 && RetrySeen[0] == (Run {4096, 4096}));
      assert(Host == Guest);
    }

    // 4. Re-entering DispatchRuns with the same Cache during callback must not
    // invalidate or clobber the outer call's run list.
    {
      std::vector<Run> SharedCache;
      SharedCache.emplace_back(0, 4096);
      SharedCache.emplace_back(8192, 4096);
      std::vector<Run> OuterSeen;
      std::vector<Run> InnerSeen;
      bool Reentered = false;
      DispatchRuns(SharedCache, [&](std::size_t Off, std::size_t Len) noexcept {
        OuterSeen.emplace_back(Off, Len);
        if (!Reentered) {
          Reentered = true;
          RunRecorder InnerRec {SharedCache};
          for (std::size_t i = 0; i < 64; ++i) {
            std::uint8_t Src = static_cast<std::uint8_t>(i + 1);
            std::uint8_t Dst = 0;
            assert(InnerRec.DiffAndCopy(&Src, &Dst, 0, 1));
            InnerRec.Break();
          }
          DispatchRuns(SharedCache, [&](std::size_t IOff, std::size_t ILen) noexcept { InnerSeen.emplace_back(IOff, ILen); });
        }
      });
      assert(OuterSeen.size() == 2);
      assert(OuterSeen[0] == (Run {0, 4096}));
      assert(OuterSeen[1] == (Run {8192, 4096}));
      assert(InnerSeen.size() == 64);
      assert(SharedCache.empty());
    }

    // 5. OOM while recording a new run returns false (no terminate), leaves
    // HostBytes unmodified for the failing span, and preserves prior runs.
    {
      TestAllocBudget Budget {.Remaining = 1};
      using FailingVec = std::vector<Run, TestFailingAllocator<Run>>;
      FailingVec Runs {TestFailingAllocator<Run> {&Budget}};
      std::array<std::uint8_t, 3 * 16> Guest {};
      std::array<std::uint8_t, 3 * 16> Host {};
      Guest[0] = 0x12;
      Guest[32] = 0x34;

      BasicRunRecorder<FailingVec> Rec {Runs};
      assert(Rec.DiffAndCopy(Guest.data(), Host.data(), 0, 16));
      assert(Host[0] == 0x12);
      assert(Rec.DiffAndCopy(Guest.data() + 16, Host.data(), 16, 16));
      // Second distinct run triggers vector growth beyond initial capacity=1.
      assert(!Rec.DiffAndCopy(Guest.data() + 32, Host.data(), 32, 16));
      assert(Host[32] == 0x00);
      assert(Runs.size() == 1);
      assert(Runs[0] == (Run {0, 16}));
    }
  }

  return 0;
}
