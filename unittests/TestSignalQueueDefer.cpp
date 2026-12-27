// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/SignalMaskCache.h"
#include "Tools/LinuxEmulation/SignalFrameValidation.h"
#include "Tools/LinuxEmulation/SignalQueueOrdering.h"
#include "Tools/LinuxEmulation/SignalSyscallDecision.h"

#include <cerrno>
#include <cstdio>
#include <limits>
#include <vector>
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
      const std::string Path = TestFile.substr(0, Pos) + "Source/Tools/LinuxEmulation/SignalQueue.cpp";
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
        Ok &= Expect(Src.find("WafexApplyHostSignalMaskIfChanged") != std::string::npos,
                     "SignalQueue.cpp exposes WafexApplyHostSignalMaskIfChanged");
        Ok &= Expect(Src.find("WafexInvalidateHostSignalMaskCache") != std::string::npos,
                     "SignalQueue.cpp invalidates host signal mask cache on kernel-frame/default mask change");
        Ok &= Expect(Src.find("WafexNoteAppliedHostSignalMask(ResumeHostMask)") != std::string::npos,
                     "SignalQueue.cpp notes ResumeHostMask on deferred kernel-frame return instead of invalidating");
        Ok &= Expect(Src.find("WafexFlushDeferredHostSignalMask") != std::string::npos,
                     "SignalQueue.cpp exposes WafexFlushDeferredHostSignalMask");
        Ok &= Expect(Src.find("WAFEX_TRACE_SIGMASK") != std::string::npos,
                     "SignalQueue.cpp gates diagnostic trace on WAFEX_TRACE_SIGMASK");
        Ok &= Expect(Src.find("Deferred.size() >= Deferred.capacity()") != std::string::npos,
                     "SignalQueue checks pre-reserved deferred capacity");
        Ok &= Expect(Src.find("Signal <= 0 ||\n      Signal > static_cast<int>(MAX_SIGNALS)") != std::string::npos,
                     "SignalQueue validates signal bounds");
        Ok &= Expect(Src.find("std::malloc") == std::string::npos,
                     "SignalQueue has no std::malloc");
      }

      const char* const FlushBoundaryFiles[] = {
        "Source/Tools/LinuxEmulation/GuestFork.cpp",
        "Source/Tools/LinuxEmulation/GuestSignalWait.cpp",
        "Source/Tools/LinuxEmulation/GuestPoll.cpp",
        "Source/Tools/LinuxEmulation/GuestPselect.cpp",
        "Source/Tools/LinuxEmulation/GuestSelect.cpp",
        "Source/Tools/LinuxEmulation/GuestEpollWait.cpp",
        "Source/Tools/LinuxEmulation/GuestWait.cpp",
        "Source/Tools/LinuxEmulation/GuestWaitID.cpp",
        "Source/Tools/LinuxEmulation/GuestFutex.cpp",
      };
      for (const char* RelPath : FlushBoundaryFiles) {
        const std::string FilePath = TestFile.substr(0, Pos) + RelPath;
        FILE* BoundaryFP = std::fopen(FilePath.c_str(), "rb");
        Ok &= Expect(BoundaryFP != nullptr, RelPath);
        if (BoundaryFP != nullptr) {
          std::string BoundarySrc;
          char Buf[4096];
          while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), BoundaryFP)) {
            BoundarySrc.append(Buf, N);
          }
          std::fclose(BoundaryFP);
          Ok &= Expect(BoundarySrc.find("WafexFlushDeferredHostSignalMask") != std::string::npos,
                       RelPath);
          Ok &= Expect(BoundarySrc.find("defined(ARCHITECTURE_wasm64)") != std::string::npos,
                       RelPath);
        }
      }

      // SignalDelivery.cpp HostSignalMaskScope invalidates on entry and notes EntryMask on exit.
      {
        const std::string DeliveryPath = TestFile.substr(0, Pos) + "Source/Tools/LinuxEmulation/SignalDelivery.cpp";
        FILE* DeliveryFP = std::fopen(DeliveryPath.c_str(), "rb");
        Ok &= Expect(DeliveryFP != nullptr, "open SignalDelivery.cpp");
        if (DeliveryFP != nullptr) {
          std::string DeliverySrc;
          char Buf[4096];
          while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), DeliveryFP)) {
            DeliverySrc.append(Buf, N);
          }
          std::fclose(DeliveryFP);
          Ok &= Expect(DeliverySrc.find("WafexInvalidateHostSignalMaskCache();") != std::string::npos,
                       "SignalDelivery.cpp HostSignalMaskScope invalidates cache on entry");
          Ok &= Expect(DeliverySrc.find("WafexNoteAppliedHostSignalMask(EntryMask);") != std::string::npos,
                       "SignalDelivery.cpp HostSignalMaskScope notes EntryMask on exit");
          Ok &= Expect(DeliverySrc.find("WafexNoteAppliedHostSignalMask(Mask);") != std::string::npos,
                       "SignalDelivery.cpp HostSignalMaskScope::Set notes Mask for guest handler execution");
        }
      }

      // SignalTLS.cpp ScopedHostSignalMask invalidates on entry and notes OriginalMask on exit.
      {
        const std::string TLSPath = TestFile.substr(0, Pos) + "Source/Tools/LinuxEmulation/SignalTLS.cpp";
        FILE* TLSFP = std::fopen(TLSPath.c_str(), "rb");
        Ok &= Expect(TLSFP != nullptr, "open SignalTLS.cpp");
        if (TLSFP != nullptr) {
          std::string TLSSrc;
          char Buf[4096];
          while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), TLSFP)) {
            TLSSrc.append(Buf, N);
          }
          std::fclose(TLSFP);
          Ok &= Expect(TLSSrc.find("WafexInvalidateHostSignalMaskCache();") != std::string::npos,
                       "SignalTLS.cpp ScopedHostSignalMask invalidates cache on entry");
          Ok &= Expect(TLSSrc.find("WafexNoteAppliedHostSignalMask(OriginalMask);") != std::string::npos,
                       "SignalTLS.cpp ScopedHostSignalMask notes OriginalMask on exit");
        }
      }

      // SignalFault.cpp invalidates on BlockHostSignalsAndGetMask and notes Mask on ApplyHostSignalMask.
      {
        const std::string FaultPath = TestFile.substr(0, Pos) + "Source/Tools/LinuxEmulation/SignalFault.cpp";
        FILE* FaultFP = std::fopen(FaultPath.c_str(), "rb");
        Ok &= Expect(FaultFP != nullptr, "open SignalFault.cpp");
        if (FaultFP != nullptr) {
          std::string FaultSrc;
          char Buf[4096];
          while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), FaultFP)) {
            FaultSrc.append(Buf, N);
          }
          std::fclose(FaultFP);
          Ok &= Expect(FaultSrc.find("WafexInvalidateHostSignalMaskCache();") != std::string::npos,
                       "SignalFault.cpp BlockHostSignalsAndGetMask invalidates cache on entry");
          Ok &= Expect(FaultSrc.find("WafexNoteAppliedHostSignalMask(Mask);") != std::string::npos,
                       "SignalFault.cpp ApplyHostSignalMask notes Mask on exit");
        }
      }

      // GuestFork.cpp SetSignalMask invalidates when capturing PreviousMask and notes Mask on restore.
      {
        const std::string ForkPath = TestFile.substr(0, Pos) + "Source/Tools/LinuxEmulation/GuestFork.cpp";
        FILE* ForkFP = std::fopen(ForkPath.c_str(), "rb");
        Ok &= Expect(ForkFP != nullptr, "open GuestFork.cpp");
        if (ForkFP != nullptr) {
          std::string ForkSrc;
          char Buf[4096];
          while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), ForkFP)) {
            ForkSrc.append(Buf, N);
          }
          std::fclose(ForkFP);
          Ok &= Expect(ForkSrc.find("WafexInvalidateHostSignalMaskCache();") != std::string::npos,
                       "GuestFork.cpp SetSignalMask invalidates cache when blocking");
          Ok &= Expect(ForkSrc.find("WafexNoteAppliedHostSignalMask(Mask);") != std::string::npos,
                       "GuestFork.cpp SetSignalMask notes restored Mask");
        }
      }
    }
  }

  // SignalMaskCache lazy user-space async signal masking state machine.
  {
    FEX::HLE::SignalMaskCache Cache {};
    constexpr std::uint64_t kUsr1 = std::uint64_t {1} << (10 - 1);
    constexpr std::uint64_t kUsr2 = std::uint64_t {1} << (12 - 1);
    constexpr std::uint64_t kTerm = std::uint64_t {1} << (15 - 1);

    // 1. Uninitialized cache must apply in kernel even if all bits are in InstalledHostHandlerMask.
    Ok &= Expect(Cache.ShouldApplyLazy(kUsr1, kUsr1 | kUsr2),
                 "uninitialized SignalMaskCache requires kernel apply");
    Ok &= Expect(!Cache.HasDeferredHostMask,
                 "uninitialized SignalMaskCache does not mark deferred before apply");

    Cache.NoteApplied(kUsr1);
    Ok &= Expect(Cache.AppliedHostMask.has_value() && *Cache.AppliedHostMask == kUsr1,
                 "NoteApplied initializes AppliedHostMask");
    Ok &= Expect(!Cache.HasDeferredHostMask,
                 "NoteApplied clears HasDeferredHostMask");

    // 2. Identical mask skips kernel and clears deferred flag.
    Ok &= Expect(!Cache.ShouldApplyLazy(kUsr1, kUsr1 | kUsr2),
                 "identical mask skips kernel apply");
    Ok &= Expect(!Cache.HasDeferredHostMask,
                 "identical mask keeps HasDeferredHostMask=false");

    // 3. Differing bits all covered by InstalledHostHandlerMask -> skip kernel & record deferred mask.
    Ok &= Expect(!Cache.ShouldApplyLazy(kUsr1 | kUsr2, kUsr1 | kUsr2),
                 "lazy mask with covered diff skips kernel apply");
    Ok &= Expect(Cache.HasDeferredHostMask && Cache.DesiredHostMask == (kUsr1 | kUsr2),
                 "lazy mask records DesiredHostMask and HasDeferredHostMask=true");
    Ok &= Expect(Cache.AppliedHostMask.has_value() && *Cache.AppliedHostMask == kUsr1,
                 "lazy mask leaves AppliedHostMask at kernel-applied mask");

    // 4. FlushDeferred returns DesiredHostMask when HasDeferredHostMask is true.
    const auto FlushVal = Cache.TakeDeferredMaskToFlush();
    Ok &= Expect(FlushVal.has_value() && *FlushVal == (kUsr1 | kUsr2),
                 "TakeDeferredMaskToFlush returns deferred DesiredHostMask");
    Cache.NoteApplied(*FlushVal);
    Ok &= Expect(!Cache.HasDeferredHostMask,
                 "NoteApplied after flush clears HasDeferredHostMask");
    Ok &= Expect(!Cache.TakeDeferredMaskToFlush().has_value(),
                 "TakeDeferredMaskToFlush is no-op when clean");

    // 5. Differing bit NOT in InstalledHostHandlerMask -> must apply in kernel immediately.
    Ok &= Expect(Cache.ShouldApplyLazy(kUsr1 | kUsr2 | kTerm, kUsr1 | kUsr2),
                 "uncovered diff bit forces kernel apply");

    // 6. Deferred mask toggled back to AppliedHostMask clears HasDeferredHostMask without flush.
    Cache.NoteApplied(kUsr1);
    Ok &= Expect(!Cache.ShouldApplyLazy(kUsr1 | kUsr2, kUsr1 | kUsr2),
                 "lazy mask sets deferred");
    Ok &= Expect(!Cache.ShouldApplyLazy(kUsr1, kUsr1 | kUsr2),
                 "reverting to AppliedHostMask skips kernel and clears deferred");
    Ok &= Expect(!Cache.HasDeferredHostMask && !Cache.TakeDeferredMaskToFlush().has_value(),
                 "reverting to AppliedHostMask clears HasDeferredHostMask");

    // 7. Invalidate resets AppliedHostMask, DesiredHostMask, and HasDeferredHostMask.
    Ok &= Expect(!Cache.ShouldApplyLazy(kUsr1 | kUsr2, kUsr1 | kUsr2),
                 "set deferred before Invalidate");
    Cache.Invalidate();
    Ok &= Expect(!Cache.AppliedHostMask.has_value() && !Cache.HasDeferredHostMask && Cache.DesiredHostMask == 0,
                 "Invalidate resets all SignalMaskCache state");

    // 8. SignalMaskCacheStats counters across strict, lazy-skip, flush, and uncovered bits.
    FEX::HLE::SignalMaskCacheStats Stats {};
    Ok &= Expect(Cache.ShouldApplyStrict(kUsr1, &Stats) && Stats.StrictAppliedCount == 1,
                 "ShouldApplyStrict increments StrictAppliedCount on miss");
    Cache.NoteApplied(kUsr1);
    Ok &= Expect(!Cache.ShouldApplyStrict(kUsr1, &Stats) && Stats.StrictAppliedCount == 1,
                 "ShouldApplyStrict does not increment StrictAppliedCount on hit");
    Ok &= Expect(!Cache.ShouldApplyLazy(kUsr1 | kUsr2, kUsr1 | kUsr2, &Stats) && Stats.LazySkippedCount == 1,
                 "ShouldApplyLazy increments LazySkippedCount on covered diff");
    const auto Flushed = Cache.TakeDeferredMaskToFlush(&Stats);
    Ok &= Expect(Flushed.has_value() && *Flushed == (kUsr1 | kUsr2) && Stats.FlushCount == 1,
                 "TakeDeferredMaskToFlush increments FlushCount");
    Cache.NoteApplied(*Flushed);
    Ok &= Expect(Cache.ShouldApplyLazy(kUsr1 | kUsr2 | kTerm, kUsr1 | kUsr2, &Stats) &&
                   Stats.LazyAppliedCount == 1 && Stats.UncoveredMaskBits == kTerm,
                 "ShouldApplyLazy increments LazyAppliedCount and records UncoveredMaskBits");

    // 9. Unblocking a kernel-blocked covered signal must apply immediately, while
    // blocking then unblocking back to AppliedHostMask takes 0 syscalls.
    Cache.NoteApplied(kUsr1 | kUsr2);
    Ok &= Expect(Cache.ShouldApplyLazy(kUsr2, kUsr1 | kUsr2, &Stats),
                 "unblocking kernel-blocked covered signal forces immediate kernel apply");
    Ok &= Expect(!Cache.HasDeferredHostMask,
                 "immediate unblock does not set HasDeferredHostMask");
    Cache.NoteApplied(kUsr2);
    Ok &= Expect(!Cache.ShouldApplyLazy(kUsr1 | kUsr2, kUsr1 | kUsr2, &Stats),
                 "blocking covered signal from unblocked kernel state is deferred (0 syscalls)");
    Ok &= Expect(Cache.HasDeferredHostMask,
                 "blocking covered signal marks HasDeferredHostMask=true");
    Ok &= Expect(!Cache.ShouldApplyLazy(kUsr2, kUsr1 | kUsr2, &Stats),
                 "unblocking back to AppliedHostMask stays 0 syscalls");
    Ok &= Expect(!Cache.HasDeferredHostMask,
                 "unblocking back to AppliedHostMask clears HasDeferredHostMask");

    // 10. Wine SIG_BLOCK -> SIG_SETMASK(old) 512-round-trip elision check:
    // Covered signals elide all 1024 ShouldApplyLazy calls (0 kernel rt_sigprocmask);
    // uncovered signals trigger UncoveredMaskBits + UnblockBits on each pair.
    FEX::HLE::SignalMaskCache WineCache {};
    FEX::HLE::SignalMaskCacheStats WineStats {};
    WineCache.NoteApplied(0);
    const std::uint64_t WineInstalled = kUsr1 | kUsr2;
    for (int Round = 0; Round < 512; ++Round) {
      Ok &= Expect(!WineCache.ShouldApplyLazy(kUsr1 | kUsr2, WineInstalled, &WineStats),
                   "Wine SIG_BLOCK covered signals elides kernel rt_sigprocmask");
      Ok &= Expect(!WineCache.ShouldApplyLazy(0, WineInstalled, &WineStats),
                   "Wine SIG_SETMASK(old) back to 0 elides kernel rt_sigprocmask");
    }
    Ok &= Expect(WineStats.LazySkippedCount == 1024 && WineStats.LazyAppliedCount == 0 &&
                   WineStats.UncoveredMaskBits == 0 && !WineCache.HasDeferredHostMask,
                 "Wine 512x covered SIG_BLOCK->SIG_SETMASK(old) incurs 0 host syscalls");

    // If a blocking boundary flushes the deferred mask before SIG_SETMASK(old),
    // SIG_SETMASK(old) sees UnblockBits != 0 and applies immediately.
    Ok &= Expect(!WineCache.ShouldApplyLazy(kUsr1, WineInstalled, &WineStats),
                 "Wine SIG_BLOCK before blocking boundary is deferred");
    const auto WineFlushed = WineCache.TakeDeferredMaskToFlush(&WineStats);
    Ok &= Expect(WineFlushed.has_value() && *WineFlushed == kUsr1 && WineStats.FlushCount == 1,
                 "blocking boundary flushes deferred Wine SIG_BLOCK mask");
    WineCache.NoteApplied(*WineFlushed);
    Ok &= Expect(WineCache.ShouldApplyLazy(0, WineInstalled, &WineStats) && WineStats.LazyAppliedCount == 1,
                 "Wine SIG_SETMASK(old) after flush unblocks kernel-blocked bit");

    // 11. Deferred kernel-frame return notes ResumeHostMask instead of invalidating,
    // so subsequent strict/lazy checks for the same mask incur 0 syscalls.
    FEX::HLE::SignalMaskCache KernelReturnCache {};
    FEX::HLE::SignalMaskCacheStats KernelReturnStats {};
    KernelReturnCache.NoteApplied(kUsr1);
    Ok &= Expect(!KernelReturnCache.ShouldApplyStrict(kUsr1, &KernelReturnStats) &&
                   KernelReturnStats.StrictAppliedCount == 0,
                 "post-kernel-return strict check for ResumeHostMask skips syscall");
    Ok &= Expect(!KernelReturnCache.ShouldApplyLazy(kUsr1, kUsr1 | kUsr2, &KernelReturnStats) &&
                   KernelReturnStats.LazyAppliedCount == 0 && KernelReturnStats.LazySkippedCount == 1,
                 "post-kernel-return lazy check for ResumeHostMask skips syscall");

    // 12. HostSignalMaskScope::Set notes HostMaskForHandler so guest signal handlers
    // that call sigprocmask with covered/identical masks incur 0 syscalls.
    FEX::HLE::SignalMaskCache HandlerScopeCache {};
    FEX::HLE::SignalMaskCacheStats HandlerScopeStats {};
    HandlerScopeCache.Invalidate();
    HandlerScopeCache.NoteApplied(kUsr1);
    Ok &= Expect(!HandlerScopeCache.ShouldApplyLazy(kUsr1 | kUsr2, kUsr1 | kUsr2, &HandlerScopeStats) &&
                   HandlerScopeStats.LazyAppliedCount == 0 && HandlerScopeStats.LazySkippedCount == 1,
                 "in-handler lazy sigprocmask after HostSignalMaskScope::Set skips syscall");
    Ok &= Expect(!HandlerScopeCache.ShouldApplyStrict(kUsr1, &HandlerScopeStats) &&
                   HandlerScopeStats.StrictAppliedCount == 0,
                 "in-handler strict sigprocmask back to HostMaskForHandler skips syscall");

    // 13. SignalTLS ScopedHostSignalMask warms SignalMaskCache with OriginalMask so
    // a new thread's initial sigprocmask calls incur 0 redundant syscalls.
    FEX::HLE::SignalMaskCache TLSCache {};
    FEX::HLE::SignalMaskCacheStats TLSStats {};
    TLSCache.Invalidate();
    TLSCache.NoteApplied(0);
    Ok &= Expect(!TLSCache.ShouldApplyStrict(0, &TLSStats) && TLSStats.StrictAppliedCount == 0,
                 "post-RegisterTLSState strict sigprocmask(OriginalMask) skips syscall");
    Ok &= Expect(!TLSCache.ShouldApplyLazy(kUsr1, kUsr1 | kUsr2, &TLSStats) &&
                   TLSStats.LazyAppliedCount == 0 && TLSStats.LazySkippedCount == 1,
                 "post-RegisterTLSState lazy sigprocmask for covered signal skips syscall");

    // 14. SignalFault ApplyHostSignalMask warms SignalMaskCache with restored Mask so
    // post-fault sigprocmask calls incur 0 redundant syscalls.
    FEX::HLE::SignalMaskCache FaultCache {};
    FEX::HLE::SignalMaskCacheStats FaultStats {};
    FaultCache.Invalidate();
    FaultCache.NoteApplied(kUsr1);
    Ok &= Expect(!FaultCache.ShouldApplyStrict(kUsr1, &FaultStats) && FaultStats.StrictAppliedCount == 0,
                 "post-SignalFault strict sigprocmask(Mask) skips syscall");
    Ok &= Expect(!FaultCache.ShouldApplyLazy(kUsr1 | kUsr2, kUsr1 | kUsr2, &FaultStats) &&
                   FaultStats.LazyAppliedCount == 0 && FaultStats.LazySkippedCount == 1,
                 "post-SignalFault lazy sigprocmask for covered signal skips syscall");

    // 15. GuestFork SetSignalMask warms SignalMaskCache with restored Mask on fork exit
    // so post-fork sigprocmask calls incur 0 redundant syscalls.
    FEX::HLE::SignalMaskCache ForkCache {};
    FEX::HLE::SignalMaskCacheStats ForkStats {};
    ForkCache.Invalidate();
    ForkCache.NoteApplied(kUsr1);
    Ok &= Expect(!ForkCache.ShouldApplyStrict(kUsr1, &ForkStats) && ForkStats.StrictAppliedCount == 0,
                 "post-GuestFork strict sigprocmask(Mask) skips syscall");
    Ok &= Expect(!ForkCache.ShouldApplyLazy(kUsr1 | kUsr2, kUsr1 | kUsr2, &ForkStats) &&
                   ForkStats.LazyAppliedCount == 0 && ForkStats.LazySkippedCount == 1,
                 "post-GuestFork lazy sigprocmask for covered signal skips syscall");

    // 16. GuestSignalWait FlushDeferredHostSignalMask drains deferred block masks
    // before rt_sigtimedwait while keeping subsequent covered sigprocmask calls cached.
    FEX::HLE::SignalMaskCache WaitCache {};
    FEX::HLE::SignalMaskCacheStats WaitStats {};
    WaitCache.NoteApplied(0);
    Ok &= Expect(!WaitCache.ShouldApplyLazy(kUsr1, kUsr1 | kUsr2, &WaitStats),
                 "pre-sigtimedwait covered SIG_BLOCK is deferred");
    const auto WaitFlushed = WaitCache.TakeDeferredMaskToFlush(&WaitStats);
    Ok &= Expect(WaitFlushed.has_value() && *WaitFlushed == kUsr1 && WaitStats.FlushCount == 1,
                 "sigtimedwait boundary flushes deferred mask");
    WaitCache.NoteApplied(*WaitFlushed);
    Ok &= Expect(!WaitCache.ShouldApplyLazy(kUsr1 | kUsr2, kUsr1 | kUsr2, &WaitStats) &&
                   WaitStats.LazyAppliedCount == 0 && WaitStats.LazySkippedCount == 2,
                 "post-sigtimedwait covered sigprocmask skips syscall");

    // 17. GuestSignalSend, GuestPidfdSignal, and GuestSignalAction32 enforce ValidateGuestBuffer
    // null/wraparound guards, errno hygiene, and _SyscallHandler/SignalDelegator null checks.
    const std::string TestFile(__FILE__);
    const std::size_t Pos = TestFile.rfind("unittests/");
    Ok &= Expect(Pos != std::string::npos, "locate unittests root for signal source checks");
    if (Pos != std::string::npos) {
      const std::string Root = TestFile.substr(0, Pos);
      const auto ReadFileStr = [](const std::string& Path) {
        FILE* FP = std::fopen(Path.c_str(), "rb");
        std::string Out;
        if (FP == nullptr) {
          return Out;
        }
        char Buf[4096];
        while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), FP)) {
          Out.append(Buf, N);
        }
        std::fclose(FP);
        return Out;
      };

      const std::string SendSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSignalSend.cpp");
      Ok &= Expect(SendSrc.find("!ValidateGuestBuffer(GuestInfo, sizeof(Info))") != std::string::npos &&
                     SendSrc.find("!ValidateGuestBuffer(GuestInfo, sizeof(GuestInfo32))") != std::string::npos &&
                     SendSrc.find("errno = 0;") != std::string::npos &&
                     SendSrc.find("sysconf") == std::string::npos,
                   "GuestSignalSend validates GuestInfo bounds, clears errno, and avoids sysconf");

      const std::string PidfdSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestPidfdSignal.cpp");
      Ok &= Expect(PidfdSrc.find("ValidateGuestBuffer(GuestInfo, sizeof(Info))") != std::string::npos &&
                     PidfdSrc.find("ValidateGuestBuffer(GuestInfo, GuestInfo32.size())") != std::string::npos &&
                     PidfdSrc.find("sysconf") == std::string::npos,
                   "GuestPidfdSignal validates GuestInfo bounds and avoids sysconf");

      const std::string Action32Src = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSignalAction32.cpp");
      Ok &= Expect(Action32Src.find("!ValidateGuestBuffer(GuestActionAddress, InputBytes.size())") != std::string::npos &&
                     Action32Src.find("!ValidateGuestBuffer(GuestOldActionAddress, OutputBytes.size())") != std::string::npos &&
                     Action32Src.find("_SyscallHandler->GetSignalDelegator() == nullptr") != std::string::npos &&
                     Action32Src.find("sysconf") == std::string::npos,
                   "GuestSignalAction32 validates action buffers, SignalDelegator, and avoids sysconf");

      // 18. SignalDelivery, SignalQueue, and SignalStack enforce null/bounds guards.
      const std::string DeliverySrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SignalDelivery.cpp");
      Ok &= Expect(DeliverySrc.find("GuestUContextAddress == 0 || GuestUContextAddress > std::numeric_limits<uintptr_t>::max() - sizeof(FEXCore::x86_64::ucontext_t)") != std::string::npos &&
                     DeliverySrc.find("GuestFrameAddress == 0 || GuestFrameAddress > UINT32_MAX") != std::string::npos &&
                     DeliverySrc.find("if (ThreadObject == nullptr)") != std::string::npos,
                   "SignalDelivery validates ucontext/frame bounds and ThreadObject");

      const std::string QueueSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SignalQueue.cpp");
      Ok &= Expect(QueueSrc.find("if (Info == nullptr || Info->si_code <= SI_USER)") != std::string::npos &&
                     QueueSrc.find("if (FEX::HLE::_SyscallHandler != nullptr)") != std::string::npos,
                   "SignalQueue guards Info and _SyscallHandler pointers");

      const std::string StackSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SignalStack.cpp");
      Ok &= Expect(StackSrc.find("GuestContextAddress == 0 || GuestContextAddress > std::numeric_limits<uint64_t>::max() - Offset") != std::string::npos &&
                     StackSrc.find("if (Thread == nullptr)") != std::string::npos,
                   "SignalStack guards GuestContextAddress and Thread pointers");

      // 19. SignalFrame64, SignalFrame32, and SignalXStateReturn enforce null/bounds/overflow guards.
      const std::string Frame64Src = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SignalFrame64.cpp");
      Ok &= Expect(Frame64Src.find("Layout->FrameStart == 0") != std::string::npos &&
                     Frame64Src.find("Layout->HostStackLocation > UINT64_MAX - sizeof(uint64_t)") != std::string::npos,
                   "SignalFrame64 guards FrameStart == 0 and HostStackLocation overflow");

      const std::string Frame32Src = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SignalFrame32.cpp");
      Ok &= Expect(Frame32Src.find("Layout->FrameStart == 0") != std::string::npos &&
                     Frame32Src.find("FPStateSize > GuestAddressLimit - Layout->FPStateLocation") != std::string::npos,
                   "SignalFrame32 guards FrameStart == 0 and FPStateSize bounds");

      const std::string XStateSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SignalXStateReturn.cpp");
      Ok &= Expect(XStateSrc.find("GuestFPStateAddress == 0 || GuestFPStateAddress > UINTPTR_MAX - LegacyFXStateSize") != std::string::npos &&
                     XStateSrc.find("MagicAddress > UINTPTR_MAX - sizeof(uint32_t)") != std::string::npos &&
                     XStateSrc.find("HeaderAddress > UINTPTR_MAX - sizeof(FEXCore::x86_64::xstate_header)") != std::string::npos &&
                     XStateSrc.find("GuestFPStateAddress == 0 || GuestFPStateAddress >= GuestAddressLimit32") != std::string::npos,
                   "SignalXStateReturn guards 64-bit and 32-bit FPState/Magic/Header address bounds");

      // 20. SignalHost, BorrowedSignalAction, BorrowedSignalMask, and BorrowedTaskIdentity guards.
      const std::string SignalHostSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SignalHost.cpp");
      Ok &= Expect(SignalHostSrc.find("errno = 0;") != std::string::npos,
                   "SignalHost clears errno before SYS_rt_sigaction");

      const std::string BorrowedActionSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/BorrowedSignalAction.cpp");
      Ok &= Expect(BorrowedActionSrc.find("GuestNew > std::numeric_limits<std::uintptr_t>::max() - sizeof(Next)") != std::string::npos &&
                     BorrowedActionSrc.find("GuestOld > std::numeric_limits<std::uintptr_t>::max() - sizeof(Old)") != std::string::npos,
                   "BorrowedSignalAction guards GuestNew and GuestOld against uintptr_t wraparound");

      const std::string BorrowedMaskSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/BorrowedSignalMask.cpp");
      Ok &= Expect(BorrowedMaskSrc.find("GuestSet > std::numeric_limits<std::uintptr_t>::max() - sizeof(Set)") != std::string::npos &&
                     BorrowedMaskSrc.find("GuestOldSet > std::numeric_limits<std::uintptr_t>::max() - sizeof(OldMask)") != std::string::npos,
                   "BorrowedSignalMask guards GuestSet and GuestOldSet against uintptr_t wraparound");

      const std::string BorrowedTaskSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/BorrowedTaskIdentity.cpp");
      Ok &= Expect(BorrowedTaskSrc.find("errno = 0;") != std::string::npos &&
                     BorrowedTaskSrc.find("static_cast<std::int32_t>(Arg0) < 0") != std::string::npos &&
                     BorrowedTaskSrc.find("Error != 0 ? Error : EIO") != std::string::npos,
                   "BorrowedTaskIdentity fast-fails negative FDs and enforces errno hygiene");

      // 21. SharedFile* and SignalControl/SignalTLS enforce errno hygiene and bounds guards.
      const std::string SharedCodeInvSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SharedFileCodeInvalidation.cpp");
      Ok &= Expect(SharedCodeInvSrc.find("const int SavedErrno = errno;") != std::string::npos &&
                     SharedCodeInvSrc.find("Length == 0") != std::string::npos,
                   "SharedFileCodeInvalidation preserves errno and fast-paths zero length");

      const std::string LeaseClientSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SharedFileLeaseClient.cpp");
      Ok &= Expect(LeaseClientSrc.find("const int SavedErrno = errno;") != std::string::npos &&
                     LeaseClientSrc.find("::getpid() != OwnerPID") != std::string::npos,
                   "SharedFileLeaseClient preserves errno on close and guards OwnerPID");

      const std::string LeaseConnSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SharedFileLeaseConnection.cpp");
      Ok &= Expect(LeaseConnSrc.find("const int SavedErrno = errno;") != std::string::npos,
                   "SharedFileLeaseConnection preserves errno on close");

      const std::string SignalControlSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SignalControl.cpp");
      Ok &= Expect(SignalControlSrc.find("HostErrnoRestore RestoreErrno;") != std::string::npos,
                   "SignalControl restores host errno across dispatch");

      const std::string SignalTLSSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SignalTLS.cpp");
      Ok &= Expect(SignalTLSSrc.find("errno = 0;\n  void* Mapping = FEXCore::Allocator::mmap") != std::string::npos &&
                     SignalTLSSrc.find("errno = 0;\n  if (::sigaltstack") != std::string::npos,
                   "SignalTLS clears errno before mmap and sigaltstack");

      // 22. GuestThreadTID / SignalTLS / GuestFork enforce single-owner TLS teardown invariants.
      const std::string ThreadTidSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestThreadTID.cpp");
      Ok &= Expect(ThreadTidSrc.find("ThreadObject->WasmExiting.store(true, std::memory_order_release)") != std::string::npos &&
                     ThreadTidSrc.find("->UninstallTLSState(") == std::string::npos &&
                     ThreadTidSrc.find(".UninstallTLSState(") == std::string::npos,
                   "GuestThreadTID::TryPrepareWasmThreadExit never calls UninstallTLSState directly");

      Ok &= Expect(SignalTLSSrc.find("Thread->SignalInfo.AltStackPtr == nullptr || Thread->SignalInfo.Delegator != this") != std::string::npos &&
                     SignalTLSSrc.find("Thread->SignalInfo.AltStackPtr = nullptr;\n  Thread->SignalInfo.Delegator = nullptr;") != std::string::npos,
                   "SignalTLS::UninstallTLSState guards double-uninstall and clears AltStackPtr/Delegator");

      const std::string GuestForkSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFork.cpp");
      const std::size_t RegPos = GuestForkSrc.find("Handler->RegisterTLSState(Child);");
      const std::size_t UninstPos = GuestForkSrc.find("Handler->UninstallTLSState(Child);");
      const std::size_t DestroyPos = GuestForkSrc.find("Handler->TM.DestroyThread(Child);");
      Ok &= Expect(RegPos != std::string::npos && UninstPos != std::string::npos && DestroyPos != std::string::npos &&
                     RegPos < UninstPos && UninstPos < DestroyPos,
                   "GuestFork pairs RegisterTLSState -> UninstallTLSState -> DestroyThread");

      // 23. SignalDelivery resets MXCSR to 0x1F80 and invalidates cached WasmFPControl
      //     on x86 signal-handler entry while saving the interrupted WasmFPControl.
      const std::size_t SaveFPCtlPos =
        DeliverySrc.find("const uint32_t SavedEntryWasmFPControl = Frame->WasmFPControl;");
      const std::size_t ResetMXCSRPos =
        DeliverySrc.find("Frame->State.mxcsr = 0x1F80;\n  Frame->WasmFPControl = 0;\n  Frame->State.FCW = 0x37F;");
      const std::size_t RestoreEntryFPCtlPos =
        DeliverySrc.find("Entry->WasmFPControl = SavedEntryWasmFPControl;");
      Ok &= Expect(SaveFPCtlPos != std::string::npos && ResetMXCSRPos != std::string::npos &&
                     RestoreEntryFPCtlPos != std::string::npos &&
                     SaveFPCtlPos < ResetMXCSRPos && ResetMXCSRPos < RestoreEntryFPCtlPos,
                   "SignalDelivery resets MXCSR/WasmFPControl on entry and preserves SavedEntryWasmFPControl");
    }
  }

  // Deferred signal queue FIFO ordering and duplicate pending-bit preservation.
  {
    struct QueueEntry {
      int Signal;
      int Value;
    };

    using FEX::HLE::DeferredSignalMaskBit;
    using FEX::HLE::HasDeferredSignal;
    using FEX::HLE::SelectNextUnblockedDeferredSignal;
    using FEX::HLE::ShouldClearPendingSignalBit;
    using FEX::HLE::SignalFrameRegion;
    using FEX::HLE::SignalFrameRangesOverlap;
    using FEX::HLE::ValidateSignalFrame64RegionsDisjoint;

    constexpr int kSigRTMin = 34;
    constexpr int kSigUsr1 = 10;
    constexpr int kSigUsr2 = 12;

    std::vector<QueueEntry> EmptyQueue;
    Ok &= Expect(SelectNextUnblockedDeferredSignal(EmptyQueue, 0) == 0,
                 "empty deferred queue returns size()");
    Ok &= Expect(!HasDeferredSignal(EmptyQueue, kSigRTMin),
                 "empty deferred queue does not contain SIGRTMIN");

    // Out-of-range signals must be skipped without shift UB and never clear bits.
    std::vector<QueueEntry> InvalidQueue {{.Signal = 0, .Value = 1}, {.Signal = -5, .Value = 2}, {.Signal = 65, .Value = 3}};
    Ok &= Expect(SelectNextUnblockedDeferredSignal(InvalidQueue, 0) == InvalidQueue.size(),
                 "out-of-range deferred signal numbers are skipped safely");
    Ok &= Expect(!ShouldClearPendingSignalBit(EmptyQueue, 0, 0),
                 "ShouldClearPendingSignalBit rejects signal 0");
    Ok &= Expect(!ShouldClearPendingSignalBit(EmptyQueue, 65, 0),
                 "ShouldClearPendingSignalBit rejects signal 65");

    // FIFO order for queued duplicate RT signals and distinct async signals.
    std::vector<QueueEntry> Queue {
      {.Signal = kSigUsr1, .Value = 10},
      {.Signal = kSigRTMin, .Value = 1},
      {.Signal = kSigUsr2, .Value = 20},
      {.Signal = kSigRTMin, .Value = 2},
    };
    const std::uint64_t Usr1Mask = DeferredSignalMaskBit(kSigUsr1);

    // SIGUSR1 is blocked at head: skip it and deliver SIGRTMIN(1), SIGUSR2(20), SIGRTMIN(2) in FIFO order.
    std::size_t Idx = SelectNextUnblockedDeferredSignal(Queue, Usr1Mask);
    Ok &= Expect(Idx == 1 && Queue[Idx].Signal == kSigRTMin && Queue[Idx].Value == 1,
                 "FIFO skips masked head and selects oldest SIGRTMIN (value 1)");
    Queue.erase(Queue.begin() + static_cast<std::ptrdiff_t>(Idx));
    Ok &= Expect(HasDeferredSignal(Queue, kSigRTMin),
                 "duplicate SIGRTMIN remains queued after popping first instance");
    Ok &= Expect(!ShouldClearPendingSignalBit(Queue, kSigRTMin, Usr1Mask),
                 "pending bit stays set while second SIGRTMIN remains deferred");

    Idx = SelectNextUnblockedDeferredSignal(Queue, Usr1Mask);
    Ok &= Expect(Idx == 1 && Queue[Idx].Signal == kSigUsr2 && Queue[Idx].Value == 20,
                 "FIFO selects SIGUSR2 next before later SIGRTMIN");
    Queue.erase(Queue.begin() + static_cast<std::ptrdiff_t>(Idx));
    Ok &= Expect(ShouldClearPendingSignalBit(Queue, kSigUsr2, Usr1Mask),
                 "pending bit clears when last unblocked SIGUSR2 is popped");

    Idx = SelectNextUnblockedDeferredSignal(Queue, Usr1Mask);
    Ok &= Expect(Idx == 1 && Queue[Idx].Signal == kSigRTMin && Queue[Idx].Value == 2,
                 "FIFO selects second SIGRTMIN (value 2) after SIGUSR2");
    Queue.erase(Queue.begin() + static_cast<std::ptrdiff_t>(Idx));
    Ok &= Expect(ShouldClearPendingSignalBit(Queue, kSigRTMin, Usr1Mask),
                 "pending bit clears when last unblocked SIGRTMIN is popped");

    // Only masked SIGUSR1 remains.
    Ok &= Expect(SelectNextUnblockedDeferredSignal(Queue, Usr1Mask) == Queue.size(),
                 "no unblocked signal remains when only masked SIGUSR1 is queued");
    Ok &= Expect(!ShouldClearPendingSignalBit(Queue, kSigUsr1, Usr1Mask),
                 "pending bit stays set while SIGUSR1 is blocked");
    Idx = SelectNextUnblockedDeferredSignal(Queue, 0);
    Ok &= Expect(Idx == 0 && Queue[Idx].Signal == kSigUsr1 && Queue[Idx].Value == 10,
                 "unmasking SIGUSR1 delivers deferred entry");
    Queue.erase(Queue.begin() + static_cast<std::ptrdiff_t>(Idx));
    Ok &= Expect(ShouldClearPendingSignalBit(Queue, kSigUsr1, 0),
                 "pending bit clears once final SIGUSR1 is popped unblocked");

    // Boundary check for signal 64 (high bit).
    std::vector<QueueEntry> HighBitQueue {{.Signal = 64, .Value = 99}};
    const std::uint64_t Bit64 = std::uint64_t {1} << 63;
    Ok &= Expect(SelectNextUnblockedDeferredSignal(HighBitQueue, Bit64) == 1,
                 "signal 64 respects high mask bit");
    Ok &= Expect(SelectNextUnblockedDeferredSignal(HighBitQueue, 0) == 0,
                 "signal 64 selectable when unmasked");

    // SignalFrame64 disjoint-region validation.
    Ok &= Expect(!SignalFrameRangesOverlap(SignalFrameRegion {0, 8}, SignalFrameRegion {8, 128}),
                 "adjacent touching signal frame regions do not overlap");
    Ok &= Expect(!SignalFrameRangesOverlap(SignalFrameRegion {100, 0}, SignalFrameRegion {90, 20}),
                 "zero-size region does not overlap");
    Ok &= Expect(SignalFrameRangesOverlap(SignalFrameRegion {0, 8}, SignalFrameRegion {7, 128}),
                 "1-byte overlap is detected");
    Ok &= Expect(SignalFrameRangesOverlap(SignalFrameRegion {100, 64}, SignalFrameRegion {110, 8}),
                 "contained region overlap is detected");
    Ok &= Expect(SignalFrameRangesOverlap(SignalFrameRegion {std::numeric_limits<std::size_t>::max() - 4, 4},
                                          SignalFrameRegion {std::numeric_limits<std::size_t>::max() - 1, 1}),
                 "overflow-safe overlap check handles SIZE_MAX boundary");
    Ok &= Expect(!SignalFrameRangesOverlap(SignalFrameRegion {std::numeric_limits<std::size_t>::max() - 8, 4},
                                           SignalFrameRegion {std::numeric_limits<std::size_t>::max() - 4, 4}),
                 "overflow-safe touching check handles SIZE_MAX boundary");

    // Realistic x86-64 frame layout: Restorer[0,8), UContext[8,976), SigInfo[976,1104), FPState[1152,1992), HostStack[1992,2000).
    Ok &= Expect(ValidateSignalFrame64RegionsDisjoint(0, 8, 968, 976, 128, 1152, 840, 1992),
                 "valid disjoint x86-64 signal frame layout passes");
    // All 10 pairwise overlap combinations must be rejected.
    Ok &= Expect(!ValidateSignalFrame64RegionsDisjoint(0, 7, 968, 976, 128, 1152, 840, 1992),
                 "Restorer/UContext overlap rejected");
    Ok &= Expect(!ValidateSignalFrame64RegionsDisjoint(976, 8, 968, 976, 128, 1152, 840, 1992),
                 "Restorer/SigInfo overlap rejected");
    Ok &= Expect(!ValidateSignalFrame64RegionsDisjoint(1152, 8, 968, 976, 128, 1152, 840, 1992),
                 "Restorer/FPState overlap rejected");
    Ok &= Expect(!ValidateSignalFrame64RegionsDisjoint(1992, 8, 968, 976, 128, 1152, 840, 1992),
                 "Restorer/HostStack overlap rejected");
    Ok &= Expect(!ValidateSignalFrame64RegionsDisjoint(0, 8, 969, 976, 128, 1152, 840, 1992),
                 "UContext/SigInfo overlap rejected");
    Ok &= Expect(!ValidateSignalFrame64RegionsDisjoint(0, 8, 1145, 976, 128, 1152, 840, 1992),
                 "UContext/FPState overlap rejected");
    Ok &= Expect(!ValidateSignalFrame64RegionsDisjoint(0, 8, 968, 976, 128, 1152, 840, 100),
                 "UContext/HostStack overlap rejected");
    Ok &= Expect(!ValidateSignalFrame64RegionsDisjoint(0, 8, 968, 1100, 128, 1152, 840, 1992),
                 "SigInfo/FPState overlap rejected");
    Ok &= Expect(!ValidateSignalFrame64RegionsDisjoint(0, 8, 968, 976, 128, 1152, 840, 1000),
                 "SigInfo/HostStack overlap rejected");
    Ok &= Expect(!ValidateSignalFrame64RegionsDisjoint(0, 8, 968, 976, 128, 1152, 841, 1992),
                 "FPState/HostStack overlap rejected");
  }

  if (!Ok) {
    return 1;
  }
  std::printf("TestSignalQueueDefer: all checks passed\n");
  return 0;
}
