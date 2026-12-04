// SPDX-License-Identifier: MIT
#include "FEXWasm/SignalSyscallDecision.h"

#include <cerrno>
#include <cstdio>
#include <limits>
#include <string>

namespace {
bool Expect(bool Condition, const char* Name) {
  if (!Condition) {
    std::fprintf(stderr, "FAIL: %s\n", Name);
    return false;
  }
  return true;
}
} // namespace

int main() {
  using FEX::HLE::ShouldDeferAsyncSignalDuringSyscall;
  using FEX::HLE::WasmSignals::RestartSyscall;
  using FEX::HLE::WasmSignals::SignalSyscallState;
  using FEX::HLE::WasmSignals::ValidSyscall;

  bool Ok = true;

  // Completed wait4/SYS_waitid or write (Result >= 0, no RestartSyscall):
  // async SIGCHLD/SIGPIPE arriving at syscall exit must be deferred so
  // SignalDelivery does not overwrite the completed syscall result with -EINTR.
  Ok &= Expect(ShouldDeferAsyncSignalDuringSyscall(true, true, false, false, 1, true,
                                                   SignalSyscallState {.Result = 0, .Flags = ValidSyscall}),
               "completed syscall (Result=0) defers async signal");
  Ok &= Expect(ShouldDeferAsyncSignalDuringSyscall(true, true, false, false, 1, true,
                                                   SignalSyscallState {.Result = 64, .Flags = ValidSyscall}),
               "completed syscall (Result=64) defers async signal");

  // Syscall with no valid kernel syscall frame (already returned to libc) while
  // WasmSyscallDepth != 0 must also defer.
  Ok &= Expect(ShouldDeferAsyncSignalDuringSyscall(true, true, false, false, 1, true,
                                                   SignalSyscallState {.Result = 0, .Flags = 0}),
               "in-flight HLE wrapper without ValidSyscall defers async signal");

  // Actually interrupted (-EINTR) or restartable syscall must NOT defer so the
  // signal handler runs immediately and cancels/restarts the kernel syscall.
  Ok &= Expect(!ShouldDeferAsyncSignalDuringSyscall(true, true, false, false, 1, true,
                                                    SignalSyscallState {.Result = -EINTR, .Flags = ValidSyscall}),
               "EINTR-interrupted syscall delivers immediately");
  Ok &= Expect(!ShouldDeferAsyncSignalDuringSyscall(true, true, false, false, 1, true,
                                                    SignalSyscallState {.Result = -512, .Flags = ValidSyscall | RestartSyscall}),
               "restartable syscall delivers immediately");

  // Guards: synchronous fault, no kernel frame, already MustDefer, GuestMasked,
  // SyscallDepth == 0, or unavailable snapshot do not trigger DeferInProgressSyscall.
  Ok &= Expect(!ShouldDeferAsyncSignalDuringSyscall(false, true, false, false, 1, true,
                                                    SignalSyscallState {.Result = 0, .Flags = ValidSyscall}),
               "synchronous fault does not use DeferInProgressSyscall");
  Ok &= Expect(!ShouldDeferAsyncSignalDuringSyscall(true, false, false, false, 1, true,
                                                    SignalSyscallState {.Result = 0, .Flags = ValidSyscall}),
               "missing kernel frame does not use DeferInProgressSyscall");
  Ok &= Expect(!ShouldDeferAsyncSignalDuringSyscall(true, true, true, false, 1, true,
                                                    SignalSyscallState {.Result = 0, .Flags = ValidSyscall}),
               "MustDefer already defers");
  Ok &= Expect(!ShouldDeferAsyncSignalDuringSyscall(true, true, false, true, 1, true,
                                                    SignalSyscallState {.Result = 0, .Flags = ValidSyscall}),
               "GuestMasked already defers");
  Ok &= Expect(!ShouldDeferAsyncSignalDuringSyscall(true, true, false, false, 0, true,
                                                    SignalSyscallState {.Result = 0, .Flags = ValidSyscall}),
               "SyscallDepth==0 does not defer");
  Ok &= Expect(!ShouldDeferAsyncSignalDuringSyscall(true, true, false, false, 1, false,
                                                    SignalSyscallState {.Result = 0, .Flags = ValidSyscall}),
               "unavailable snapshot does not defer");

  // Non-EINTR error results (e.g. -ENOENT from newfstatat) and nested syscall depths
  // must still defer async signals rather than overwriting completed errno with -EINTR.
  Ok &= Expect(ShouldDeferAsyncSignalDuringSyscall(true, true, false, false, 2, true,
                                                   SignalSyscallState {.Result = -ENOENT, .Flags = ValidSyscall}),
               "completed ENOENT syscall at depth 2 defers async signal");

  // MaskWasmHostSignals strips SIGKILL, SIGSTOP, and host-required signals while
  // preserving other guest-masked signals.
  constexpr std::uint64_t kKillBit = std::uint64_t {1} << (9 - 1);
  constexpr std::uint64_t kStopBit = std::uint64_t {1} << (19 - 1);
  constexpr std::uint64_t kSegvBit = std::uint64_t {1} << (11 - 1);
  constexpr std::uint64_t kUsr1Bit = std::uint64_t {1} << (10 - 1);
  Ok &= Expect(FEX::HLE::MaskWasmHostSignals(kKillBit | kStopBit | kSegvBit | kUsr1Bit, kSegvBit) == kUsr1Bit,
               "MaskWasmHostSignals strips SIGKILL, SIGSTOP, and required host signals");
  Ok &= Expect(FEX::HLE::MaskWasmHostSignals(0, kSegvBit) == 0,
               "MaskWasmHostSignals preserves empty guest mask");
  Ok &= Expect(FEX::HLE::MaskWasmHostSignals(kUsr1Bit, 0) == kUsr1Bit,
               "MaskWasmHostSignals preserves unrequired guest mask");
  Ok &= Expect(FEX::HLE::MaskWasmHostSignals(std::numeric_limits<std::uint64_t>::max(), kSegvBit) ==
                 (std::numeric_limits<std::uint64_t>::max() & ~(kKillBit | kStopBit | kSegvBit)),
               "MaskWasmHostSignals strips SIGKILL/SIGSTOP/required from full 64-bit mask");
  Ok &= Expect(FEX::HLE::MaskWasmHostSignals(std::numeric_limits<std::uint64_t>::max(),
                                             std::numeric_limits<std::uint64_t>::max()) == 0,
               "MaskWasmHostSignals returns 0 when all signals are required");

  // RestartSyscall / -EINTR flags without ValidSyscall must still defer;
  // ValidSyscall | RestartSyscall delivers immediately even with Result >= 0.
  Ok &= Expect(ShouldDeferAsyncSignalDuringSyscall(true, true, false, false, 1, true,
                                                   SignalSyscallState {.Result = -EINTR, .Flags = 0}),
               "-EINTR without ValidSyscall defers async signal");
  Ok &= Expect(ShouldDeferAsyncSignalDuringSyscall(true, true, false, false, 1, true,
                                                   SignalSyscallState {.Result = -512, .Flags = RestartSyscall}),
               "RestartSyscall without ValidSyscall defers async signal");
  Ok &= Expect(!ShouldDeferAsyncSignalDuringSyscall(true, true, false, false, 1, true,
                                                    SignalSyscallState {.Result = 0, .Flags = ValidSyscall | RestartSyscall}),
               "ValidSyscall | RestartSyscall with Result=0 delivers immediately");
  Ok &= Expect(ShouldDeferAsyncSignalDuringSyscall(true, true, false, false, 1, true,
                                                   SignalSyscallState {.Result = -512, .Flags = ValidSyscall}),
               "ValidSyscall with -512 and no RestartSyscall defers async signal");

  // SignalQueue.cpp retains pre-reserved capacity guard, signal bounds check, and zero mallocs.
  {
    std::string TestFile(__FILE__);
    const std::size_t Pos = TestFile.rfind("unittests/");
    Ok &= Expect(Pos != std::string::npos, "locate repo root from __FILE__");
    if (Pos != std::string::npos) {
      const std::string Path = TestFile.substr(0, Pos) + "Source/Interface/HLE/SignalQueue.cpp";
      FILE* FP = std::fopen(Path.c_str(), "rb");
      if (FP != nullptr) {
        std::string Src;
        char Buf[4096];
        while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), FP)) {
          Src.append(Buf, N);
        }
        std::fclose(FP);
        Ok &= Expect(Src.find("CachedAppliedHostSignalMask") != std::string::npos,
                     "SignalQueue.cpp defines thread-local CachedAppliedHostSignalMask");
        Ok &= Expect(Src.find("FEXWasmApplyHostSignalMaskIfChanged") != std::string::npos,
                     "SignalQueue.cpp exposes FEXWasmApplyHostSignalMaskIfChanged");
        Ok &= Expect(Src.find("FEXWasmInvalidateHostSignalMaskCache") != std::string::npos,
                     "SignalQueue.cpp invalidates host signal mask cache on kernel-frame/default mask change");
        Ok &= Expect(Src.find("Deferred.size() >= Deferred.capacity()") != std::string::npos,
                     "SignalQueue checks pre-reserved deferred capacity");
        Ok &= Expect(Src.find("Signal <= 0 ||\n      Signal > static_cast<int>(MAX_SIGNALS)") != std::string::npos,
                     "SignalQueue validates signal bounds");
        Ok &= Expect(Src.find("std::malloc") == std::string::npos,
                     "SignalQueue has no std::malloc");
      }
    }
  }

  if (!Ok) {
    return 1;
  }
  std::printf("TestSignalQueueDefer: all checks passed\n");
  return 0;
}
