// SPDX-License-Identifier: MIT
#include "Interface/Core/Dispatcher/WasmDispatcher.h"
#include "Interface/Core/Runtime/FlattenedSignal.h"
#include "Interface/Core/FrameProfile.h"
#if defined(ARCHITECTURE_wasm64)
#include "Interface/Core/Runtime/FastSyscallContext.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Interface/Core/Dispatcher/ZygoteInProcExit.h"
#endif
#include "Interface/Core/Runtime/GuestMemory.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/GuestThreadSegments.h"
#include "Interface/Core/Helpers/InstructionFetch.h"
#include "Interface/Core/Runtime/MemorySignalDeferral.h"
#include "Interface/Core/TailCache.h"
#include "Interface/Core/Runtime/UserPoll.h"
#include "wafex/WafexLinuxHooks.h"
#include "Interface/Context/Context.h"
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
#include "Interface/Context/ContextRuntime.h"
#endif
#include "Interface/Core/CodeManager.h"
#include "Interface/Core/Dispatcher/ExitReason.h"
#include "Interface/Core/LookupCache.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/GuestArch.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <atomic>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <shared_mutex>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

extern "C" __attribute__((weak)) void WafexInstallThreadPool() noexcept;
extern "C" __attribute__((weak)) void WafexShutdownThreadPool() noexcept;
extern "C" __attribute__((weak)) bool WafexIsIdlePooledHostTID(std::int32_t TID) noexcept;
extern "C" __attribute__((weak)) bool WafexIsCurrentThreadPooledWorker() noexcept;
extern "C" __attribute__((weak)) int WafexHasSyscallUserDispatchEnabled() noexcept;
__attribute__((weak)) const std::atomic<std::uint32_t>* WafexGetSyscallUserDispatchFlagPtr() noexcept;
extern "C" __attribute__((weak)) const std::atomic<uint32_t>* WafexGetHasCustomGuestSignalHandlerPtr() noexcept;
extern "C" __attribute__((weak)) void WafexInvalidateFdModeCache(int FD) noexcept;
extern "C" __attribute__((weak)) void WafexClearFdModeCache() noexcept;
extern "C" __attribute__((weak)) uint32_t WafexGetFastNonRegularFdMode(FEXCore::Core::CpuStateFrame* Frame, int FD) noexcept;
__attribute__((weak)) std::atomic<uint32_t>* WafexGetFdModeCacheTable() noexcept;

namespace FEX::HLE {
__attribute__((weak)) bool TryResolveGuestRIPMapping(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestRIP,
                                                     char* OutName, std::size_t OutNameSize,
                                                     std::uint64_t* OutOffset, std::uint64_t* OutMapBase,
                                                     std::uint64_t* OutFileOffset) noexcept;
__attribute__((weak)) bool TryPrepareWasmThreadExit(FEXCore::Core::CpuStateFrame* Frame, int Status) noexcept;
extern "C" __attribute__((weak)) void WafexMaybeFinishPThreadExit(std::uint64_t StackTop) noexcept;
extern "C" FEX_DEFAULT_VISIBILITY void WafexPostStackPivot(std::uint64_t StackTop) noexcept {
  if (WafexMaybeFinishPThreadExit) {
    WafexMaybeFinishPThreadExit(StackTop);
  }
}

extern "C" FEX_DEFAULT_VISIBILITY void WafexResetDispatcherThreadState() noexcept;

namespace {
  std::atomic<WasmFlattenedSignalReturnHandler> FlattenedSignalReturnHandler {nullptr};

  void ResolveGuestRIPMappingOrUnknown(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestRIP,
                                       char* OutName, std::size_t OutNameSize,
                                       std::uint64_t* OutOffset, std::uint64_t* OutMapBase = nullptr,
                                       std::uint64_t* OutFileOffset = nullptr) noexcept {
    if (FEX::HLE::TryResolveGuestRIPMapping) {
      (void)FEX::HLE::TryResolveGuestRIPMapping(
        Frame, GuestRIP, OutName, OutNameSize, OutOffset, OutMapBase, OutFileOffset);
    }
  }
} // namespace

void RegisterWasmFlattenedSignalReturnHandler(WasmFlattenedSignalReturnHandler Handler) noexcept {
  FlattenedSignalReturnHandler.store(Handler, std::memory_order_release);
}
} // namespace FEX::HLE

namespace FEXCore::CPU {
namespace {
  enum class DispatchMode : uint8_t {
    Normal,
    Callback,
    SignalHandler,
  };

  struct TailDispatchState {
    Core::CpuStateFrame* Frame {};
    CodeManager* Manager {};
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
    GeneratedCodeTransport* Transport {};
#endif
    bool ProcessIs64Bit {};
    bool AllowFastSyscall {};
  };

  constinit thread_local TailDispatchState ActiveTailDispatch {};
  constinit thread_local WasmTailCache ThreadWasmTailCache {};
#if defined(ARCHITECTURE_wasm64)
  constinit thread_local WasmFastSyscallContext ThreadFastSyscallContext {};
#endif

  struct DeferredSignalExitState {
    bool Active {};
    Core::CpuStateFrame* Frame {};
    uint64_t Status {};
  };

  constinit thread_local DeferredSignalExitState DeferredWasmSignalExit {};

  class TailDispatchScope {
  public:
    explicit TailDispatchScope(TailDispatchState State)
      : Previous {ActiveTailDispatch} {
      ActiveTailDispatch = State;
    }

    ~TailDispatchScope() {
      ActiveTailDispatch = Previous;
    }

    TailDispatchScope(const TailDispatchScope&) = delete;
    TailDispatchScope& operator=(const TailDispatchScope&) = delete;

  private:
    TailDispatchState Previous;
  };

  std::atomic<uint32_t> WasmSpinThreadEntryLogs {0};

  bool IsWasmEnvFlagEnabled(const char* Name) noexcept {
    const char* Val = std::getenv(Name);
    return Val != nullptr && Val[0] != '\0' && std::strcmp(Val, "0") != 0 &&
           std::strcmp(Val, "false") != 0 && std::strcmp(Val, "FALSE") != 0;
  }

  bool IsWasmSpinTraceEnabled() {
    static const bool Enabled = IsWasmEnvFlagEnabled("WAFEX_TRACE_SPIN");
    return Enabled;
  }

  bool IsWasmMmapTraceAllEnabled() {
    static const bool Enabled = IsWasmEnvFlagEnabled("WAFEX_TRACE_MMAP_ALL");
    return Enabled;
  }

  void WriteSpinTraceLine(const char* Buf, int Len) {
    if (Len <= 0) {
      return;
    }
    const size_t Clamped = static_cast<size_t>(Len > 511 ? 511 : Len);
    const auto Ignored = ::write(STDERR_FILENO, Buf, Clamped);
    (void)Ignored;
  }

  long GetSpinTraceTid() {
    return static_cast<long>(::syscall(SYS_gettid));
  }

  uint64_t GetSpinTraceMonotonicMs() noexcept {
    struct timespec Ts {};
    if (::clock_gettime(CLOCK_MONOTONIC, &Ts) != 0) {
      return 0;
    }
    return static_cast<uint64_t>(Ts.tv_sec) * 1000ull +
           static_cast<uint64_t>(Ts.tv_nsec) / 1000000ull;
  }

  void ClassifyAndRecordProfileSyscall(WasmThreadFrameProfile& Prof, bool Is64BitMode, uint64_t SysNum,
                                       uint64_t ElapsedNs) noexcept {
    if (Is64BitMode) {
      switch (SysNum) {
      case 202: // futex
      case 449: // futex_waitv
      case 24:  // sched_yield
      case 35:  // nanosleep
      case 230: // clock_nanosleep
        Prof.SysFutexNs += ElapsedNs;
        ++Prof.SysFutexCount;
        return;
      case 0:   // read
      case 1:   // write
      case 7:   // poll
      case 19:  // readv
      case 20:  // writev
      case 23:  // select
      case 44:  // sendto
      case 45:  // recvfrom
      case 46:  // sendmsg
      case 47:  // recvmsg
      case 232: // epoll_wait
      case 270: // pselect6
      case 271: // ppoll
      case 281: // epoll_pwait
        Prof.SysIpcNs += ElapsedNs;
        ++Prof.SysIpcCount;
        return;
      default:
        Prof.SysOtherNs += ElapsedNs;
        ++Prof.SysOtherCount;
        return;
      }
    } else {
      switch (SysNum) {
      case 240: // futex
      case 422: // futex_time64
      case 449: // futex_waitv
      case 158: // sched_yield
      case 162: // nanosleep
      case 265: // clock_nanosleep
      case 407: // clock_nanosleep_time64
        Prof.SysFutexNs += ElapsedNs;
        ++Prof.SysFutexCount;
        return;
      case 3:   // read
      case 4:   // write
      case 102: // socketcall
      case 142: // _newselect
      case 145: // readv
      case 146: // writev
      case 168: // poll
      case 256: // epoll_wait
      case 308: // pselect6
      case 309: // ppoll
      case 319: // epoll_pwait
        Prof.SysIpcNs += ElapsedNs;
        ++Prof.SysIpcCount;
        return;
      default:
        Prof.SysOtherNs += ElapsedNs;
        ++Prof.SysOtherCount;
        return;
      }
    }
  }

  template<std::size_t BufferSize>
  void WriteFrameProfileLine(const char (&Buf)[BufferSize], int Len) noexcept {
    if (Len <= 0 || static_cast<std::size_t>(Len) >= BufferSize) {
      return;
    }
    const auto Ignored = ::write(STDERR_FILENO, Buf, static_cast<std::size_t>(Len));
    (void)Ignored;
  }

  void MaybeFlushFrameProfile(WasmThreadFrameProfile& Prof, uint64_t NowNs) noexcept {
    if (Prof.WindowStartNs == 0) {
      Prof.WindowStartNs = NowNs;
      return;
    }
    const uint64_t WallNs = NowNs >= Prof.WindowStartNs ? (NowNs - Prof.WindowStartNs) : 0ULL;
    if (WallNs < 3'000'000'000ULL || Prof.ReportsEmitted >= 150u) {
      return;
    }
    ++Prof.ReportsEmitted;
    const uint32_t WindowNum = Prof.ReportsEmitted;
    char Buf[1024];
    const int Len = std::snprintf(
      Buf, sizeof(Buf),
      "[fex-prof] tid=%ld window_n=%u wall_ms=%llu jit_ms=%llu thunk=%llu/%llu comp=%llu/%llu poll_ms=%llu futex=%llu/%llu ipc=%llu/%llu gui=%llu/%llu other=%llu/%llu iters=%llu tail_n=%llu mload_n=%llu mstore_n=%llu fault_n=%llu\n",
      GetSpinTraceTid(),
      WindowNum,
      static_cast<unsigned long long>(WallNs / 1'000'000ULL),
      static_cast<unsigned long long>(Prof.JitNs / 1'000'000ULL),
      static_cast<unsigned long long>(Prof.ThunkNs / 1'000'000ULL),
      static_cast<unsigned long long>(Prof.ThunkCount),
      static_cast<unsigned long long>(Prof.CompileNs / 1'000'000ULL),
      static_cast<unsigned long long>(Prof.CompileCount),
      static_cast<unsigned long long>(Prof.PollNs / 1'000'000ULL),
      static_cast<unsigned long long>(Prof.SysFutexNs / 1'000'000ULL),
      static_cast<unsigned long long>(Prof.SysFutexCount),
      static_cast<unsigned long long>(Prof.SysIpcNs / 1'000'000ULL),
      static_cast<unsigned long long>(Prof.SysIpcCount),
      static_cast<unsigned long long>(Prof.SysGuiNs / 1'000'000ULL),
      static_cast<unsigned long long>(Prof.SysGuiCount),
      static_cast<unsigned long long>(Prof.SysOtherNs / 1'000'000ULL),
      static_cast<unsigned long long>(Prof.SysOtherCount),
      static_cast<unsigned long long>(Prof.DispIters),
      static_cast<unsigned long long>(Prof.TailSlowCount),
      static_cast<unsigned long long>(Prof.MemSlowLoadCount),
      static_cast<unsigned long long>(Prof.MemSlowStoreCount),
      static_cast<unsigned long long>(Prof.FaultCount));
    WriteFrameProfileLine(Buf, Len);
    static constexpr const char* MemoryHelperNames[] = {
      "scalar_load", "vector_load", "scalar_store", "vector_store",
    };
    for (uint32_t Index = 0; Index < static_cast<uint32_t>(WasmMemoryHelperKind::Count); ++Index) {
      const auto& Helper = Prof.MemoryHelpers[Index];
      if (Helper.EntryCount == 0) {
        continue;
      }
      char MemBuf[512];
      const int MemLen = std::snprintf(
        MemBuf, sizeof(MemBuf),
        "[fex-prof-mem] tid=%ld window_n=%u sample_every_n=%llu op=%s entry_n=%llu fast_return_n=%llu slow_path_n=%llu fast_sample_n=%llu fast_sample_ns_sum=%llu slow_sample_n=%llu slow_sample_ns_sum=%llu\n",
        GetSpinTraceTid(),
        WindowNum,
        static_cast<unsigned long long>(WafexMemoryHelperSampleEvery),
        MemoryHelperNames[Index],
        static_cast<unsigned long long>(Helper.EntryCount),
        static_cast<unsigned long long>(Helper.FastReturnCount),
        static_cast<unsigned long long>(Helper.SlowPathCount),
        static_cast<unsigned long long>(Helper.FastPathSampleCount),
        static_cast<unsigned long long>(Helper.FastPathElapsedNs),
        static_cast<unsigned long long>(Helper.SlowPathSampleCount),
        static_cast<unsigned long long>(Helper.SlowPathElapsedNs));
      WriteFrameProfileLine(MemBuf, MemLen);
    }
    std::array<uint64_t, static_cast<std::size_t>(WasmMemoryHelperKind::Count)> MemoryHelperSampleSequences {};
    for (uint32_t Index = 0; Index < static_cast<uint32_t>(WasmMemoryHelperKind::Count); ++Index) {
      MemoryHelperSampleSequences[Index] = Prof.MemoryHelpers[Index].SampleSequence;
    }
    const uint32_t SavedReports = Prof.ReportsEmitted;
    Prof = {};
    Prof.ReportsEmitted = SavedReports;
    for (uint32_t Index = 0; Index < static_cast<uint32_t>(WasmMemoryHelperKind::Count); ++Index) {
      Prof.MemoryHelpers[Index].SampleSequence = MemoryHelperSampleSequences[Index];
    }
    Prof.WindowStartNs = NowNs;
  }

