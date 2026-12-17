// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestClockAdjustment.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
// Linux x86-64's struct timex wire ABI. Keep this independent from the
// compiler's libc struct timex and pass it directly to the raw syscall.
struct GuestTimexTimeval64 {
  std::int64_t Seconds;
  std::int64_t Microseconds;
};

struct GuestTimex64 {
  std::uint32_t Modes;
  std::uint32_t Padding0;
  std::int64_t Offset;
  std::int64_t Frequency;
  std::int64_t MaximumError;
  std::int64_t EstimatedError;
  std::int32_t Status;
  std::uint32_t Padding1;
  std::int64_t Constant;
  std::int64_t Precision;
  std::int64_t Tolerance;
  GuestTimexTimeval64 Time;
  std::int64_t Tick;
  std::int64_t PPSFrequency;
  std::int64_t Jitter;
  std::int32_t Shift;
  std::uint32_t Padding2;
  std::int64_t Stability;
  std::int64_t JitterCount;
  std::int64_t CalibrationCount;
  std::int64_t ErrorCount;
  std::int64_t StabilityCount;
  std::int32_t TAI;
  std::int32_t Reserved[11];
};

// Linux's old i386 timex wire ABI. The reserved words are part of the
// 128-byte guest object and are zeroed by put_old_timex32.
struct GuestTimexTimeval32 {
  std::int32_t Seconds;
  std::int32_t Microseconds;
};

struct GuestTimex32 {
  std::uint32_t Modes;
  std::int32_t Offset;
  std::int32_t Frequency;
  std::int32_t MaximumError;
  std::int32_t EstimatedError;
  std::int32_t Status;
  std::int32_t Constant;
  std::int32_t Precision;
  std::int32_t Tolerance;
  GuestTimexTimeval32 Time;
  std::int32_t Tick;
  std::int32_t PPSFrequency;
  std::int32_t Jitter;
  std::int32_t Shift;
  std::int32_t Stability;
  std::int32_t JitterCount;
  std::int32_t CalibrationCount;
  std::int32_t ErrorCount;
  std::int32_t StabilityCount;
  std::int32_t TAI;
  std::int32_t Reserved[11];
};

static_assert(sizeof(GuestTimexTimeval64) == 16);
static_assert(offsetof(GuestTimexTimeval64, Seconds) == 0);
static_assert(offsetof(GuestTimexTimeval64, Microseconds) == 8);
static_assert(sizeof(GuestTimex64) == 208);
static_assert(offsetof(GuestTimex64, Modes) == 0);
static_assert(offsetof(GuestTimex64, Padding0) == 4);
static_assert(offsetof(GuestTimex64, Offset) == 8);
static_assert(offsetof(GuestTimex64, Frequency) == 16);
static_assert(offsetof(GuestTimex64, MaximumError) == 24);
static_assert(offsetof(GuestTimex64, EstimatedError) == 32);
static_assert(offsetof(GuestTimex64, Status) == 40);
static_assert(offsetof(GuestTimex64, Padding1) == 44);
static_assert(offsetof(GuestTimex64, Constant) == 48);
static_assert(offsetof(GuestTimex64, Precision) == 56);
static_assert(offsetof(GuestTimex64, Tolerance) == 64);
static_assert(offsetof(GuestTimex64, Time) == 72);
static_assert(offsetof(GuestTimex64, Tick) == 88);
static_assert(offsetof(GuestTimex64, PPSFrequency) == 96);
static_assert(offsetof(GuestTimex64, Jitter) == 104);
static_assert(offsetof(GuestTimex64, Shift) == 112);
static_assert(offsetof(GuestTimex64, Padding2) == 116);
static_assert(offsetof(GuestTimex64, Stability) == 120);
static_assert(offsetof(GuestTimex64, JitterCount) == 128);
static_assert(offsetof(GuestTimex64, CalibrationCount) == 136);
static_assert(offsetof(GuestTimex64, ErrorCount) == 144);
static_assert(offsetof(GuestTimex64, StabilityCount) == 152);
static_assert(offsetof(GuestTimex64, TAI) == 160);
static_assert(offsetof(GuestTimex64, Reserved) == 164);

static_assert(sizeof(GuestTimexTimeval32) == 8);
static_assert(offsetof(GuestTimexTimeval32, Seconds) == 0);
static_assert(offsetof(GuestTimexTimeval32, Microseconds) == 4);
static_assert(sizeof(GuestTimex32) == 128);
static_assert(offsetof(GuestTimex32, Modes) == 0);
static_assert(offsetof(GuestTimex32, Offset) == 4);
static_assert(offsetof(GuestTimex32, Frequency) == 8);
static_assert(offsetof(GuestTimex32, MaximumError) == 12);
static_assert(offsetof(GuestTimex32, EstimatedError) == 16);
static_assert(offsetof(GuestTimex32, Status) == 20);
static_assert(offsetof(GuestTimex32, Constant) == 24);
static_assert(offsetof(GuestTimex32, Precision) == 28);
static_assert(offsetof(GuestTimex32, Tolerance) == 32);
static_assert(offsetof(GuestTimex32, Time) == 36);
static_assert(offsetof(GuestTimex32, Tick) == 44);
static_assert(offsetof(GuestTimex32, PPSFrequency) == 48);
static_assert(offsetof(GuestTimex32, Jitter) == 52);
static_assert(offsetof(GuestTimex32, Shift) == 56);
static_assert(offsetof(GuestTimex32, Stability) == 60);
static_assert(offsetof(GuestTimex32, JitterCount) == 64);
static_assert(offsetof(GuestTimex32, CalibrationCount) == 68);
static_assert(offsetof(GuestTimex32, ErrorCount) == 72);
static_assert(offsetof(GuestTimex32, StabilityCount) == 76);
static_assert(offsetof(GuestTimex32, TAI) == 80);
static_assert(offsetof(GuestTimex32, Reserved) == 84);

static_assert(sizeof(long) == sizeof(std::int64_t), "Wasm64 timex syscall needs 64-bit machine words");
static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 timex syscall needs 64-bit pointers");

constexpr long InvalidUserPointer = static_cast<long>(UINTPTR_MAX);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

void ExpandTimex32(const GuestTimex32& In, GuestTimex64& Out) noexcept {
  Out = {};
  Out.Modes = In.Modes;
  Out.Offset = In.Offset;
  Out.Frequency = In.Frequency;
  Out.MaximumError = In.MaximumError;
  Out.EstimatedError = In.EstimatedError;
  Out.Status = In.Status;
  Out.Constant = In.Constant;
  Out.Precision = In.Precision;
  Out.Tolerance = In.Tolerance;
  Out.Time.Seconds = In.Time.Seconds;
  Out.Time.Microseconds = In.Time.Microseconds;
  Out.Tick = In.Tick;
  Out.PPSFrequency = In.PPSFrequency;
  Out.Jitter = In.Jitter;
  Out.Shift = In.Shift;
  Out.Stability = In.Stability;
  Out.JitterCount = In.JitterCount;
  Out.CalibrationCount = In.CalibrationCount;
  Out.ErrorCount = In.ErrorCount;
  Out.StabilityCount = In.StabilityCount;
  // get_old_timex32 does not import tai or the reserved words.
}

std::int32_t TruncateToI32(std::int64_t Value) noexcept {
  return static_cast<std::int32_t>(static_cast<std::uint32_t>(Value));
}