  uint64_t RunDispatchLoop(Context::ContextImpl* CTX, Core::CpuStateFrame* Frame, DispatchMode Mode) {
    if (!CTX || !Frame || !Frame->Thread) {
      ERROR_AND_DIE_FMT("Wasm dispatcher requires a valid context, frame, and thread");
    }

    auto* Thread = Frame->Thread;
    if (Thread->CTX != CTX || Thread->CurrentFrame != Frame) {
      ERROR_AND_DIE_FMT("Wasm dispatcher frame does not belong to the active thread");
    }

    WasmGuestExecutionScope GuestExecution {Frame};

    const uint32_t SignalHandlerDepth = Frame->WasmSignalHandlerDepth;
    const uint32_t SyscallDepth = Frame->WasmSyscallDepth;
    if (Mode == DispatchMode::SignalHandler && SignalHandlerDepth == 0) {
      ERROR_AND_DIE_FMT("Wasm signal-handler dispatch requires an active handler");
    }

#if defined(ARCHITECTURE_wasm64)
    const bool ReuseWorkerCodeCache =
      Mode == DispatchMode::Normal &&
      WafexIsCurrentThreadPooledWorker != nullptr &&
      WafexIsCurrentThreadPooledWorker();
    Context::ScopedWasmWorkerCodeCache WorkerCodeCacheScope {CTX, Thread, ReuseWorkerCodeCache};
#endif

    auto& Manager = CTX->GetWasmCodeManager(Thread);
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
    auto Transport = Context::RetainWasmCodeTransport(*CTX, Thread);
#else
    using BlockEntry = uint64_t (*)(Core::CpuStateFrame*);
#endif
    const bool TraceSpin = IsWasmSpinTraceEnabled();
    const bool ProfEnabled = WafexFrameProfileEnabled();
    uint64_t BlocksSinceSyscall = 0;
    uint64_t SyscallCount = 0;
    uint64_t StepCount = 0;
    uint64_t ContinueCount = 0;
    uint64_t SampleLastMs = TraceSpin ? GetSpinTraceMonotonicMs() : 0;
    uint64_t PrevRIP = 0;
    uint64_t Last32BitRIP = 0;
    uint64_t LastLow32RIP = 0;
    uint64_t SysHist[4] {0, 0, 0, 0};
    uint32_t SysHistIdx = 0;
    uint32_t SpinReports = 0;
    uint32_t SysSpinReports = 0;
    uint32_t SampleReports = 0;
    uint32_t SlowSysReports = 0;
    uint32_t ProbeBlocksLeft = 0;
    uint32_t ProbeReports = 0;
    uint32_t Probe64Seen = 0;
    uint32_t Probe32Seen = 0;
    uint64_t ProbeLow32[48] {};
    uint32_t ProbeLow32Count = 0;
    uint64_t ProbeSys32[4] {};
    uint32_t ProbeSys32Count = 0;
    uint64_t ConsecutiveMmapOps = 0;
    uint64_t NonMmapSyscalls = 0;
    uint64_t LargeProtNoneMmapCount = 0;
    uint32_t MmapTraceEmitted = 0;
    bool MmapTraceActive = false;
    bool ForceSingleStepOnce = false;
    if (TraceSpin && WasmSpinThreadEntryLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
      char Buf[256];
      const int Len = std::snprintf(Buf, sizeof(Buf), "[fex-thr] tid=%ld mode=%u start_rip=0x%llx rsp=0x%llx\n",
                                    GetSpinTraceTid(), static_cast<unsigned>(Mode),
                                    static_cast<unsigned long long>(Frame->State.rip),
                                    static_cast<unsigned long long>(Frame->State.gregs[FEXCore::X86State::REG_RSP]));
      WriteSpinTraceLine(Buf, Len);
    }
    for (;;) {
      // Every poll happens with guest state materialized and before compilation
      // or execution of another guest block. A stop returns through the owning
      // C++ controller rather than resuming the old guest RIP.
      if (DeferredWasmSignalExit.Active && DeferredWasmSignalExit.Frame == Frame) {
        if (Mode == DispatchMode::SignalHandler || Mode == DispatchMode::Callback) {
          return static_cast<uint64_t>(WasmExitReason::Stop);
        }
        if (Mode == DispatchMode::Normal && Frame->WasmSignalHandlerDepth == 0) {
          const bool Is64BitMode =
            FEX::HLE::WafexIs64BitCodeSegment(Frame, CTX->Config.Is64BitMode);
          const uint64_t ExitSyscallNumber = Is64BitMode ? 60 : 1;
          const uint64_t Status = DeferredWasmSignalExit.Status;
          DeferredWasmSignalExit = {};
          if (FEX::HLE::TryPrepareWasmThreadExit &&
              FEX::HLE::TryPrepareWasmThreadExit(Frame, static_cast<int>(Status))) {
            return static_cast<uint64_t>(WasmExitReason::Stop);
          }
          Frame->State.gregs[FEXCore::X86State::REG_RAX] = ExitSyscallNumber;
          Frame->State.gregs[Is64BitMode ? FEXCore::X86State::REG_RDI
                                         : FEXCore::X86State::REG_RBX] = Status;
          CTX->SyscallHandler->HandleSyscall(Frame);
#if defined(ARCHITECTURE_wasm64)
          if (Wafex::IsZygoteInProcessExitRequested()) {
            return static_cast<uint64_t>(WasmExitReason::Stop);
          }
#endif
        }
      }
      if (CTX->SignalDelegation && !CTX->SignalDelegation->CheckWasmPendingSignals(Thread)) {
        return static_cast<uint64_t>(WasmExitReason::Stop);
      }

      const uint64_t CurrentRIP =
        FEX::HLE::WafexNormalizeCodeSegmentRIP(Frame, CTX->Config.Is64BitMode, Frame->State.rip);
      Frame->State.rip = CurrentRIP;
      const bool CurIs64 = FEX::HLE::WafexIs64BitCodeSegment(Frame, CTX->Config.Is64BitMode);
      if (TraceSpin && !CurIs64) {
        Last32BitRIP = CurrentRIP;
        if (CurrentRIP < 0x70000000ull) {
          LastLow32RIP = CurrentRIP;
        }
      }
      if (TraceSpin && ProbeBlocksLeft > 0) {
        if (CurIs64) {
          ++Probe64Seen;
        } else {
          ++Probe32Seen;
          if (CurrentRIP < 0x70000000ull) {
            if (ProbeLow32Count < 48 && (ProbeLow32Count == 0 || ProbeLow32[ProbeLow32Count - 1] != CurrentRIP)) {
              ProbeLow32[ProbeLow32Count++] = CurrentRIP;
            }
          } else {
            if (ProbeSys32Count < 4 && (ProbeSys32Count == 0 || ProbeSys32[ProbeSys32Count - 1] != CurrentRIP)) {
              ProbeSys32[ProbeSys32Count++] = CurrentRIP;
            }
          }
        }
        --ProbeBlocksLeft;
        if (ProbeLow32Count >= 48 || ProbeBlocksLeft == 0) {
          char App0Name[64] {"none"};
          uint64_t App0Off = 0;
          if (ProbeLow32Count > 0) {
            FEX::HLE::ResolveGuestRIPMappingOrUnknown(
              Frame, ProbeLow32[0], App0Name, sizeof(App0Name), &App0Off);
          }
          char Sys0Name[64] {"none"};
          uint64_t Sys0Off = 0;
          if (ProbeSys32Count > 0) {
            FEX::HLE::ResolveGuestRIPMappingOrUnknown(
              Frame, ProbeSys32[0], Sys0Name, sizeof(Sys0Name), &Sys0Off);
          }
          const long Tid = GetSpinTraceTid();
          const uint32_t PrimaryEnd = std::min<uint32_t>(ProbeLow32Count, 16u);
          char ProbeBuf[512];
          int ProbeLen = std::snprintf(
            ProbeBuf, sizeof(ProbeBuf),
            "[fex-probe32] tid=%ld p64=%u p32=%u appn=%u app0=%s+0x%llx app=[",
            Tid, Probe64Seen, Probe32Seen, ProbeLow32Count,
            App0Name, static_cast<unsigned long long>(App0Off));
          for (uint32_t i = 0; i < PrimaryEnd && ProbeLen > 0 && static_cast<size_t>(ProbeLen) < sizeof(ProbeBuf); ++i) {
            const int N = std::snprintf(
              ProbeBuf + ProbeLen, sizeof(ProbeBuf) - static_cast<size_t>(ProbeLen),
              "%s0x%llx", i == 0 ? "" : ",", static_cast<unsigned long long>(ProbeLow32[i]));
            if (N > 0) {
              ProbeLen += N;
            }
          }
          if (ProbeLen > 0 && static_cast<size_t>(ProbeLen) < sizeof(ProbeBuf)) {
            const int N = std::snprintf(
              ProbeBuf + ProbeLen, sizeof(ProbeBuf) - static_cast<size_t>(ProbeLen),
              "] sysn=%u sys0=%s+0x%llx sys=[", ProbeSys32Count,
              Sys0Name, static_cast<unsigned long long>(Sys0Off));
            if (N > 0) {
              ProbeLen += N;
            }
          }
          for (uint32_t i = 0; i < ProbeSys32Count && ProbeLen > 0 && static_cast<size_t>(ProbeLen) < sizeof(ProbeBuf); ++i) {
            const int N = std::snprintf(
              ProbeBuf + ProbeLen, sizeof(ProbeBuf) - static_cast<size_t>(ProbeLen),
              "%s0x%llx", i == 0 ? "" : ",", static_cast<unsigned long long>(ProbeSys32[i]));
            if (N > 0) {
              ProbeLen += N;
            }
          }
          if (ProbeLen > 0 && static_cast<size_t>(ProbeLen) + 2 < sizeof(ProbeBuf)) {
            ProbeBuf[ProbeLen++] = ']';
            ProbeBuf[ProbeLen++] = '\n';
            ProbeBuf[ProbeLen] = '\0';
          }
          WriteSpinTraceLine(ProbeBuf, ProbeLen);
          for (uint32_t Base = 16u; Base < ProbeLow32Count; Base += 16u) {
            const uint32_t End = std::min<uint32_t>(ProbeLow32Count, Base + 16u);
            char ContBuf[512];
            int ContLen = std::snprintf(
              ContBuf, sizeof(ContBuf),
              "[fex-probe32+] tid=%ld off=%u app=[", Tid, Base);
            for (uint32_t i = Base; i < End && ContLen > 0 && static_cast<size_t>(ContLen) < sizeof(ContBuf); ++i) {
              const int N = std::snprintf(
                ContBuf + ContLen, sizeof(ContBuf) - static_cast<size_t>(ContLen),
                "%s0x%llx", i == Base ? "" : ",", static_cast<unsigned long long>(ProbeLow32[i]));
              if (N > 0) {
                ContLen += N;
              }
            }
            if (ContLen > 0 && static_cast<size_t>(ContLen) + 2 < sizeof(ContBuf)) {
              ContBuf[ContLen++] = ']';
              ContBuf[ContLen++] = '\n';
              ContBuf[ContLen] = '\0';
            }
            WriteSpinTraceLine(ContBuf, ContLen);
          }
          ProbeBlocksLeft = 0;
          Probe64Seen = 0;
          Probe32Seen = 0;
          ProbeLow32Count = 0;
          ProbeSys32Count = 0;
          ++ProbeReports;
        }
      }
      uint64_t ResolvedSlot = 0;
      const bool IsSmcSingleStep = ForceSingleStepOnce;
      ForceSingleStepOnce = false;
      const bool SingleStep = IsSmcSingleStep || Frame->State.flags[X86State::RFLAG_TF_RAW_LOC] != 0;
      const uint64_t CacheKey = SingleStep ? 0 : FEX::HLE::WafexCodeCacheKey(Frame, CTX->Config.Is64BitMode, CurrentRIP);
      if (!SingleStep) {
        const uint64_t Epoch = GlobalWasmTailCacheEpoch.load(std::memory_order_acquire);
        ResolvedSlot = ThreadWasmTailCache.Lookup(CacheKey, Epoch);
      }
      if (ResolvedSlot == 0) {
        const uint64_t EpochBefore = SingleStep ? 0 : GlobalWasmTailCacheEpoch.load(std::memory_order_acquire);
        const uint64_t CompStartNs = ProfEnabled ? WafexMonotonicNs() : 0;
        auto Handle = CTX->CompileWasmBlock(Frame, CurrentRIP, IsSmcSingleStep ? 1 : 0);
        if (ProfEnabled) {
          auto& Prof = WafexGetThreadFrameProfile();
          Prof.CompileNs += WafexMonotonicNs() - CompStartNs;
          ++Prof.CompileCount;
        }
        if (!Handle.has_value()) {
          uint8_t GuestBytes[16] {};
          uint64_t FaultAddr = 0;
          const bool ReadOk = Wasm64ReadGuestInstructionBytes(Thread, CurrentRIP, GuestBytes, sizeof(GuestBytes), &FaultAddr);
          char FailBuf[256];
          int FailLen = std::snprintf(
            FailBuf, sizeof(FailBuf),
            "[fex-compile-fail] tid=%ld rip=0x%llx prev_rip=0x%llx cs_idx=0x%x is64=%u bytes=",
            GetSpinTraceTid(),
            static_cast<unsigned long long>(CurrentRIP),
            static_cast<unsigned long long>(PrevRIP),
            static_cast<unsigned>(Frame->State.cs_idx),
            FEX::HLE::WafexIs64BitCodeSegment(Frame, CTX->Config.Is64BitMode) ? 1u : 0u);
          if (FailLen > 0 && static_cast<size_t>(FailLen) < sizeof(FailBuf)) {
            if (!ReadOk) {
              const int N = std::snprintf(FailBuf + FailLen, sizeof(FailBuf) - static_cast<size_t>(FailLen),
                                          "<fault@0x%llx>\n", static_cast<unsigned long long>(FaultAddr));
              if (N > 0) FailLen = static_cast<int>(std::min<size_t>(static_cast<size_t>(FailLen) + static_cast<size_t>(N), sizeof(FailBuf) - 1));
            } else {
              for (size_t i = 0; i < sizeof(GuestBytes) && static_cast<size_t>(FailLen) + 4 < sizeof(FailBuf); ++i) {
                const int N = std::snprintf(FailBuf + FailLen, sizeof(FailBuf) - static_cast<size_t>(FailLen),
                                            "%02x", GuestBytes[i]);
                if (N > 0) FailLen += N;
              }
              if (static_cast<size_t>(FailLen) + 1 < sizeof(FailBuf)) {
                FailBuf[FailLen++] = '\n';
              }
            }
            WriteSpinTraceLine(FailBuf, FailLen);
          }
          ERROR_AND_DIE_FMT("Wasm backend cannot compile block at {:#x}", Frame->State.rip);
        }
        auto Slot = Manager.ResolveFunction(*Handle);
        if (!Slot.has_value() || *Slot == 0) {
          ERROR_AND_DIE_FMT("Wasm block has no callable table entry");
        }
        ResolvedSlot = *Slot;
        if (!SingleStep) {
          const uint64_t EpochAfter = GlobalWasmTailCacheEpoch.load(std::memory_order_acquire);
          ThreadWasmTailCache.Insert(CacheKey, ResolvedSlot, EpochBefore, EpochAfter);
        }
      }
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
      Transport->MarkUsed(ResolvedSlot);
#endif

      const uint64_t SignalRestoreGeneration = Frame->WasmSignalRestoreGeneration;
      Frame->CooperativeDispatchBudget = (TraceSpin && ProbeBlocksLeft > 0) ? 1u : WasmDispatchBudget;
      struct WasmFastPathPointersScope final {
        Core::CpuStateFrame* Frame;
        uint64_t PrevEnterEC {0};
        uint64_t PrevEnterECFillSRA {0};
        uint64_t PrevExitFunctionEC {0};
        uint64_t PrevDispatcherLoopTop {0};
        uint64_t PrevExitFunctionLinker {0};
        uint64_t PrevL2Pointer {0};
        uint64_t PrevMonoBackpatcherWrite {0};
        uint64_t PrevThreadPauseHandlerSpillSRA {0};
        uint64_t PrevDispatcherLoopTopFillSRA {0};
        uint64_t PrevThreadStopHandlerSpillSRA {0};
        uint64_t PrevThreadDispatchSyscallHandler {0};
        uint64_t PrevThreadDispatchRemoveCodeEntry {0};
#if defined(ARCHITECTURE_wasm64)
        WasmMemoryPageCache* PrevActivePageCache {nullptr};
        uint64_t* PrevFrameSeqReadTagSlot {nullptr};
#endif
        WasmFastPathPointersScope(Core::CpuStateFrame* F, DispatchMode Mode, bool SingleStep, bool ProcessIs64Bit,
                                  bool AllowFastSyscall) noexcept
          : Frame(F)
          , PrevEnterEC(F->Pointers.DispatcherLoopTopEnterEC)
          , PrevEnterECFillSRA(F->Pointers.DispatcherLoopTopEnterECFillSRA)
          , PrevExitFunctionEC(F->Pointers.ExitFunctionEC)
          , PrevDispatcherLoopTop(F->Pointers.DispatcherLoopTop)
          , PrevExitFunctionLinker(F->Pointers.ExitFunctionLinker)
          , PrevL2Pointer(F->Pointers.L2Pointer)
          , PrevMonoBackpatcherWrite(F->Pointers.MonoBackpatcherWrite)
          , PrevThreadPauseHandlerSpillSRA(F->Pointers.ThreadPauseHandlerSpillSRA)
          , PrevDispatcherLoopTopFillSRA(F->Pointers.DispatcherLoopTopFillSRA)
          , PrevThreadStopHandlerSpillSRA(F->Pointers.ThreadStopHandlerSpillSRA)
          , PrevThreadDispatchSyscallHandler(F->Pointers.ThreadDispatchSyscallHandler)
          , PrevThreadDispatchRemoveCodeEntry(F->Pointers.ThreadDispatchRemoveCodeEntry)
#if defined(ARCHITECTURE_wasm64)
          , PrevActivePageCache(ThreadJitReaderLockState.ActivePageCache)
          , PrevFrameSeqReadTagSlot(ThreadJitReaderLockState.FrameSeqReadTagSlot)
#endif
        {
#if defined(ARCHITECTURE_wasm64)
          WasmMemoryPageCache* FastPageCache = nullptr;
          if (Frame->WasmAddressSpace != nullptr && Frame->WasmAddressSpace->PermissionsEnabledFast()) {
            if (auto* PageCache = WafexGetThreadGuestMemoryPageCache()) {
              FastPageCache = PageCache;
              const uint64_t Seq = GlobalGuestMemorySeq.load(std::memory_order_acquire);
              if ((Seq & 1ULL) == 0) {
                PageCache->Sync(Seq, Frame->WasmAddressSpace->GetIdentity());
                Frame->Pointers.DispatcherLoopTopEnterEC = reinterpret_cast<uint64_t>(PageCache);
                Frame->Pointers.DispatcherLoopTopEnterECFillSRA = (Seq << 32) | WasmGuestAddressSpace::Read;
                ThreadJitReaderLockState.ActivePageCache = PageCache;
                ThreadJitReaderLockState.FrameSeqReadTagSlot = &Frame->Pointers.DispatcherLoopTopEnterECFillSRA;
              } else {
                Frame->Pointers.DispatcherLoopTopEnterEC = 0;
                Frame->Pointers.DispatcherLoopTopEnterECFillSRA = 0;
                ThreadJitReaderLockState.ActivePageCache = nullptr;
                ThreadJitReaderLockState.FrameSeqReadTagSlot = nullptr;
              }
              const size_t StripeIdx = WasmGuestMemoryRWSpinLock::ThreadStripeIndex();
              Frame->Pointers.ExitFunctionEC = reinterpret_cast<uint64_t>(&GlobalWasmActiveThreadCount);
              Frame->Pointers.DispatcherLoopTop = reinterpret_cast<uint64_t>(&GlobalGuestMemoryRWLock.ReaderStripes[StripeIdx].Readers);
              Frame->Pointers.ExitFunctionLinker = reinterpret_cast<uint64_t>(&GlobalGuestMemoryRWLock.WriterState);
            }
            const bool WantFlat32 = !ProcessIs64Bit || !FEX::HLE::WafexIs64BitCodeSegment(Frame, true);
            if (WantFlat32 || Frame->WasmAddressSpace->GetFlatReadPagesFast() != nullptr) {
              auto* ReadPages = WantFlat32 ? Frame->WasmAddressSpace->GetOrCreateFlatReadPages()
                                           : Frame->WasmAddressSpace->GetFlatReadPagesFast();
              auto* WritePages = WantFlat32 ? Frame->WasmAddressSpace->GetOrCreateFlatWritePages()
                                            : Frame->WasmAddressSpace->GetFlatWritePagesFast();
              auto* DirtyFlags = WantFlat32 ? Frame->WasmAddressSpace->GetOrCreateFlatDirtyFlags()
                                            : Frame->WasmAddressSpace->GetFlatDirtyFlagsFast();
              Frame->Pointers.ThreadStopHandlerSpillSRA = reinterpret_cast<uint64_t>(ReadPages);
              Frame->Pointers.ThreadDispatchSyscallHandler = reinterpret_cast<uint64_t>(WritePages);
              Frame->Pointers.DispatcherLoopTop = reinterpret_cast<uint64_t>(DirtyFlags);
            } else {
              Frame->Pointers.ThreadStopHandlerSpillSRA = 0;
              Frame->Pointers.ThreadDispatchSyscallHandler = 0;
              Frame->Pointers.DispatcherLoopTop = 0;
            }
          }
          const auto* SudPtr = WafexGetSyscallUserDispatchFlagPtr ? WafexGetSyscallUserDispatchFlagPtr() : nullptr;
          const bool SudActive = SudPtr != nullptr && SudPtr->load(std::memory_order_acquire) != 0;
          if (AllowFastSyscall && SudPtr != nullptr && !SudActive && Frame->WasmAddressSpace != nullptr &&
              Frame->WasmAddressSpace->PermissionsEnabledFast() && FastPageCache != nullptr) {
            const auto* HasSharedPtr = Frame->WasmAddressSpace->GetHasSharedFileMappingsPtr();
            const auto* HasCustomSigPtr = WafexGetHasCustomGuestSignalHandlerPtr ? WafexGetHasCustomGuestSignalHandlerPtr() : nullptr;
            const bool SingleThreaded = GlobalWasmActiveThreadCount.load(std::memory_order_acquire) <= 1;
            uint32_t FastFlags = 0;
            if (SingleThreaded && HasCustomSigPtr != nullptr &&
                HasCustomSigPtr->load(std::memory_order_acquire) == 0) {
              FastFlags |= WasmFastSyscallContext::FlagSingleThreadedNoCustomSig;
            }
            if (SingleThreaded && HasSharedPtr != nullptr &&
                !HasSharedPtr->load(std::memory_order_acquire)) {
              FastFlags |= WasmFastSyscallContext::FlagSingleThreadedNoSharedMap;
            }
            ThreadFastSyscallContext = {
              .SudEnabledPtr = SudPtr,
              .ActiveThreadCountPtr = &GlobalWasmActiveThreadCount,
              .HasSharedMappingsPtr = HasSharedPtr,
              .FdModeTable = WafexGetFdModeCacheTable ? WafexGetFdModeCacheTable() : nullptr,
              .PageCache = FastPageCache,
              .MemorySeqPtr = &GlobalGuestMemorySeq,
              .WriterStatePtr = &GlobalGuestMemoryRWLock.WriterState,
              .AddressSpaceIdentity = Frame->WasmAddressSpace->GetIdentity(),
              .ExpectedCsIdx = static_cast<uint64_t>(Frame->State.cs_idx),
              .HasCustomSignalHandlerPtr = HasCustomSigPtr,
              .FastFlags = FastFlags,
            };
            Frame->Pointers.ThreadDispatchRemoveCodeEntry = reinterpret_cast<uint64_t>(&ThreadFastSyscallContext);
          } else {
            Frame->Pointers.ThreadDispatchRemoveCodeEntry = 0;
          }
#else
          (void)AllowFastSyscall;
#endif
          if (Mode == DispatchMode::Normal && !SingleStep &&
              Frame->WasmSyscallDepth == 0 && Frame->WasmSignalHandlerDepth == 0 &&
              Frame->State.flags[X86State::RFLAG_TF_RAW_LOC] == 0) {
            ThreadWasmTailCache.Sync(GlobalWasmTailCacheEpoch.load(std::memory_order_acquire));
            Frame->Pointers.L2Pointer = reinterpret_cast<uint64_t>(&ThreadWasmTailCache);
            Frame->Pointers.MonoBackpatcherWrite = reinterpret_cast<uint64_t>(&GlobalWasmTailCacheEpoch);
            Frame->Pointers.ThreadPauseHandlerSpillSRA =
              (ProcessIs64Bit && !FEX::HLE::WafexIs64BitCodeSegment(Frame, true))
                ? FEX::HLE::WafexCompat32CacheTag
                : 0ULL;
            Frame->Pointers.DispatcherLoopTopFillSRA = static_cast<uint64_t>(Frame->State.cs_idx);
          } else {
            Frame->Pointers.L2Pointer = 0;
            Frame->Pointers.MonoBackpatcherWrite = 0;
            Frame->Pointers.ThreadPauseHandlerSpillSRA = 0;
            Frame->Pointers.DispatcherLoopTopFillSRA = 0;
          }
        }
        ~WasmFastPathPointersScope() {
          Frame->Pointers.DispatcherLoopTopEnterEC = PrevEnterEC;
          Frame->Pointers.DispatcherLoopTopEnterECFillSRA = PrevEnterECFillSRA;
          Frame->Pointers.ExitFunctionEC = PrevExitFunctionEC;
          Frame->Pointers.DispatcherLoopTop = PrevDispatcherLoopTop;
          Frame->Pointers.ExitFunctionLinker = PrevExitFunctionLinker;
          Frame->Pointers.L2Pointer = PrevL2Pointer;
          Frame->Pointers.MonoBackpatcherWrite = PrevMonoBackpatcherWrite;
          Frame->Pointers.ThreadPauseHandlerSpillSRA = PrevThreadPauseHandlerSpillSRA;
          Frame->Pointers.DispatcherLoopTopFillSRA = PrevDispatcherLoopTopFillSRA;
          Frame->Pointers.ThreadStopHandlerSpillSRA = PrevThreadStopHandlerSpillSRA;
          Frame->Pointers.ThreadDispatchSyscallHandler = PrevThreadDispatchSyscallHandler;
          Frame->Pointers.ThreadDispatchRemoveCodeEntry = PrevThreadDispatchRemoveCodeEntry;
#if defined(ARCHITECTURE_wasm64)
          ThreadJitReaderLockState.ActivePageCache = PrevActivePageCache;
          ThreadJitReaderLockState.FrameSeqReadTagSlot = PrevFrameSeqReadTagSlot;
#endif
        }
        WasmFastPathPointersScope(const WasmFastPathPointersScope&) = delete;
        WasmFastPathPointersScope& operator=(const WasmFastPathPointersScope&) = delete;
      };
      const uint64_t JitStartNs = ProfEnabled ? WafexMonotonicNs() : 0;
      const uint64_t ThunkNsBefore = ProfEnabled ? WafexGetThreadFrameProfile().ThunkNs : 0;
      const uint64_t Reason = [&] {
        TailDispatchState Normal {Frame, &Manager};
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
        Normal.Transport = Transport.get();
#endif
        Normal.ProcessIs64Bit = CTX->Config.Is64BitMode;
#if defined(ARCHITECTURE_wasm64)
        Normal.AllowFastSyscall =
          Mode == DispatchMode::Normal && !SingleStep && CTX->Config.Is64BitMode && !TraceSpin && !ProfEnabled &&
          Frame->WasmSyscallDepth == 0 && Frame->WasmSignalHandlerDepth == 0 &&
          Frame->State.flags[X86State::RFLAG_TF_RAW_LOC] == 0 && FEX::HLE::WafexIs64BitCodeSegment(Frame, true) &&
          CTX->SyscallHandler && !CTX->SyscallHandler->HasWasmSeccompFilter(Frame)
#if defined(WAFEX_SHARED_GUEST_VFORK) && WAFEX_SHARED_GUEST_VFORK
          && !FEX::HLE::IsWasmBorrowedForkFrame(Frame)
#endif
          ;
#endif
        TailDispatchScope Scope {Mode == DispatchMode::Normal ? Normal : TailDispatchState {}};
#if defined(ARCHITECTURE_wasm64)
        WasmGuestMemoryJitReadScope JitReadScope;
#endif
        WasmFastPathPointersScope FastPathPointersScope {Frame, Mode, SingleStep, CTX->Config.Is64BitMode, Normal.AllowFastSyscall};
        WasmJitExecutionStateScope JitExecScope {true, SingleStep};
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
        return Transport->Invoke(ResolvedSlot, reinterpret_cast<uint64_t>(Frame));
#else
        // A Wasm C++ function pointer is a canonical table index. Only the
        // transport's resolved slot crosses this boundary, never a CodeHandle ID.
        auto Entry = reinterpret_cast<BlockEntry>(static_cast<uintptr_t>(ResolvedSlot));
        return Entry(Frame);
#endif
      }();
      if (ProfEnabled) {
        auto& Prof = WafexGetThreadFrameProfile();
        const uint64_t JitElapsed = WafexMonotonicNs() - JitStartNs;
        const uint64_t ThunkDelta = Prof.ThunkNs >= ThunkNsBefore ? (Prof.ThunkNs - ThunkNsBefore) : 0;
        Prof.JitNs += JitElapsed >= ThunkDelta ? (JitElapsed - ThunkDelta) : 0;
        ++Prof.DispIters;
      }

      if (Reason == static_cast<uint64_t>(WasmExitReason::GuestFault)) {
        if (Thread->CurrentFrame->SynchronousFaultData.FaultToTopAndGeneratedException &&
            Thread->CurrentFrame->SynchronousFaultData.Signal == 0) {
          // Software MTRACK SMC restart: the store targeted a tracked code page
          // that has now been untracked and invalidated. Re-execute the faulting
          // store once in single-step mode so it commits cleanly, then resume.
          Thread->CurrentFrame->SynchronousFaultData = {};
          Thread->CurrentFrame->WasmMemoryFaultAddress = 0;
          ForceSingleStepOnce = true;
          continue;
        }
        if (ProfEnabled) {
          ++WafexGetThreadFrameProfile().FaultCount;
        }
        static const bool TraceFaults = IsWasmEnvFlagEnabled("FEX_TRACE_GUEST_FAULTS");
        if (TraceFaults) {
          const auto& Fault = Thread->CurrentFrame->SynchronousFaultData;
          char FaultBuf[256];
          const int FaultLen = std::snprintf(
            FaultBuf, sizeof(FaultBuf),
            "[fex-guest-fault] tid=%ld rip=0x%llx sig=%u trap=%u si_code=%u err_code=0x%x to_top=%u\n",
            GetSpinTraceTid(),
            static_cast<unsigned long long>(Frame->State.rip),
            static_cast<unsigned>(Fault.Signal),
            static_cast<unsigned>(Fault.TrapNo),
            static_cast<unsigned>(Fault.si_code),
            static_cast<unsigned>(Fault.err_code),
            Fault.FaultToTopAndGeneratedException ? 1u : 0u);
          WriteSpinTraceLine(FaultBuf, FaultLen);
        }
        if (!CTX->SignalDelegation || !CTX->SignalDelegation->HandleWasmGuestFault(Thread)) {
          ERROR_AND_DIE_FMT("Wasm synchronous guest fault has no signal delivery controller");
        }
#if defined(ARCHITECTURE_wasm64)
        if (Wafex::IsZygoteInProcessExitRequested()) {
          return static_cast<uint64_t>(WasmExitReason::Stop);
        }
#endif
        continue;
      }

      // This is the materialized guest-state boundary: the Wasm block has
      // returned, so Linux may inspect/poll the user execution context now.
      const uint64_t PollStartNs = ProfEnabled ? WafexMonotonicNs() : 0;
      const int32_t PollResult = WafexUserPoll();
      if (ProfEnabled) {
        WafexGetThreadFrameProfile().PollNs += WafexMonotonicNs() - PollStartNs;
      }
      if (PollResult != 0) {
        ERROR_AND_DIE_FMT("Wasm user execution poll failed with status {}", PollResult);
      }
#if defined(ARCHITECTURE_wasm64)
      if (Wafex::IsZygoteInProcessExitRequested()) {
        return static_cast<uint64_t>(WasmExitReason::Stop);
      }
#endif
      if (Frame->WasmSignalRestoreGeneration != SignalRestoreGeneration) {
        // The poll delivered a signal and its controller restored the frame.
        // The block's exit reason belongs to the interrupted state; dispatch
        // again from the restored guest RIP instead of consuming it.
        continue;
      }

      // Bind the entry kind to this one materialized exit. A signal can
      // invalidate it at the poll above or nest another dispatch below.
      using EntryKind = FEXCore::HLE::SyscallHandler::WasmSyscallEntry;
      const auto Entry = Reason == static_cast<uint64_t>(WasmExitReason::DecodedSyscall) ? EntryKind::Syscall :
                         Reason == static_cast<uint64_t>(WasmExitReason::DecodedInt80) ? EntryKind::Int80 : EntryKind::Unknown;
      const bool IsSyscallExit = Entry != EntryKind::Unknown || Reason == static_cast<uint64_t>(WasmExitReason::Syscall);
      if (TraceSpin) {
        ++StepCount;
        if (Reason == static_cast<uint64_t>(WasmExitReason::Continue)) {
          ++ContinueCount;
        } else if (IsSyscallExit) {
          ++SyscallCount;
        }
        const uint64_t SampleMask = (SampleReports < 15u) ? 255ull : 63ull;
        const uint64_t SampleIntervalMs = (SampleReports < 15u) ? 2000ull : 15000ull;
        if ((StepCount & SampleMask) == 0 && SampleReports < 60u) {
          const uint64_t NowMs = GetSpinTraceMonotonicMs();
          const uint64_t DtMs = NowMs >= SampleLastMs ? (NowMs - SampleLastMs) : 0ull;
          if (DtMs >= SampleIntervalMs) {
            SampleLastMs = NowMs;
            ++SampleReports;
            char ModName[64] {"[unknown]"};
            uint64_t ModOff = 0;
            FEX::HLE::ResolveGuestRIPMappingOrUnknown(
              Frame, Frame->State.rip, ModName, sizeof(ModName), &ModOff);
            char Mod32Name[64] {"none"};
            uint64_t Mod32Off = 0;
            if (Last32BitRIP != 0) {
              FEX::HLE::ResolveGuestRIPMappingOrUnknown(
                Frame, Last32BitRIP, Mod32Name, sizeof(Mod32Name), &Mod32Off);
            }
            char App32Name[64] {"none"};
            uint64_t App32Off = 0;
            if (LastLow32RIP != 0) {
              FEX::HLE::ResolveGuestRIPMappingOrUnknown(
                Frame, LastLow32RIP, App32Name, sizeof(App32Name), &App32Off);
            }
            const uint64_t RawSys = Frame->State.gregs[FEXCore::X86State::REG_RAX];
            const bool SampleIs64Bit =
              FEX::HLE::WafexIs64BitCodeSegment(Frame, CTX->Config.Is64BitMode);
            const uint64_t SysNum =
              SampleIs64Bit ? RawSys : static_cast<uint32_t>(RawSys);
            char Buf[512];
            const int Len = std::snprintf(
              Buf, sizeof(Buf),
              "[fex-sample] tid=%ld dt_ms=%llu steps=%llu cont=%llu sys_cnt=%llu reason=%llu sys=%llu rip=0x%llx prev=0x%llx rsp=0x%llx mod=%s+0x%llx rip32=0x%llx mod32=%s+0x%llx app32=0x%llx appmod=%s+0x%llx sys_hist=%llu,%llu,%llu,%llu\n",
              GetSpinTraceTid(), static_cast<unsigned long long>(DtMs),
              static_cast<unsigned long long>(StepCount),
              static_cast<unsigned long long>(ContinueCount),
              static_cast<unsigned long long>(SyscallCount),
              static_cast<unsigned long long>(Reason),
              static_cast<unsigned long long>(SysNum),
              static_cast<unsigned long long>(Frame->State.rip),
              static_cast<unsigned long long>(PrevRIP),
              static_cast<unsigned long long>(Frame->State.gregs[FEXCore::X86State::REG_RSP]),
              ModName, static_cast<unsigned long long>(ModOff),
              static_cast<unsigned long long>(Last32BitRIP),
              Mod32Name, static_cast<unsigned long long>(Mod32Off),
              static_cast<unsigned long long>(LastLow32RIP),
              App32Name, static_cast<unsigned long long>(App32Off),
              static_cast<unsigned long long>(SysHist[(SysHistIdx - 4u) & 3u]),
              static_cast<unsigned long long>(SysHist[(SysHistIdx - 3u) & 3u]),
              static_cast<unsigned long long>(SysHist[(SysHistIdx - 2u) & 3u]),
              static_cast<unsigned long long>(SysHist[(SysHistIdx - 1u) & 3u]));
            WriteSpinTraceLine(Buf, Len);
            if (SampleReports >= 12u && ProbeReports < 30u && ProbeBlocksLeft == 0) {
              ProbeBlocksLeft = 8192u;
              Probe64Seen = 0;
              Probe32Seen = 0;
              ProbeLow32Count = 0;
              ProbeSys32Count = 0;
            }
          }
        }
      }

      if (IsSyscallExit) {
        BlocksSinceSyscall = 0;
        const auto GuestArch = static_cast<FEXCore::GuestArch>(Frame->State.GuestExt.GuestArchTag);
        const bool IsNonX86Guest =
          (GuestArch == FEXCore::GuestArch::Arm64 || GuestArch == FEXCore::GuestArch::Arm32 ||
           GuestArch == FEXCore::GuestArch::RiscV64 || GuestArch == FEXCore::GuestArch::RiscV32);
        // INT 80h numbers from a long-mode process belong to the i386
        // table. Never interpret them as native exit, signal or bridge IDs.
        const bool CompatInt80 = !IsNonX86Guest && CTX->Config.Is64BitMode && Entry == EntryKind::Int80;
        const bool Is64BitMode =
          IsNonX86Guest ? (GuestArch == FEXCore::GuestArch::Arm64 || GuestArch == FEXCore::GuestArch::RiscV64)
                        : FEX::HLE::WafexIs64BitCodeSegment(Frame, CTX->Config.Is64BitMode);
        const uint64_t RawSyscallNumber =
          IsNonX86Guest ? Frame->State.GuestExt.SyscallNr : Frame->State.gregs[FEXCore::X86State::REG_RAX];
        const uint64_t SyscallNumber =
          Is64BitMode ? RawSyscallNumber : static_cast<uint32_t>(RawSyscallNumber);
        if (TraceSpin) {
          SysHist[SysHistIdx & 3u] = SyscallNumber;
          ++SysHistIdx;
          if ((SyscallCount == 50000 || SyscallCount == 250000 || SyscallCount == 1000000) && SysSpinReports < 4) {
            ++SysSpinReports;
            char Buf[256];
            const int Len = std::snprintf(
              Buf, sizeof(Buf), "[fex-spin-sys] tid=%ld syscalls=%llu sys=%llu rip=0x%llx rdi=0x%llx rsi=0x%llx rdx=0x%llx\n",
              GetSpinTraceTid(), static_cast<unsigned long long>(SyscallCount),
              static_cast<unsigned long long>(SyscallNumber), static_cast<unsigned long long>(CurrentRIP),
              static_cast<unsigned long long>(Frame->State.gregs[FEXCore::X86State::REG_RDI]),
              static_cast<unsigned long long>(Frame->State.gregs[FEXCore::X86State::REG_RSI]),
              static_cast<unsigned long long>(Frame->State.gregs[FEXCore::X86State::REG_RDX]));
            WriteSpinTraceLine(Buf, Len);
          }
        }
        const bool IsSignalReturnSyscall =
          IsNonX86Guest ? (GuestArch == FEXCore::GuestArch::Arm64 && SyscallNumber == 139ULL)
                        : (Is64BitMode ? (SyscallNumber == 15) : (SyscallNumber == 173 || SyscallNumber == 119));
        if (!CompatInt80 && IsSignalReturnSyscall) {
          if (Mode == DispatchMode::SignalHandler && Frame->WasmSignalHandlerDepth == SignalHandlerDepth &&
              Frame->WasmSyscallDepth == SyscallDepth) {
            if (Is64BitMode) {
              return static_cast<uint64_t>(WasmExitReason::SignalReturn);
            }
            return static_cast<uint64_t>(SyscallNumber == 173 ? WasmExitReason::SignalReturn
                                                              : WasmExitReason::LegacySignalReturn);
          }
          if (const auto Handler = FEX::HLE::FlattenedSignalReturnHandler.load(std::memory_order_acquire);
              Handler != nullptr && Handler(Frame, Is64BitMode, SyscallNumber)) {
            continue;
          }
        }

        const uint64_t ExitSyscallNumber =
          IsNonX86Guest ? ((GuestArch == FEXCore::GuestArch::Arm32) ? 1ULL : 93ULL) : (Is64BitMode ? 60ULL : 1ULL);
        if (!CompatInt80 && SyscallNumber == ExitSyscallNumber) {
          const uint64_t Status = IsNonX86Guest
                                    ? Frame->State.GuestExt.SyscallArgs[0]
                                    : Frame->State.gregs[Is64BitMode ? FEXCore::X86State::REG_RDI
                                                                     : FEXCore::X86State::REG_RBX];
          if (Mode == DispatchMode::SignalHandler || Mode == DispatchMode::Callback) {
            // Defer SYS_exit from a nested signal/callback until the outer Normal
            // dispatcher unwinds cleanly past noexcept scopes and Wasm trampolines.
            DeferredWasmSignalExit = {.Active = true, .Frame = Frame, .Status = Status};
            return static_cast<uint64_t>(WasmExitReason::Stop);
          }
          if (FEX::HLE::TryPrepareWasmThreadExit &&
              FEX::HLE::TryPrepareWasmThreadExit(Frame, static_cast<int>(Status))) {
            return static_cast<uint64_t>(WasmExitReason::Stop);
          }
        }

#if defined(ARCHITECTURE_wasm64)
        if (!IsNonX86Guest && !CompatInt80 && WafexIsIdlePooledHostTID != nullptr) {
          const uint64_t TkillNum = Is64BitMode ? 200ull : 238ull;
          const uint64_t TgkillNum = Is64BitMode ? 234ull : 270ull;
          bool RejectIdlePooledTid = false;
          if (SyscallNumber == TkillNum) {
            const int32_t TID = static_cast<int32_t>(
              Frame->State.gregs[Is64BitMode ? FEXCore::X86State::REG_RDI : FEXCore::X86State::REG_RBX]);
            RejectIdlePooledTid = WafexIsIdlePooledHostTID(TID);
          } else if (SyscallNumber == TgkillNum) {
            const int32_t TGID = static_cast<int32_t>(
              Frame->State.gregs[Is64BitMode ? FEXCore::X86State::REG_RDI : FEXCore::X86State::REG_RBX]);
            const int32_t TID = static_cast<int32_t>(
              Frame->State.gregs[Is64BitMode ? FEXCore::X86State::REG_RSI : FEXCore::X86State::REG_RCX]);
            RejectIdlePooledTid = (TGID == ::getpid()) && WafexIsIdlePooledHostTID(TID);
          }
          if (RejectIdlePooledTid) {
            Frame->State.gregs[FEXCore::X86State::REG_RAX] = static_cast<uint64_t>(-ESRCH);
            auto& RIP = Frame->State.rip;
            if (Is64BitMode) {
              RIP += 2;
            } else {
              RIP = static_cast<uint32_t>(RIP + 2);
            }
            continue;
          }
        }
#endif

        auto InvokeSyscallWithTrace = [&]() {
          const bool IsMmapOrMunmap = TraceSpin && (SyscallNumber == 9 || SyscallNumber == 11);
          uint64_t SyscallInsnRIP = 0;
          uint64_t PreRSP = 0;
          uint64_t PreArgs[6] {};
          bool EmitMmapTrace = false;
          if (IsMmapOrMunmap) {
            NonMmapSyscalls = 0;
            ++ConsecutiveMmapOps;
            SyscallInsnRIP = (CurrentRIP >= 2) ? (CurrentRIP - 2) : CurrentRIP;
            PreRSP = Frame->State.gregs[FEXCore::X86State::REG_RSP];
            PreArgs[0] = Frame->State.gregs[FEXCore::X86State::REG_RDI];
            PreArgs[1] = Frame->State.gregs[FEXCore::X86State::REG_RSI];
            PreArgs[2] = Frame->State.gregs[FEXCore::X86State::REG_RDX];
            PreArgs[3] = Frame->State.gregs[FEXCore::X86State::REG_R10];
            PreArgs[4] = Frame->State.gregs[FEXCore::X86State::REG_R8];
            PreArgs[5] = Frame->State.gregs[FEXCore::X86State::REG_R9];
            if (SyscallNumber == 9 && PreArgs[1] >= 0x400000 && PreArgs[2] == 0) {
              ++LargeProtNoneMmapCount;
            }
            if (!MmapTraceActive && MmapTraceEmitted == 0 &&
                (ConsecutiveMmapOps >= 16 || LargeProtNoneMmapCount >= 3 ||
                 IsWasmMmapTraceAllEnabled())) {
              MmapTraceActive = true;
            }
            EmitMmapTrace = MmapTraceActive && MmapTraceEmitted < 24u;
          } else if (TraceSpin) {
            if (++NonMmapSyscalls > 4) {
              ConsecutiveMmapOps = 0;
            }
          }

          const uint64_t SysStartMs = (TraceSpin && SlowSysReports < 20u) ? GetSpinTraceMonotonicMs() : 0;
#if defined(ARCHITECTURE_wasm64)
          auto InvalidateFdCacheForSyscall = [&]() noexcept {
            if (IsNonX86Guest || CompatInt80) {
              return;
            }
            const uint64_t A0 = Frame->State.gregs[Is64BitMode ? FEXCore::X86State::REG_RDI : FEXCore::X86State::REG_RBX];
            const uint64_t A1 = Frame->State.gregs[Is64BitMode ? FEXCore::X86State::REG_RSI : FEXCore::X86State::REG_RCX];
            if (Is64BitMode) {
              switch (SyscallNumber) {
              case 3:   // close
                if (WafexInvalidateFdModeCache) {
                  WafexInvalidateFdModeCache(static_cast<int>(static_cast<int32_t>(A0)));
                }
                break;
              case 33:  // dup2
              case 292: // dup3
                if (WafexInvalidateFdModeCache) {
                  WafexInvalidateFdModeCache(static_cast<int>(static_cast<int32_t>(A1)));
                }
                break;
              case 436: // close_range
              case 59:  // execve
              case 322: // execveat
                if (WafexClearFdModeCache) {
                  WafexClearFdModeCache();
                }
                break;
              case 72:  // fcntl
                if (A1 == 0 || A1 == 1030) { // F_DUPFD / F_DUPFD_CLOEXEC
                  if (WafexClearFdModeCache) {
                    WafexClearFdModeCache();
                  }
                }
                break;
              default: break;
              }
            } else {
              switch (SyscallNumber) {
              case 6:   // close
                if (WafexInvalidateFdModeCache) {
                  WafexInvalidateFdModeCache(static_cast<int>(static_cast<int32_t>(A0)));
                }
                break;
              case 63:  // dup2
              case 330: // dup3
                if (WafexInvalidateFdModeCache) {
                  WafexInvalidateFdModeCache(static_cast<int>(static_cast<int32_t>(A1)));
                }
                break;
              case 436: // close_range
              case 11:  // execve
              case 358: // execveat
                if (WafexClearFdModeCache) {
                  WafexClearFdModeCache();
                }
                break;
              case 55:  // fcntl
              case 221: // fcntl64
                if (A1 == 0 || A1 == 1030) { // F_DUPFD / F_DUPFD_CLOEXEC
                  if (WafexClearFdModeCache) {
                    WafexClearFdModeCache();
                  }
                }
                break;
              default: break;
              }
            }
          };
          InvalidateFdCacheForSyscall();
#endif
          CTX->SyscallHandler->HandleWasmSyscall(Frame, Entry);
#if defined(ARCHITECTURE_wasm64)
          InvalidateFdCacheForSyscall();
#endif

          if (TraceSpin && SlowSysReports < 20u) {
            const uint64_t SysElapsedMs = GetSpinTraceMonotonicMs() - SysStartMs;
            if (SysElapsedMs > 5000ull) {
              ++SlowSysReports;
              char ModName[64] {"[unknown]"};
              uint64_t ModOff = 0;
              FEX::HLE::ResolveGuestRIPMappingOrUnknown(
                Frame, CurrentRIP, ModName, sizeof(ModName), &ModOff);
              char Buf[320];
              const int Len = std::snprintf(
                Buf, sizeof(Buf),
                "[fex-slow-sys] tid=%ld ms=%llu sys=%llu rip=0x%llx mod=%s+0x%llx\n",
                GetSpinTraceTid(), static_cast<unsigned long long>(SysElapsedMs),
                static_cast<unsigned long long>(SyscallNumber),
                static_cast<unsigned long long>(CurrentRIP), ModName,
                static_cast<unsigned long long>(ModOff));
              WriteSpinTraceLine(Buf, Len);
            }
          }

          if (EmitMmapTrace) {
            const uint64_t PostRIP = Frame->State.rip;
            const uint64_t RetVal = Frame->State.gregs[FEXCore::X86State::REG_RAX];
            const int64_t SignedRet = static_cast<int64_t>(RetVal);
            const long long ErrVal = (SignedRet < 0 && SignedRet >= -4095) ? SignedRet : 0ll;
            char ModName[96] {"[unknown]"};
            uint64_t ModOff = 0;
            uint64_t MapBase = 0;
            uint64_t FileOff = 0;
            FEX::HLE::ResolveGuestRIPMappingOrUnknown(
              Frame, SyscallInsnRIP, ModName, sizeof(ModName), &ModOff, &MapBase, &FileOff);
            const long Tid = GetSpinTraceTid();
            if (MmapTraceEmitted == 0) {
              char MapBuf[320];
              const int MapLen = std::snprintf(
                MapBuf, sizeof(MapBuf),
                "[fex-mmap-map] tid=%ld rip=0x%llx base=0x%llx file_off=0x%llx path=%s\n",
                Tid, static_cast<unsigned long long>(SyscallInsnRIP),
                static_cast<unsigned long long>(MapBase),
                static_cast<unsigned long long>(FileOff), ModName);
              WriteSpinTraceLine(MapBuf, MapLen);
            }
            const uint32_t Seq = ++MmapTraceEmitted;
            if (MmapTraceEmitted >= 24u) {
              MmapTraceActive = false;
            }
            char Buf[512];
            const int Len = std::snprintf(
              Buf, sizeof(Buf),
              "[fex-mmap] tid=%ld seq=%u sys=%llu pre_rip=0x%llx post_rip=0x%llx last_rip=0x%llx a0=0x%llx a1=0x%llx a2=0x%llx a3=0x%llx a4=0x%llx a5=0x%llx ret=0x%llx err=%lld rsp=0x%llx mod=%s+0x%llx\n",
              Tid, Seq, static_cast<unsigned long long>(SyscallNumber),
              static_cast<unsigned long long>(SyscallInsnRIP),
              static_cast<unsigned long long>(PostRIP),
              static_cast<unsigned long long>(PrevRIP),
              static_cast<unsigned long long>(PreArgs[0]),
              static_cast<unsigned long long>(PreArgs[1]),
              static_cast<unsigned long long>(PreArgs[2]),
              static_cast<unsigned long long>(PreArgs[3]),
              static_cast<unsigned long long>(PreArgs[4]),
              static_cast<unsigned long long>(PreArgs[5]),
              static_cast<unsigned long long>(RetVal), ErrVal,
              static_cast<unsigned long long>(PreRSP), ModName,
              static_cast<unsigned long long>(ModOff));
            WriteSpinTraceLine(Buf, Len);
          }
          PrevRIP = CurrentRIP;
        };

#if defined(WAFEX_GUI_BRIDGE)
        const uint64_t SysStartNs = ProfEnabled ? WafexMonotonicNs() : 0;
        if (!IsNonX86Guest && !CompatInt80 && FEX::HLE::TryHandleGuiBridgeSyscall(Frame)) {
          if (ProfEnabled) {
            auto& Prof = WafexGetThreadFrameProfile();
            Prof.SysGuiNs += WafexMonotonicNs() - SysStartNs;
            ++Prof.SysGuiCount;
            MaybeFlushFrameProfile(Prof, WafexMonotonicNs());
          }
          auto& RIP = Frame->State.rip;
          if (Is64BitMode) {
            RIP += 2;
          } else {
            RIP = static_cast<uint32_t>(RIP + 2);
          }
        } else {
          InvokeSyscallWithTrace();
#if defined(ARCHITECTURE_wasm64)
        if (Wafex::IsZygoteInProcessExitRequested()) {
          return static_cast<uint64_t>(WasmExitReason::Stop);
        }
#endif
          if (ProfEnabled) {
            auto& Prof = WafexGetThreadFrameProfile();
            const uint64_t NowNs = WafexMonotonicNs();
            ClassifyAndRecordProfileSyscall(Prof, Is64BitMode, SyscallNumber, NowNs - SysStartNs);
            MaybeFlushFrameProfile(Prof, NowNs);
          }
        }
#else
        const uint64_t SysStartNs = ProfEnabled ? WafexMonotonicNs() : 0;
        InvokeSyscallWithTrace();
#if defined(ARCHITECTURE_wasm64)
        if (Wafex::IsZygoteInProcessExitRequested()) {
          return static_cast<uint64_t>(WasmExitReason::Stop);
        }
#endif
        if (ProfEnabled) {
          auto& Prof = WafexGetThreadFrameProfile();
          const uint64_t NowNs = WafexMonotonicNs();
          ClassifyAndRecordProfileSyscall(Prof, Is64BitMode, SyscallNumber, NowNs - SysStartNs);
          MaybeFlushFrameProfile(Prof, NowNs);
        }
#endif

        if (Mode == DispatchMode::Normal && DeferredWasmSignalExit.Active &&
            DeferredWasmSignalExit.Frame == Frame && Frame->WasmSignalHandlerDepth == 0) {
          const uint64_t Status = DeferredWasmSignalExit.Status;
          DeferredWasmSignalExit = {};
          if (FEX::HLE::TryPrepareWasmThreadExit &&
              FEX::HLE::TryPrepareWasmThreadExit(Frame, static_cast<int>(Status))) {
            return static_cast<uint64_t>(WasmExitReason::Stop);
          }
          Frame->State.gregs[FEXCore::X86State::REG_RAX] = ExitSyscallNumber;
          Frame->State.gregs[Is64BitMode ? FEXCore::X86State::REG_RDI
                                         : FEXCore::X86State::REG_RBX] = Status;
          CTX->SyscallHandler->HandleSyscall(Frame);
#if defined(ARCHITECTURE_wasm64)
          if (Wafex::IsZygoteInProcessExitRequested()) {
            return static_cast<uint64_t>(WasmExitReason::Stop);
          }
#endif
        }
      } else if (Reason == static_cast<uint64_t>(WasmExitReason::Continue)) {
        if (ProfEnabled) {
          auto& Prof = WafexGetThreadFrameProfile();
          if ((Prof.DispIters & 63u) == 0) {
            MaybeFlushFrameProfile(Prof, WafexMonotonicNs());
          }
        }
        if (TraceSpin) {
          ++BlocksSinceSyscall;
          if ((BlocksSinceSyscall == 20000 || BlocksSinceSyscall == 200000 ||
               BlocksSinceSyscall == 1000000 || BlocksSinceSyscall == 5000000) &&
              SpinReports < 6) {
            ++SpinReports;
            char Buf[256];
            const int Len = std::snprintf(
              Buf, sizeof(Buf),
              "[fex-spin] tid=%ld blocks=%llu rip=0x%llx prev=0x%llx rsp=0x%llx rax=0x%llx rcx=0x%llx rdx=0x%llx\n",
              GetSpinTraceTid(), static_cast<unsigned long long>(BlocksSinceSyscall),
              static_cast<unsigned long long>(Frame->State.rip), static_cast<unsigned long long>(PrevRIP),
              static_cast<unsigned long long>(Frame->State.gregs[FEXCore::X86State::REG_RSP]),
              static_cast<unsigned long long>(Frame->State.gregs[FEXCore::X86State::REG_RAX]),
              static_cast<unsigned long long>(Frame->State.gregs[FEXCore::X86State::REG_RCX]),
              static_cast<unsigned long long>(Frame->State.gregs[FEXCore::X86State::REG_RDX]));
            WriteSpinTraceLine(Buf, Len);
          }
        }
        PrevRIP = CurrentRIP;
        continue;
      } else if (Reason == static_cast<uint64_t>(WasmExitReason::CallbackReturn) && Mode == DispatchMode::Callback) {
        return Reason;
      } else {
        ERROR_AND_DIE_FMT("Unsupported Wasm block exit reason {}", Reason);
      }
      PrevRIP = CurrentRIP;
    }
  }

  class CallbackStateRestore final {
  public:
    CallbackStateRestore(Core::CpuStateFrame* Frame, uint64_t OriginalRIP, uint64_t OriginalRSP)
      : Frame {Frame}
      , OriginalRIP {OriginalRIP}
      , OriginalRSP {OriginalRSP} {
      if (Frame->SignalHandlerRefCounter == std::numeric_limits<uint32_t>::max()) {
        ERROR_AND_DIE_FMT("Wasm callback nesting counter overflow");
      }
      ++Frame->SignalHandlerRefCounter;
    }

    CallbackStateRestore(const CallbackStateRestore&) = delete;
    CallbackStateRestore& operator=(const CallbackStateRestore&) = delete;

    ~CallbackStateRestore() {
      Frame->State.rip = OriginalRIP;
      Frame->State.gregs[FEXCore::X86State::REG_RSP] = OriginalRSP;
      --Frame->SignalHandlerRefCounter;
    }

  private:
    Core::CpuStateFrame* Frame;
    uint64_t OriginalRIP;
    uint64_t OriginalRSP;
  };
} // namespace

#if defined(ARCHITECTURE_wasm64)
extern "C" long WafexRawLinuxSyscallV2(long Number, long Arg0, long Arg1, long Arg2, long Arg3, long Arg4, long Arg5)
  __attribute__((import_module("linux"), import_name("syscall_flags")));
#endif

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexRawSyscall0(long Number) noexcept {
#if defined(ARCHITECTURE_wasm64)
  return static_cast<uint64_t>(WafexRawLinuxSyscallV2(Number, 0L, 0L, 0L, 0L, 0L, 0L));
#else
  (void)Number;
  return static_cast<uint64_t>(-ENOSYS);
#endif
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexRawSyscall3(long Number, long A0, long A1, long A2) noexcept {
#if defined(ARCHITECTURE_wasm64)
  return static_cast<uint64_t>(WafexRawLinuxSyscallV2(Number, A0, A1, A2, 0L, 0L, 0L));
#else
  (void)Number;
  (void)A0;
  (void)A1;
  (void)A2;
  return static_cast<uint64_t>(-ENOSYS);
#endif
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexRawSyscallFlags(
  long Number, long A0, long A1, long A2, long A3, long A4, long A5) noexcept {
#if defined(ARCHITECTURE_wasm64)
  return static_cast<uint64_t>(WafexRawLinuxSyscallV2(Number, A0, A1, A2, A3, A4, A5));
#else
  (void)Number;
  (void)A0;
  (void)A1;
  (void)A2;
  (void)A3;
  (void)A4;
  (void)A5;
  return static_cast<uint64_t>(-ENOSYS);
#endif
}

extern "C" FEX_DEFAULT_VISIBILITY int32_t WafexFastSyscall(Core::CpuStateFrame* Frame) {
#if !defined(ARCHITECTURE_wasm64)
  (void)Frame;
  return 0;
#else
  const auto* FastCtx = Frame ? reinterpret_cast<const WasmFastSyscallContext*>(Frame->Pointers.ThreadDispatchRemoveCodeEntry) : nullptr;
  if (__builtin_expect(!Frame || Frame != ActiveTailDispatch.Frame || !ActiveTailDispatch.AllowFastSyscall ||
                       (FastCtx ? FastCtx->SudEnabledPtr->load(std::memory_order_acquire) != 0
                                : (WafexHasSyscallUserDispatchEnabled && WafexHasSyscallUserDispatchEnabled() != 0)) ||
                       static_cast<uint64_t>(Frame->State.cs_idx) != Frame->Pointers.DispatcherLoopTopFillSRA ||
                       (FastCtx != nullptr && static_cast<uint64_t>(Frame->State.cs_idx) != FastCtx->ExpectedCsIdx), 0)) {
    return 0;
  }

  const auto GuestArch = static_cast<FEXCore::GuestArch>(Frame->State.GuestExt.GuestArchTag);
  const bool IsArm64Guest = (GuestArch == FEXCore::GuestArch::Arm64);
  if (__builtin_expect(GuestArch == FEXCore::GuestArch::Arm32 ||
                       GuestArch == FEXCore::GuestArch::RiscV64 ||
                       GuestArch == FEXCore::GuestArch::RiscV32 ||
                       GuestArch == FEXCore::GuestArch::X86_32 ||
                       (!IsArm64Guest && !FEX::HLE::WafexIs64BitCodeSegment(Frame, ActiveTailDispatch.ProcessIs64Bit)), 0)) {
    return 0;
  }

  const uint64_t SyscallNum =
    IsArm64Guest ? Frame->State.GuestExt.SyscallNr : Frame->State.gregs[FEXCore::X86State::REG_RAX];
  const uint64_t SignalRestoreGeneration = Frame->WasmSignalRestoreGeneration;
  uint64_t Result = 0;

  auto InvokeHost = [](long Number, long A0 = 0, long A1 = 0, long A2 = 0) noexcept -> uint64_t {
    return static_cast<uint64_t>(WafexRawLinuxSyscallV2(Number, A0, A1, A2, 0L, 0L, 0L));
  };

  auto TranslateFastGuest = [&](uint64_t GuestAddr, uint32_t Width, uint32_t RequiredPerm) noexcept -> void* {
    if (Frame->WasmAddressSpace == nullptr || !Frame->WasmAddressSpace->PermissionsEnabledFast()) {
      return nullptr;
    }
    auto* PageCache = WafexGetThreadGuestMemoryPageCache();
    if (__builtin_expect(!PageCache, 0)) {
      return nullptr;
    }
    if (__builtin_expect(GlobalGuestMemoryRWLock.WriterState.load(std::memory_order_acquire) != 0, 0)) {
      return nullptr;
    }
    const uint64_t Seq = GlobalGuestMemorySeq.load(std::memory_order_acquire);
    if (__builtin_expect((Seq & 1ULL) != 0, 0)) {
      return nullptr;
    }
    const uint64_t Identity = Frame->WasmAddressSpace->GetIdentity();
    const uint64_t HostAddr = PageCache->Lookup(GuestAddr, Width, RequiredPerm, Identity, Seq);
    if (__builtin_expect(HostAddr != 0 && HostAddr <= UINTPTR_MAX, 1)) {
      return reinterpret_cast<void*>(static_cast<uintptr_t>(HostAddr));
    }
    if (GuestAddr < WasmMemoryPageSize || Width == 0) {
      return nullptr;
    }
    const uint64_t PageOffset = GuestAddr & WasmMemoryPageMask;
    if ((PageOffset + Width) > WasmMemoryPageSize) {
      return nullptr;
    }
    if (RequiredPerm == WasmGuestAddressSpace::Write &&
        ActiveTrackedDirtyRangeCount.load(std::memory_order_relaxed) != 0) {
      return nullptr;
    }
    const uint64_t GuestPage = GuestAddr - PageOffset;
    WasmGuestMemoryReadGuard ReadGuard;
    const auto Info = Frame->WasmAddressSpace->TryGetFastPathPageLocked(GuestPage, ReadGuard);
    if (!Info || (Info->Perms & RequiredPerm) != RequiredPerm || Info->HostPage == 0 ||
        Info->HostPage > UINTPTR_MAX - WasmMemoryPageSize) {
      return nullptr;
    }
    const uint64_t LinearBytes = static_cast<uint64_t>(__builtin_wasm_memory_size(0)) << 16;
    if (Info->HostPage > LinearBytes || WasmMemoryPageSize > LinearBytes - Info->HostPage) {
      return nullptr;
    }
    PageCache->Insert(GuestPage, Info->HostPage, Info->Perms, Identity, Seq, RequiredPerm);
    return reinterpret_cast<void*>(static_cast<uintptr_t>(Info->HostPage + PageOffset));
  };

  auto HandleFastClockGettime = [&](uint64_t RawClock, uint64_t GuestOut) noexcept -> bool {
    const clockid_t Clock = static_cast<clockid_t>(static_cast<int32_t>(RawClock));
    if (Clock != CLOCK_MONOTONIC && Clock != CLOCK_REALTIME && Clock != CLOCK_BOOTTIME &&
        Clock != CLOCK_MONOTONIC_COARSE && Clock != CLOCK_REALTIME_COARSE) {
      return false;
    }
    void* HostOut = TranslateFastGuest(GuestOut, 16, WasmGuestAddressSpace::Write);
    if (!HostOut) {
      return false;
    }
    Result = InvokeHost(SYS_clock_gettime, static_cast<long>(Clock), reinterpret_cast<long>(HostOut));
    return true;
  };

  auto HandleFastReadWrite = [&](bool IsRead, uint64_t RawFD, uint64_t GuestBuf, uint64_t Count) noexcept -> bool {
    if (GlobalWasmActiveThreadCount.load(std::memory_order_relaxed) > 1) {
      return false;
    }
    const int FD = static_cast<int>(static_cast<int32_t>(RawFD));
    if (FD < 0) {
      return false;
    }
    const uint32_t Mode = WafexGetFastNonRegularFdMode ? WafexGetFastNonRegularFdMode(Frame, FD) : 0;
    if (!S_ISCHR(Mode) && !S_ISFIFO(Mode)) {
      return false;
    }
    if (Count == 0 || Count > WasmMemoryPageSize) {
      return false;
    }
    const uint32_t Perm = IsRead ? WasmGuestAddressSpace::Write : WasmGuestAddressSpace::Read;
    void* HostBuf = TranslateFastGuest(GuestBuf, static_cast<uint32_t>(Count), Perm);
    if (!HostBuf) {
      return false;
    }
    Result = InvokeHost(IsRead ? SYS_read : SYS_write, static_cast<long>(FD),
                        reinterpret_cast<long>(HostBuf), static_cast<long>(Count));
    if (__builtin_expect(Result == static_cast<uint64_t>(-EBADF), 0)) {
      if (WafexInvalidateFdModeCache) {
        WafexInvalidateFdModeCache(FD);
      }
    }
    return true;
  };

  if (IsArm64Guest) {
    switch (SyscallNum) {
    case 124: // sched_yield
      Result = InvokeHost(SYS_sched_yield);
      break;
    case 172: // getpid
      Result = InvokeHost(SYS_getpid);
      break;
    case 173: // getppid
      Result = InvokeHost(SYS_getppid);
      break;
    case 174: // getuid
      Result = InvokeHost(SYS_getuid);
      break;
    case 175: // geteuid
      Result = InvokeHost(SYS_geteuid);
      break;
    case 176: // getgid
      Result = InvokeHost(SYS_getgid);
      break;
    case 177: // getegid
      Result = InvokeHost(SYS_getegid);
      break;
    case 178: // gettid
      Result = InvokeHost(SYS_gettid);
      break;
    case 113: // clock_gettime
      if (!HandleFastClockGettime(Frame->State.GuestExt.SyscallArgs[0],
                                  Frame->State.GuestExt.SyscallArgs[1])) {
        return 0;
      }
      break;
    case 63: // read
    case 64: // write
      if (!HandleFastReadWrite(SyscallNum == 63,
                               Frame->State.GuestExt.SyscallArgs[0],
                               Frame->State.GuestExt.SyscallArgs[1],
                               Frame->State.GuestExt.SyscallArgs[2])) {
        return 0;
      }
      break;
    default:
      return 0;
    }

    if (__builtin_expect(Frame->WasmSignalRestoreGeneration == SignalRestoreGeneration, 1)) {
      // Arm64 frontend already advances State.rip past SVC #0 before OP_SYSCALL.
      Frame->State.gregs[0] = Result;
    }
    return 1;
  }

  switch (SyscallNum) {
  case 110: // getppid
    Result = InvokeHost(SYS_getppid);
    break;
  case 39: // getpid
    Result = InvokeHost(SYS_getpid);
    break;
  case 102: // getuid
    Result = InvokeHost(SYS_getuid);
    break;
  case 104: // getgid
    Result = InvokeHost(SYS_getgid);
    break;
  case 107: // geteuid
    Result = InvokeHost(SYS_geteuid);
    break;
  case 108: // getegid
    Result = InvokeHost(SYS_getegid);
    break;
  case 186: // gettid
    Result = InvokeHost(SYS_gettid);
    break;
  case 24: // sched_yield
    Result = InvokeHost(SYS_sched_yield);
    break;
  case 228: // clock_gettime
    if (!HandleFastClockGettime(Frame->State.gregs[FEXCore::X86State::REG_RDI],
                                Frame->State.gregs[FEXCore::X86State::REG_RSI])) {
      return 0;
    }
    break;
  case 0: // read
  case 1: // write
    if (!HandleFastReadWrite(SyscallNum == 0,
                             Frame->State.gregs[FEXCore::X86State::REG_RDI],
                             Frame->State.gregs[FEXCore::X86State::REG_RSI],
                             Frame->State.gregs[FEXCore::X86State::REG_RDX])) {
      return 0;
    }
    break;
  default:
    return 0;
  }

  if (__builtin_expect(Frame->WasmSignalRestoreGeneration == SignalRestoreGeneration, 1)) {
    Frame->State.gregs[FEXCore::X86State::REG_RAX] = Result;
    Frame->State.rip += 2;
  }
  return 1;
#endif
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexResolveTailTarget(Core::CpuStateFrame* Frame) {
  if (__builtin_expect(WafexFrameProfileEnabled(), 0)) {
    ++WafexGetThreadFrameProfile().TailSlowCount;
  }
  // ActiveTailDispatch.Frame is non-null only inside Normal RunDispatchLoop
  // (where Frame, Thread, CTX, Manager, Transport, and CurrentWasmGuestFrame
  // are already validated).
  if (__builtin_expect(!Frame || Frame != ActiveTailDispatch.Frame ||
                       Frame->CooperativeDispatchBudget == 0 ||
                       GlobalGuestMemoryRWLock.WriterState.load(std::memory_order_relaxed) != 0 ||
                       (Frame->WasmSyscallDepth | Frame->WasmSignalHandlerDepth |
                        Frame->State.flags[X86State::RFLAG_TF_RAW_LOC]) != 0, 0)) {
    return 0;
  }

  const bool ProcessIs64Bit = ActiveTailDispatch.ProcessIs64Bit;
  const bool TargetIs64BitCS = !ProcessIs64Bit || FEX::HLE::WafexIs64BitCodeSegment(Frame, true);
  // Keep inline TailCache CS expectations and Flat32 pointers synchronized across
  // WoW64 CS=0x33 <-> CS=0x23 transitions so we don't fall out to C++ for the
  // rest of the 4096-block dispatch slice.
  if (__builtin_expect(static_cast<uint64_t>(Frame->State.cs_idx) != Frame->Pointers.DispatcherLoopTopFillSRA, 0)) {
    if (!TargetIs64BitCS && Frame->Pointers.ThreadStopHandlerSpillSRA == 0 &&
        Frame->WasmAddressSpace != nullptr && Frame->WasmAddressSpace->PermissionsEnabledFast()) {
      // Return once to the outer dispatcher so Flat32 tables are lazily allocated
      // outside WasmGuestMemoryJitReadScope.
      return 0;
    }
    Frame->Pointers.DispatcherLoopTopFillSRA = static_cast<uint64_t>(Frame->State.cs_idx);
    Frame->Pointers.ThreadPauseHandlerSpillSRA =
      (ProcessIs64Bit && !TargetIs64BitCS) ? FEX::HLE::WafexCompat32CacheTag : 0ULL;
#if defined(ARCHITECTURE_wasm64)
    if (ProcessIs64Bit && !TargetIs64BitCS) {
      ActiveTailDispatch.AllowFastSyscall = false;
      Frame->Pointers.ThreadDispatchRemoveCodeEntry = 0;
    }
#endif
  }
  const uint64_t RIP = FEX::HLE::WafexNormalizeCodeSegmentRIP(Frame, ProcessIs64Bit, Frame->State.rip);
  // Tag WoW64 compat32 (CS=0x23) keys with bit 63 so blocks can use the tail
  // cache without aliasing 64-bit blocks at identical low-4GB RIPs.
  const uint64_t CacheKey = FEX::HLE::WafexCodeCacheKey(Frame, ProcessIs64Bit, RIP);
  const uint64_t EpochBefore = GlobalWasmTailCacheEpoch.load(std::memory_order_acquire);
  if (const uint64_t CachedSlot = ThreadWasmTailCache.Lookup(CacheKey, EpochBefore); CachedSlot != 0) {
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
    ActiveTailDispatch.Transport->MarkUsed(CachedSlot);
#endif
    return CachedSlot;
  }

  auto* Thread = Frame->Thread;
  if (!Thread || !Thread->CTX || !Thread->LookupCache || !ActiveTailDispatch.Manager) {
    return 0;
  }
  const auto RestoreGeneration = Frame->WasmSignalRestoreGeneration;
  uint64_t Slot {};
  {
    WasmGuestMemorySuspendJitReadScope SuspendJitRead;
    auto Lock = GuardSignalDeferringSection<std::shared_lock>(Thread->CTX->GetCodeInvalidationMutex(), Thread);
    // Invalidation removes entries from this lookup. Generation retirement
    // belongs to the thread owning the active code manager.
    if (auto Cached = Thread->LookupCache->FindWasmBlock(Thread, CacheKey)) {
      Slot = ActiveTailDispatch.Manager->ResolveFunction(*Cached).value_or(0);
    }
  }
  if (Frame->WasmSignalRestoreGeneration != RestoreGeneration ||
      FEX::HLE::WafexNormalizeCodeSegmentRIP(Frame, ProcessIs64Bit, Frame->State.rip) != RIP) {
    return 0;
  }
  const uint64_t EpochAfter = GlobalWasmTailCacheEpoch.load(std::memory_order_acquire);
  ThreadWasmTailCache.Insert(CacheKey, Slot, EpochBefore, EpochAfter);
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
  if (Slot != 0) {
    ActiveTailDispatch.Transport->MarkUsed(Slot);
  }
#endif
  return Slot;
}

Dispatcher::Dispatcher(Context::ContextImpl* Context) : CTX {Context} {
#if defined(ARCHITECTURE_wasm64)
  if (WafexInstallThreadPool != nullptr) {
    WafexInstallThreadPool();
  }
#endif
}

Dispatcher::~Dispatcher() {
#if defined(ARCHITECTURE_wasm64)
  if (WafexShutdownThreadPool != nullptr) {
    WafexShutdownThreadPool();
  }
#endif
}

fextl::unique_ptr<Dispatcher> Dispatcher::Create(Context::ContextImpl* Context) {
  return fextl::make_unique<Dispatcher>(Context);
}

void Dispatcher::InitThreadPointers(Core::InternalThreadState*) {
  // This backend uses materialized frame state. ARM dispatcher pointers and
  // register fallback stubs are not part of its generated-code contract.
}

void Dispatcher::ExecuteDispatch(Core::CpuStateFrame* Frame) {
  (void)RunDispatchLoop(CTX, Frame, DispatchMode::Normal);
}

void Dispatcher::ExecuteJITCallback(Core::CpuStateFrame* Frame, uint64_t RIP) {
  if (!CTX || !Frame || !Frame->Thread) {
    ERROR_AND_DIE_FMT("Wasm JIT callback requires a valid context, frame, and thread");
  }

  auto* Thread = Frame->Thread;
  if (Thread->CTX != CTX || Thread->CurrentFrame != Frame) {
    ERROR_AND_DIE_FMT("Wasm callback frame does not belong to the active thread");
  }

  const bool Is64BitMode =
    FEX::HLE::WafexIs64BitCodeSegment(Frame, CTX->Config.Is64BitMode);
  const uint64_t CallbackReturnAddress = Frame->Pointers.ThunkCallbackRet;
  const uint64_t OriginalRIP = Frame->State.rip;
  const uint64_t OriginalRSP = Frame->State.gregs[FEXCore::X86State::REG_RSP];
  if (CallbackReturnAddress == 0) {
    ERROR_AND_DIE_FMT("Wasm callback return trampoline is not initialized");
  }

  if (!Is64BitMode && (RIP > std::numeric_limits<uint32_t>::max() ||
                       OriginalRIP > std::numeric_limits<uint32_t>::max() ||
                       OriginalRSP > std::numeric_limits<uint32_t>::max() ||
                       CallbackReturnAddress > std::numeric_limits<uint32_t>::max())) {
    ERROR_AND_DIE_FMT("Wasm 32-bit callback address cannot be represented in guest state");
  }

  const uint64_t StackAdjustment = Is64BitMode ? 16 : 12;
  const uint64_t ReturnAddressSize = Is64BitMode ? sizeof(uint64_t) : sizeof(uint32_t);
  if (OriginalRSP < StackAdjustment) {
    ERROR_AND_DIE_FMT("Wasm callback stack pointer underflows while pushing return address");
  }
  const uint64_t CallbackRSP = OriginalRSP - StackAdjustment;
  if (ReturnAddressSize > StackAdjustment) {
    ERROR_AND_DIE_FMT("Wasm callback return address exceeds its stack adjustment");
  }

  CallbackStateRestore Restore {Frame, OriginalRIP, OriginalRSP};
  WasmGuestExecutionScope GuestExecution {Frame};
  if (Is64BitMode) {
    WafexMemoryStore(CallbackRSP, CallbackReturnAddress, Frame, sizeof(CallbackReturnAddress));
  } else {
    const uint32_t CallbackReturnAddress32 = static_cast<uint32_t>(CallbackReturnAddress);
    WafexMemoryStore(CallbackRSP, CallbackReturnAddress32, Frame, sizeof(CallbackReturnAddress32));
  }
  if (Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
    // Op_Thunk observes the pending guest fault after this import returns and
    // exits the outer dispatch loop through its normal GuestFault path.
    return;
  }

  Frame->State.gregs[FEXCore::X86State::REG_RSP] = CallbackRSP;
  Frame->State.rip = RIP;

  const uint64_t Reason = RunDispatchLoop(CTX, Frame, DispatchMode::Callback);
  if (Reason == static_cast<uint64_t>(WasmExitReason::Stop)) {
    // This callback API is void and can't unwind its host caller. Let its
    // state-restoring guard run; the enclosing dispatcher sees sticky Stop
    // before it compiles or executes another guest block.
    return;
  }
  if (Reason != static_cast<uint64_t>(WasmExitReason::CallbackReturn)) {
    ERROR_AND_DIE_FMT("Wasm callback returned with unexpected exit reason {}", Reason);
  }
}

uint64_t Dispatcher::ExecuteSignalHandler(Core::CpuStateFrame* Frame) {
  if (!CTX || !Frame || !Frame->Thread) {
    ERROR_AND_DIE_FMT("Wasm signal-handler dispatch requires a valid context, frame, and thread");
  }

  auto* Thread = Frame->Thread;
  if (Thread->CTX != CTX || Thread->CurrentFrame != Frame) {
    ERROR_AND_DIE_FMT("Wasm signal-handler frame does not belong to the active thread");
  }
  if (Frame->WasmSignalHandlerDepth == 0) {
    ERROR_AND_DIE_FMT("Wasm signal-handler dispatch requires an active handler");
  }

  // The signal controller owns RIP/RSP and signal-frame reconstruction. This
  // path only executes the already-installed guest handler until it returns.
  return RunDispatchLoop(CTX, Frame, DispatchMode::SignalHandler);
}

extern "C" FEX_DEFAULT_VISIBILITY void WafexResetDispatcherThreadState() noexcept {
  FEXCore::CPU::ActiveTailDispatch = {};
#if defined(ARCHITECTURE_wasm64)
  FEXCore::CPU::ThreadFastSyscallContext = {};
#endif
  FEXCore::CPU::DeferredWasmSignalExit = {};
#if defined(ARCHITECTURE_wasm64) || defined(__wasm64__) || defined(__wasm__)
  FEXCore::CPU::GuestMemorySignalDeferralDetail::Depth.store(0, std::memory_order_relaxed);
#endif
}

SignalDelegatorConfig Dispatcher::MakeSignalDelegatorConfig() const {
  // No native code ranges, SRA registers or host-PC restart stubs exist.
  return {};
}
} // namespace FEXCore::CPU