void NarrowTimex32(const GuestTimex64& In, GuestTimex32& Out) noexcept {
  Out = {};
  Out.Modes = In.Modes;
  Out.Offset = TruncateToI32(In.Offset);
  Out.Frequency = TruncateToI32(In.Frequency);
  Out.MaximumError = TruncateToI32(In.MaximumError);
  Out.EstimatedError = TruncateToI32(In.EstimatedError);
  Out.Status = In.Status;
  Out.Constant = TruncateToI32(In.Constant);
  Out.Precision = TruncateToI32(In.Precision);
  Out.Tolerance = TruncateToI32(In.Tolerance);
  Out.Time.Seconds = TruncateToI32(In.Time.Seconds);
  Out.Time.Microseconds = TruncateToI32(In.Time.Microseconds);
  Out.Tick = TruncateToI32(In.Tick);
  Out.PPSFrequency = TruncateToI32(In.PPSFrequency);
  Out.Jitter = TruncateToI32(In.Jitter);
  Out.Shift = In.Shift;
  Out.Stability = TruncateToI32(In.Stability);
  Out.JitterCount = TruncateToI32(In.JitterCount);
  Out.CalibrationCount = TruncateToI32(In.CalibrationCount);
  Out.ErrorCount = TruncateToI32(In.ErrorCount);
  Out.StabilityCount = TruncateToI32(In.StabilityCount);
  Out.TAI = In.TAI;
  // put_old_timex32 clears the eleven reserved words.
}

std::uint64_t RunClockAdjustment(FEXCore::Core::CpuStateFrame* Frame, bool IsClockAdjtime, bool IsTimex32, std::int32_t ClockID,
                                 std::uint64_t GuestAddress) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  GuestTimex64 Timex {};
  GuestTimex32 Timex32 {};
  bool HasSnapshot = false;
  long HostTimex = 0;
  if (GuestAddress != 0) {
    const std::size_t CopySize = IsTimex32 ? sizeof(Timex32) : sizeof(Timex);
    if (GuestAddress <= UINTPTR_MAX - CopySize) {
      const auto* GuestPointer = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress));
      const int CopyResult =
        IsTimex32 ? Wasm64CopyFromUser(&Timex32, GuestPointer, sizeof(Timex32)) : Wasm64CopyFromUser(&Timex, GuestPointer, sizeof(Timex));
      if (CopyResult == 0) {
        if (IsTimex32) {
          ExpandTimex32(Timex32, Timex);
        }
        HostTimex = static_cast<long>(reinterpret_cast<std::uintptr_t>(&Timex));
        HasSnapshot = true;
      } else {
        // Let the kernel validate clock IDs and the user pointer in its normal
        // order. The all-ones address remains non-null but cannot be mapped.
        HostTimex = InvalidUserPointer;
      }
    } else {
      HostTimex = InvalidUserPointer;
    }
  }

  errno = 0;
  const long Result = IsClockAdjtime ? ::syscall(SYS_clock_adjtime, static_cast<long>(ClockID), HostTimex, 0L, 0L, 0L, 0L) :
                                       ::syscall(SYS_adjtimex, HostTimex, 0L, 0L, 0L, 0L, 0L);
  const bool HostFailed = Result == -1;
  const int HostError = HostFailed ? (errno == 0 ? EIO : errno) : 0;

  // adjtimex copies its structure back after do_adjtimex even on an operation
  // error. clock_adjtime copies back only for nonnegative TIME_* statuses.
  // A failed input snapshot must never be turned into copyout or success.
  const bool ShouldCopyOut = HasSnapshot && (!IsClockAdjtime || !HostFailed);
  if (ShouldCopyOut) {
    int CopyResult;
    if (IsTimex32) {
      NarrowTimex32(Timex, Timex32);
      CopyResult = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), &Timex32, sizeof(Timex32));
    } else {
      CopyResult = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), &Timex, sizeof(Timex));
    }
    if (CopyResult != 0) {
      return ErrorResult(EFAULT);
    }
  }

  if (HostFailed) {
    return ErrorResult(HostError);
  }
  return static_cast<std::uint64_t>(Result);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestClockAdjtime64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ClockID, std::uint64_t GuestTimex) {
  return RunClockAdjustment(Frame, true, false, ClockID, GuestTimex);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestAdjtimex64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestTimex) {
  return RunClockAdjustment(Frame, false, false, 0, GuestTimex);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestClockAdjtime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ClockID, std::uint64_t GuestTimex) {
  return RunClockAdjustment(Frame, true, true, ClockID, GuestTimex);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestAdjtimex32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestTimex) {
  return RunClockAdjustment(Frame, false, true, 0, GuestTimex);
}
