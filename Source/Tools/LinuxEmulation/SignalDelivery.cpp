// SPDX-License-Identifier: MIT

#include "Interface/Core/Runtime/FlattenedSignal.h"
#include "Tools/LinuxEmulation/SignalSyscall.h"
#include "Tools/LinuxEmulation/SignalContext.h"
#include "Interface/Core/Helpers/FPControl.h"
#include "Interface/Core/Runtime/GuestThreadSegments.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "Tools/LinuxEmulation/SignalXStateReturn.h"
#include "Tools/LinuxEmulation/TemporarySignalMask.h"
#include "Interface/Core/Helpers/X87ControlWord.h"
#include "LinuxSyscalls/SignalDelegator.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/ThreadManager.h"

#include <ArchHelpers/UContext.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/GuestArch.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include "Interface/Core/Dispatcher/ExitReason.h"
#include <FEXCore/Utils/LogManager.h>

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include <vector>

#if defined(ARCHITECTURE_wasm64)
namespace FEX::HLE {
void WafexApplyHostSignalMaskIfChanged(uint64_t Mask);
void WafexApplyHostSignalMaskIfChanged(uint64_t HostMask, uint64_t InstalledHostHandlerMask);
void WafexFlushDeferredHostSignalMask();
void WafexNoteAppliedHostSignalMask(uint64_t Mask) noexcept;
void WafexInvalidateHostSignalMaskCache() noexcept;

namespace {
  constexpr uint64_t UnmaskableGuestSignals = (uint64_t {1} << (SIGKILL - 1)) | (uint64_t {1} << (SIGSTOP - 1));
  constexpr unsigned long KnownSyscallFlags = WasmSignals::ValidSyscall | WasmSignals::RestartSyscall;
  thread_local std::optional<uint64_t> SavedSyscallSignalMask;

  uint64_t FilterGuestSignalMask(uint64_t Mask) {
    return Mask & ~UnmaskableGuestSignals;
  }

  class HostSignalMaskScope final {
  public:
    explicit HostSignalMaskScope(int SavedErrno)
      : CurrentMask {std::numeric_limits<uint64_t>::max()}
      , EntryErrno {SavedErrno} {
      const uint64_t AllSignals = std::numeric_limits<uint64_t>::max();
      const long Result = ::syscall(static_cast<long>(SYS_rt_sigprocmask), static_cast<long>(SIG_BLOCK),
                                    static_cast<long>(reinterpret_cast<uintptr_t>(&AllSignals)),
                                    static_cast<long>(reinterpret_cast<uintptr_t>(&EntryMask)),
                                    static_cast<long>(sizeof(EntryMask)), 0L, 0L);
      if (Result < 0) {
        const int Error = errno;
        ERROR_AND_DIE_FMT("Failed to block host signals for guest signal delivery: {}", Error);
      }
      WafexInvalidateHostSignalMaskCache();
    }

    HostSignalMaskScope(const HostSignalMaskScope&) = delete;
    HostSignalMaskScope& operator=(const HostSignalMaskScope&) = delete;

    void Set(uint64_t Mask) {
      if (Mask == CurrentMask) {
        return;
      }
      const long Result = ::syscall(static_cast<long>(SYS_rt_sigprocmask), static_cast<long>(SIG_SETMASK),
                                    static_cast<long>(reinterpret_cast<uintptr_t>(&Mask)), 0L,
                                    static_cast<long>(sizeof(Mask)), 0L, 0L);
      if (Result < 0) {
        const int Error = errno;
        ERROR_AND_DIE_FMT("Failed to set host signal mask for guest signal delivery: {}", Error);
      }
      CurrentMask = Mask;
      WafexNoteAppliedHostSignalMask(Mask);
    }

    void BlockAll() {
      const uint64_t AllSignals = std::numeric_limits<uint64_t>::max();
      Set(AllSignals);
    }

    void KeepMaskOnExit(uint64_t Mask) noexcept {
      EntryMask = Mask;
    }

    ~HostSignalMaskScope() {
      if (EntryMask != CurrentMask) {
        const long Result = ::syscall(static_cast<long>(SYS_rt_sigprocmask), static_cast<long>(SIG_SETMASK),
                                      static_cast<long>(reinterpret_cast<uintptr_t>(&EntryMask)), 0L,
                                      static_cast<long>(sizeof(EntryMask)), 0L, 0L);
        if (Result < 0) {
          const int Error = errno;
          ERROR_AND_DIE_FMT("Failed to restore host signal mask after guest signal delivery: {}", Error);
        }
      }
      WafexNoteAppliedHostSignalMask(EntryMask);
      errno = EntryErrno;
    }

  private:
    uint64_t EntryMask {};
    uint64_t CurrentMask {};
    int EntryErrno {};
  };

  struct FrameStateScope final {
    explicit FrameStateScope(FEXCore::Core::CpuStateFrame* Frame)
      : Frame {Frame}
      , InSyscallInfo {Frame->InSyscallInfo}
      , SignalHandlerRefCounter {Frame->SignalHandlerRefCounter}
      , SynchronousFaultData {Frame->SynchronousFaultData}
      , WasmSignalHandlerDepth {Frame->WasmSignalHandlerDepth}
      , WasmSyscallDepth {Frame->WasmSyscallDepth}
      , WasmFPControl {Frame->WasmFPControl}
      , WasmMemoryFaultAddress {Frame->WasmMemoryFaultAddress} {}

    FrameStateScope(const FrameStateScope&) = delete;
    FrameStateScope& operator=(const FrameStateScope&) = delete;

    ~FrameStateScope() {
      Frame->InSyscallInfo = InSyscallInfo;
      Frame->SignalHandlerRefCounter = SignalHandlerRefCounter;
      Frame->SynchronousFaultData = SynchronousFaultData;
      Frame->WasmSignalHandlerDepth = WasmSignalHandlerDepth;
      Frame->WasmSyscallDepth = WasmSyscallDepth;
      Frame->WasmFPControl = WasmFPControl;
      Frame->WasmMemoryFaultAddress = WasmMemoryFaultAddress;
    }

    FEXCore::Core::CpuStateFrame* Frame;
    uint64_t InSyscallInfo;
    uint32_t SignalHandlerRefCounter;
    FEXCore::Core::CpuStateFrame::SynchronousFaultDataStruct SynchronousFaultData;
    uint32_t WasmSignalHandlerDepth;
    uint32_t WasmSyscallDepth;
    uint32_t WasmFPControl;
    uint64_t WasmMemoryFaultAddress;
  };

  void StoreHostSignalMask(ucontext_t* HostContext, uint64_t Mask) {
    if (!HostContext) {
      ERROR_AND_DIE_FMT("Guest signal delivery requires a host ucontext");
    }
    // Linux's kernel sigset ABI uses the first 64 bits of libc's larger sigset_t.
    std::memcpy(&HostContext->uc_sigmask, &Mask, sizeof(Mask));
  }

  uint64_t IncrementGuestRIP(uint64_t RIP, bool Is64BitMode) {
    if (Is64BitMode) {
      return RIP + 2;
    }
    return static_cast<uint32_t>(static_cast<uint32_t>(RIP) + 2U);
  }

  uint64_t RestoreGuestMXCSRStickyBits(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestUContextAddress) {
    if (GuestUContextAddress == 0 || GuestUContextAddress > std::numeric_limits<uintptr_t>::max() - sizeof(FEXCore::x86_64::ucontext_t)) {
      ERROR_AND_DIE_FMT("The guest x86-64 ucontext address is outside its address range while restoring MXCSR sticky flags");
    }
    FEXCore::x86_64::ucontext_t GuestUContext {};
    if (Wasm64CopyFromUser(&GuestUContext, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestUContextAddress)),
                            sizeof(GuestUContext)) != 0) {
      ERROR_AND_DIE_FMT("Could not read the guest x86-64 ucontext while restoring MXCSR sticky flags");
    }

    const auto* const GuestFPStateAddress = GuestUContext.uc_mcontext.fpregs;
    if (!GuestFPStateAddress) {
      ERROR_AND_DIE_FMT("The guest x86-64 ucontext has no floating-point state while restoring MXCSR sticky flags");
    }

    // The extended xstate starts with this 512-byte legacy FXSAVE prefix.
    // Read it through the user-memory helper; fpregs is a guest pointer.
    FEXCore::x86_64::_libc_fpstate GuestFPState {};
    if (Wasm64CopyFromUser(&GuestFPState, GuestFPStateAddress, sizeof(GuestFPState)) != 0) {
      ERROR_AND_DIE_FMT("Could not read the guest x86-64 fpstate while restoring MXCSR sticky flags");
    }

    // RestoreFrame_x64 retains the established valid/control-bit mask but
    // currently clears MXCSR's six sticky exception bits.
    Frame->State.mxcsr = (Frame->State.mxcsr & 0xFFC0U) | (GuestFPState.mxcsr & 0x003FU);
    return reinterpret_cast<uintptr_t>(GuestFPStateAddress);
  }

  uint32_t RestoreGuestMXCSRStickyBits32(FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestFPStateAddress, const char* FrameKind) {
    static_assert(sizeof(FEXCore::x86::_libc_fpstate) == 624);
    static_assert(offsetof(FEXCore::x86::_libc_fpstate, mxcsr) == 136);
    static_assert(offsetof(FEXCore::x86::xstate, fpstate) == 0);

    if (GuestFPStateAddress == 0) {
      ERROR_AND_DIE_FMT("The guest i386 {} signal frame has no floating-point state", FrameKind);
    }

    // i386 signal frames use the 624-byte compat fpstate prefix, even when
    // the restore path separately consumes the larger XSAVE tail for AVX.
    FEXCore::x86::_libc_fpstate GuestFPState {};
    if (Wasm64CopyFromUser(&GuestFPState, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestFPStateAddress)),
                            sizeof(GuestFPState)) != 0) {
      ERROR_AND_DIE_FMT("Could not read the guest i386 {} fpstate while restoring MXCSR sticky flags", FrameKind);
    }

    Frame->State.mxcsr = (Frame->State.mxcsr & 0xFFC0U) | (GuestFPState.mxcsr & 0x003FU);
    return GuestFPStateAddress;
  }

  uint32_t ReadGuestFPStateAddress32(uint64_t GuestFrameAddress, size_t Offset, const char* FrameKind) {
    static_assert(sizeof(FEXCore::x86::siginfo_t) == 128);
    static_assert(offsetof(FEXCore::x86::sigcontext, fpstate) == 76);
    static_assert(offsetof(FEXCore::x86::ucontext_t, uc_mcontext) == 20);
    static_assert(offsetof(FEXCore::x86::mcontext_t, fpregs) == 76);

    if (GuestFrameAddress == 0 || GuestFrameAddress > UINT32_MAX || Offset > UINT32_MAX - GuestFrameAddress ||
        GuestFrameAddress + Offset > UINT32_MAX - (sizeof(uint32_t) - 1)) {
      ERROR_AND_DIE_FMT("The guest i386 {} signal frame fpstate pointer is outside its address range", FrameKind);
    }

    uint32_t GuestFPStateAddress {};
    const uint64_t PointerAddress = GuestFrameAddress + Offset;
    if (Wasm64CopyFromUser(&GuestFPStateAddress, reinterpret_cast<const void*>(static_cast<uintptr_t>(PointerAddress)),
                            sizeof(GuestFPStateAddress)) != 0) {
      ERROR_AND_DIE_FMT("Could not read the guest i386 {} signal frame fpstate pointer", FrameKind);
    }
    return GuestFPStateAddress;
  }

  uint32_t RestoreGuestMXCSRStickyBits32Legacy(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestFrameAddress) {
    // SigFrame_i32 is {pretcode, signal, sigcontext, ...}; fpstate is the
    // sigcontext field following the 19 32-bit general-register slots.
    constexpr size_t FPStatePointerOffset = 2 * sizeof(uint32_t) + offsetof(FEXCore::x86::sigcontext, fpstate);
    static_assert(FPStatePointerOffset == 84);
    return RestoreGuestMXCSRStickyBits32(Frame, ReadGuestFPStateAddress32(GuestFrameAddress, FPStatePointerOffset, "legacy"), "legacy");
  }

  uint32_t RestoreGuestMXCSRStickyBits32RT(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestFrameAddress) {
    // RTSigFrame_i32 starts with four 32-bit words, then siginfo_t and the
    // 32-bit ucontext. The fpregs pointer is in ucontext.mcontext.
    constexpr size_t FPStatePointerOffset = 4 * sizeof(uint32_t) + sizeof(FEXCore::x86::siginfo_t) +
                                           offsetof(FEXCore::x86::ucontext_t, uc_mcontext) +
                                           offsetof(FEXCore::x86::mcontext_t, fpregs);
    static_assert(FPStatePointerOffset == 240);
    return RestoreGuestMXCSRStickyBits32(Frame, ReadGuestFPStateAddress32(GuestFrameAddress, FPStatePointerOffset, "realtime"),
                                         "realtime");
  }

  struct FlattenedSignalEntry final {
    FEXCore::Core::InternalThreadState* Thread {};
    SignalDelegator* Delegator {};
    FEXCore::Context::Context* CTX {};
    ArchHelpers::Context::ContextBackup Backup {};
    uint64_t ExpectedHandlerRestoreRSP {};
    uint32_t WasmFPControl {};
    bool Is64Bit {};
    bool IsArm64 {};
    bool IsRealtime32 {};
    bool SupportsAVX {};
    bool FrameUsesAltStack {};
    uint64_t (*RestoreFn)(FlattenedSignalEntry&, FEXCore::Core::CpuStateFrame*) {};
  };

  struct Arm64FpsimdContext {
    uint32_t magic;
    uint32_t size;
    uint32_t fpsr;
    uint32_t fpcr;
    uint64_t vregs[32][2];
  };
  static_assert(sizeof(Arm64FpsimdContext) == 528);

  struct Arm64MContext {
    uint64_t fault_address;
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
    alignas(16) uint8_t reserved[4096];
  };
  static_assert(offsetof(Arm64MContext, regs) == 8);
  static_assert(offsetof(Arm64MContext, sp) == 256);
  static_assert(offsetof(Arm64MContext, pc) == 264);
  static_assert(offsetof(Arm64MContext, pstate) == 272);
  static_assert(offsetof(Arm64MContext, reserved) == 288);

  struct Arm64StackT {
    uint64_t ss_sp;
    int32_t ss_flags;
    uint32_t pad;
    uint64_t ss_size;
  };
  static_assert(sizeof(Arm64StackT) == 24);

  struct Arm64UContext {
    uint64_t uc_flags;
    uint64_t uc_link;
    Arm64StackT uc_stack;
    uint64_t uc_sigmask[16];
    uint64_t pad_mcontext;
    Arm64MContext uc_mcontext;
  };
  static_assert(offsetof(Arm64UContext, uc_stack) == 16);
  static_assert(offsetof(Arm64UContext, uc_sigmask) == 40);
  static_assert(offsetof(Arm64UContext, uc_mcontext) == 176);
  static_assert(sizeof(Arm64UContext) == 4560);

  struct Arm64RTSigFrame {
    uint8_t info[128];
    Arm64UContext uc;
  };
  static_assert(sizeof(Arm64RTSigFrame) == 4688);
  static_assert(sizeof(Arm64RTSigFrame) % 16 == 0);

  constexpr uint32_t Arm64FpsimdMagic = 0x46508001U;

  uint64_t GetOrCreateArm64SigreturnTrampoline(FEXCore::Core::CpuStateFrame* Frame) {
    static thread_local const void* CachedAS = nullptr;
    static thread_local uint64_t CachedTrampoline = 0;
    if (Frame->WasmAddressSpace != nullptr && CachedAS == Frame->WasmAddressSpace && CachedTrampoline != 0) {
      return CachedTrampoline;
    }
    auto* Handler = _SyscallHandler;
    if (!Handler) {
      ERROR_AND_DIE_FMT("Arm64 signal trampoline requires an active SyscallHandler");
    }
    void* Mapping = Handler->GuestMmap(Frame->Thread, nullptr, 4096, PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    const uint64_t Addr = reinterpret_cast<uintptr_t>(Mapping);
    if (!Mapping || static_cast<int64_t>(Addr) < 0) {
      ERROR_AND_DIE_FMT("Failed to allocate Arm64 rt_sigreturn trampoline page");
    }
    const uint32_t Code[2] = {
      0xd2801168U, // mov x8, #139 (__NR_rt_sigreturn)
      0xd4000001U, // svc #0
    };
    if (Wasm64CopyToUser(Mapping, Code, sizeof(Code)) != 0) {
      ERROR_AND_DIE_FMT("Failed to write Arm64 rt_sigreturn trampoline");
    }
    (void)Handler->GuestMprotect(Frame->Thread, Mapping, 4096, PROT_READ | PROT_EXEC);
    CachedAS = Frame->WasmAddressSpace;
    CachedTrampoline = Addr;
    return Addr;
  }

  thread_local std::vector<std::unique_ptr<FlattenedSignalEntry>> FlattenedSignalStack;

  void ApplyWasmHostSignalMask(uint64_t Mask) {
    WafexApplyHostSignalMaskIfChanged(Mask);
  }

  template<typename RestoreFn64, typename RestoreFn32RT, typename RestoreFn32Legacy, typename RestoreAltStackFn>
  uint64_t RestoreSignalContextCommon(FEXCore::Context::Context* CTX, FEXCore::Core::InternalThreadState* Thread,
                                      ThreadStateObject* ThreadObject, FEXCore::Core::CpuStateFrame* Frame,
                                      ArchHelpers::Context::ContextBackup& Backup, uint32_t& SavedWasmFPControl,
                                      bool Is64Bit, bool IsRealtime32, bool SupportsAVX, void* HostUContext,
                                      RestoreFn64&& DoRestore64, RestoreFn32RT&& DoRestore32RT,
                                      RestoreFn32Legacy&& DoRestore32Legacy, RestoreAltStackFn&& DoRestoreAltStack) {
    const uint64_t HandlerRestoreRSP = Frame->State.gregs[FEXCore::X86State::REG_RSP];
    uint64_t GuestContextAddress = HandlerRestoreRSP;
    if (!Is64Bit) {
      const uint64_t ContextOffset = IsRealtime32 ? sizeof(uint32_t) : 2 * sizeof(uint32_t);
      const uint32_t HandlerRestoreRSP32 = static_cast<uint32_t>(HandlerRestoreRSP);
      if (HandlerRestoreRSP32 < ContextOffset) {
        ERROR_AND_DIE_FMT("32-bit guest signal return context address underflows");
      }
      GuestContextAddress = HandlerRestoreRSP32 - ContextOffset;
    }

    std::memcpy(&Frame->State, &Backup.GuestState, sizeof(Frame->State));
    Frame->InSyscallInfo = Backup.InSyscallInfo;
    Backup.UContextLocation = GuestContextAddress;
    if (Is64Bit) {
      DoRestore64(Thread, &Backup, Frame, HostUContext);
      (void)FEX::HLE::WafexApplyCodeSegmentTransition(Frame, Frame->State.cs_idx, Frame->State.rip);
      const uint64_t GuestFPStateAddress = RestoreGuestMXCSRStickyBits(Frame, Backup.UContextLocation);
      if (SupportsAVX) {
        const int RestoreError = WafexRestoreSignalYMM64(CTX, Thread, GuestFPStateAddress);
        if (RestoreError != 0) {
          ERROR_AND_DIE_FMT("Could not restore guest x86-64 YMM signal state: {}", RestoreError);
        }
      }
    } else if (IsRealtime32) {
      DoRestore32RT(Thread, &Backup, Frame, HostUContext);
      const uint32_t GuestFPStateAddress = RestoreGuestMXCSRStickyBits32RT(Frame, Backup.UContextLocation);
      if (SupportsAVX) {
        const int RestoreError = WafexRestoreSignalYMM32(CTX, Thread, GuestFPStateAddress);
        if (RestoreError != 0) {
          ERROR_AND_DIE_FMT("Could not restore guest i386 YMM signal state: {}", RestoreError);
        }
      }
    } else {
      DoRestore32Legacy(Thread, &Backup, Frame, HostUContext);
      const uint32_t GuestFPStateAddress = RestoreGuestMXCSRStickyBits32Legacy(Frame, Backup.UContextLocation);
      if (SupportsAVX) {
        const int RestoreError = WafexRestoreSignalYMM32(CTX, Thread, GuestFPStateAddress);
        if (RestoreError != 0) {
          ERROR_AND_DIE_FMT("Could not restore guest i386 YMM signal state: {}", RestoreError);
        }
      }
    }

    Frame->State.FCW = FEXCore::CPU::Wasm64::X87ControlWord::Normalize(Frame->State.FCW);
    SavedWasmFPControl = FEXCore::CPU::Wasm64::RestoreExecutionFPControl(SavedWasmFPControl, Backup.GuestState, Frame->State);
    Frame->WasmFPControl = SavedWasmFPControl;

    if (Is64Bit || IsRealtime32) {
      DoRestoreAltStack(ThreadObject, GuestContextAddress, IsRealtime32);
    }

    const uint64_t RestoredGuestMask = FilterGuestSignalMask(Backup.sa_mask);
    ThreadObject->SignalInfo.CurrentSignalMask.Val = RestoredGuestMask;
    return RestoredGuestMask;
  }

} // namespace

bool SignalDelegator::HandleDispatcherGuestSignal(FEXCore::Core::InternalThreadState* Thread, int Signal, void* info, void* ucontext,
                                                  GuestSigAction* GuestAction, stack_t* GuestStack) {
  const int EntryErrno = errno;
  if (!Thread || !Thread->CurrentFrame || !info || !ucontext || !GuestAction || !GuestStack) {
    ERROR_AND_DIE_FMT("Wasm guest signal delivery received an incomplete signal context");
  }

  HostSignalMaskScope HostMaskScope {EntryErrno};

  auto* Frame = Thread->CurrentFrame;
  auto* ThreadObject = ThreadManager::GetStateObjectFromFEXCoreThread(Thread);
  if (!ThreadObject || ThreadObject->Thread != Thread || Thread->CTX != CTX || Frame->Thread != Thread) {
    ERROR_AND_DIE_FMT("Wasm guest signal delivery received a mismatched thread frame");
  }
  if (Signal <= 0 || Signal > 64) {
    ERROR_AND_DIE_FMT("Wasm guest signal number {} is outside the guest signal set", Signal);
  }

  const bool HasKernelSignalFrame = ThreadObject->SignalInfo.WasmKernelSignalFrameAvailable;
  const bool FlattenSignal = true;
  std::optional<FrameStateScope> FrameScope;
  if (!FlattenSignal && HasKernelSignalFrame) {
    FrameScope.emplace(Frame);
  }

  const bool IsArm64Guest =
    (static_cast<FEXCore::GuestArch>(Frame->State.GuestExt.GuestArchTag) == FEXCore::GuestArch::Arm64);
  const bool Is64Bit = IsArm64Guest ? true : Is64BitMode;
  const bool IsRealtime32 = !Is64Bit && (GuestAction->sa_flags & SA_SIGINFO) == SA_SIGINFO;
  auto* HostSigInfo = static_cast<siginfo_t*>(info);
  auto* HostContext = static_cast<ucontext_t*>(ucontext);

  ArchHelpers::Context::ContextBackup Backup {};
  std::memcpy(&Backup.GuestState, &Frame->State, sizeof(Frame->State));
  const uint32_t SavedEntryWasmFPControl = Frame->WasmFPControl;
  const uint64_t CurrentGuestMask = FilterGuestSignalMask(ThreadObject->SignalInfo.CurrentSignalMask.Val);
  const bool TemporarySyscallMask = SavedSyscallSignalMask.has_value();
  if (SavedSyscallSignalMask.has_value()) {
    Backup.sa_mask = FilterGuestSignalMask(*SavedSyscallSignalMask);
    SavedSyscallSignalMask.reset();
  } else {
    Backup.sa_mask = CurrentGuestMask;
  }
  const uint64_t GuestOriginalRIP = Is64Bit ? Frame->State.rip : static_cast<uint32_t>(Frame->State.rip);
  const uint64_t GuestOriginalRAX = IsArm64Guest ? Frame->State.gregs[0]
                                    : (Is64Bit ? Frame->State.gregs[FEXCore::X86State::REG_RAX]
                                               : static_cast<uint32_t>(Frame->State.gregs[FEXCore::X86State::REG_RAX]));
  Backup.InSyscallInfo = Frame->InSyscallInfo;
  Backup.Signal = Signal;
  Backup.Flags = 0;
  Backup.FaultToTopAndGeneratedException = Frame->SynchronousFaultData.FaultToTopAndGeneratedException;

  const uint64_t OriginalRIP = GuestOriginalRIP;
  const uint64_t OriginalRAX = GuestOriginalRAX;
  const uint32_t OriginalSyscallDepth = Frame->WasmSyscallDepth;
  WasmSignals::SignalSyscallState SyscallSnapshot {};
  if (HasKernelSignalFrame) {
    if (WasmSignals::WafexSignalSyscallABI() != 1) {
      ERROR_AND_DIE_FMT("Unsupported Wasm signal-syscall ABI version");
    }
    if (WasmSignals::WafexSignalSyscallFrame(&SyscallSnapshot) != 0) {
      ERROR_AND_DIE_FMT("Failed to snapshot the interrupted Wasm guest syscall");
    }
    if ((SyscallSnapshot.Flags & ~KnownSyscallFlags) != 0 ||
        ((SyscallSnapshot.Flags & WasmSignals::RestartSyscall) != 0 &&
         (SyscallSnapshot.Flags & WasmSignals::ValidSyscall) == 0)) {
      ERROR_AND_DIE_FMT("Wasm signal-syscall snapshot has invalid flags {:#x}", SyscallSnapshot.Flags);
    }
    if ((SyscallSnapshot.Flags & WasmSignals::ValidSyscall) == 0 && SyscallSnapshot.Result != 0) {
      ERROR_AND_DIE_FMT("Wasm signal-syscall polling snapshot without a syscall must have a zero result");
    }
  }

  const bool HasKernelSyscall = HasKernelSignalFrame && (SyscallSnapshot.Flags & WasmSignals::ValidSyscall) != 0;
  // A retained signal can be dispatched synthetically while sigsuspend is
  // still executing. It has no kernel signal frame to snapshot or finish, but
  // its guest frame must resume after the syscall with EINTR.
  const bool SyntheticSuspend = !HasKernelSignalFrame && TemporarySyscallMask && OriginalSyscallDepth != 0;
  const bool HasInterruptedSyscall = (HasKernelSyscall && OriginalSyscallDepth != 0) || SyntheticSuspend;
  const bool RestartInterruptedSyscall = HasKernelSyscall && (SyscallSnapshot.Flags & WasmSignals::RestartSyscall) != 0;
  uint64_t ExpectedReturnRIP = OriginalRIP;
  uint64_t ExpectedReturnRAX = Is64Bit ? OriginalRAX : static_cast<uint32_t>(OriginalRAX);
  if (HasInterruptedSyscall) {
    if (RestartInterruptedSyscall) {
      ExpectedReturnRIP = IsArm64Guest ? (OriginalRIP - 4) : OriginalRIP;
      ExpectedReturnRAX = OriginalRAX;
    } else {
      ExpectedReturnRIP = IsArm64Guest ? OriginalRIP : IncrementGuestRIP(OriginalRIP, Is64Bit);
      const auto Result = SyntheticSuspend ? -EINTR : SyscallSnapshot.Result;
      ExpectedReturnRAX = Is64Bit ? static_cast<uint64_t>(Result) : static_cast<uint32_t>(Result);
    }
  }
  Backup.OriginalRIP = ExpectedReturnRIP;

  const uint32_t EFlags = IsArm64Guest ? 0U : CTX->ReconstructCompactedEFLAGS(Thread, false, nullptr, 0);
  const uint64_t OldGuestSP = IsArm64Guest ? Frame->State.GuestExt.ExtGPR[31u - 16u]
                                           : (Is64Bit ? Frame->State.gregs[FEXCore::X86State::REG_RSP]
                                                      : static_cast<uint32_t>(Frame->State.gregs[FEXCore::X86State::REG_RSP]));
  uint64_t NewGuestSP = OldGuestSP;

  const stack_t OriginalGuestAltStack = *GuestStack;
  stack_t FrameGuestStack = OriginalGuestAltStack;
  bool InterruptedOnAltStack = false;
  bool GuestSPPhysicallyOnAltStack = false;
  bool FrameUsesAltStack = false;
  uint64_t AltStackBase = 0;
  uint64_t AltStackEnd = 0;
  if (!(FrameGuestStack.ss_flags & SS_DISABLE)) {
    AltStackBase = reinterpret_cast<uintptr_t>(FrameGuestStack.ss_sp);
    if (FrameGuestStack.ss_size > std::numeric_limits<uint64_t>::max() - AltStackBase) {
      ERROR_AND_DIE_FMT("Guest alternate signal stack range overflows");
    }
    AltStackEnd = AltStackBase + FrameGuestStack.ss_size;
    if (!Is64Bit && AltStackEnd > (uint64_t {1} << 32)) {
      ERROR_AND_DIE_FMT("32-bit guest alternate signal stack exceeds its address space");
    }
    GuestSPPhysicallyOnAltStack = OldGuestSP > AltStackBase && OldGuestSP <= AltStackEnd;
    InterruptedOnAltStack = GuestSPPhysicallyOnAltStack && !(OriginalGuestAltStack.ss_flags & SS_AUTODISARM);
    FrameUsesAltStack = GuestSPPhysicallyOnAltStack;
    if ((GuestAction->sa_flags & SA_ONSTACK) && !InterruptedOnAltStack) {
      NewGuestSP = AltStackEnd;
      FrameUsesAltStack = true;
    }
    FrameGuestStack.ss_flags &= ~SS_ONSTACK;
    if (InterruptedOnAltStack) {
      FrameGuestStack.ss_flags |= SS_ONSTACK;
    }
  }
  Backup.GuestStackLowerBound = FrameUsesAltStack ? AltStackBase : 0;

  uint64_t HandlerRIP = reinterpret_cast<uintptr_t>(GuestAction->sigaction_handler.sigaction);
  if (!Is64Bit) {
    if (HandlerRIP > std::numeric_limits<uint32_t>::max()) {
      ERROR_AND_DIE_FMT("32-bit guest signal handler address is not representable");
    }
    HandlerRIP = static_cast<uint32_t>(HandlerRIP);
  }

  const uint64_t HandlerMask = FilterGuestSignalMask(
    CurrentGuestMask | GuestAction->sa_mask.Val | ((GuestAction->sa_flags & SA_NODEFER) ? 0 : (uint64_t {1} << (Signal - 1))));
  const uint64_t HostMaskForHandler = GetWasmHostSignalMask(HandlerMask);

  if (IsArm64Guest) {
    if (NewGuestSP < sizeof(Arm64RTSigFrame)) {
      ERROR_AND_DIE_FMT("Arm64 guest signal frame address underflowed before assembly");
    }
    const uint64_t FrameAddr = (NewGuestSP - sizeof(Arm64RTSigFrame)) & ~15ULL;
    if (FrameUsesAltStack && FrameAddr < AltStackBase) {
      ERROR_AND_DIE_FMT("Arm64 guest signal frame would overflow the configured alternate signal stack");
    }

    Arm64RTSigFrame SigFrame {};
    std::memcpy(SigFrame.info, HostSigInfo, std::min(sizeof(SigFrame.info), sizeof(*HostSigInfo)));
    SigFrame.uc.uc_stack.ss_sp = reinterpret_cast<uintptr_t>(FrameGuestStack.ss_sp);
    SigFrame.uc.uc_stack.ss_flags = FrameGuestStack.ss_flags;
    SigFrame.uc.uc_stack.ss_size = FrameGuestStack.ss_size;
    SigFrame.uc.uc_sigmask[0] = Backup.sa_mask;
    SigFrame.uc.uc_mcontext.fault_address = Frame->WasmMemoryFaultAddress;
    for (size_t i = 0; i < 16; ++i) {
      SigFrame.uc.uc_mcontext.regs[i] = Backup.GuestState.gregs[i];
    }
    SigFrame.uc.uc_mcontext.regs[0] = ExpectedReturnRAX;
    for (size_t i = 16; i < 31; ++i) {
      SigFrame.uc.uc_mcontext.regs[i] = Backup.GuestState.GuestExt.ExtGPR[i - 16];
    }
    SigFrame.uc.uc_mcontext.sp = OldGuestSP;
    SigFrame.uc.uc_mcontext.pc = ExpectedReturnRIP;
    uint32_t NZCV = 0;
    std::memcpy(&NZCV, &Backup.GuestState.flags[FEXCore::X86State::RFLAG_NZCV_LOC], sizeof(NZCV));
    SigFrame.uc.uc_mcontext.pstate = NZCV;

    Arm64FpsimdContext FpCtx {};
    FpCtx.magic = Arm64FpsimdMagic;
    FpCtx.size = sizeof(FpCtx);
    FpCtx.fpsr = static_cast<uint32_t>(Backup.GuestState.GuestExt.FPSR);
    FpCtx.fpcr = static_cast<uint32_t>(Backup.GuestState.GuestExt.FPCR);
    for (size_t i = 0; i < 16; ++i) {
      FpCtx.vregs[i][0] = Backup.GuestState.xmm.sse.data[i][0];
      FpCtx.vregs[i][1] = Backup.GuestState.xmm.sse.data[i][1];
      FpCtx.vregs[16 + i][0] = Backup.GuestState.GuestExt.ExtVec[i][0];
      FpCtx.vregs[16 + i][1] = Backup.GuestState.GuestExt.ExtVec[i][1];
    }
    std::memcpy(SigFrame.uc.uc_mcontext.reserved, &FpCtx, sizeof(FpCtx));

    if (Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(FrameAddr)), &SigFrame, sizeof(SigFrame)) != 0) {
      ERROR_AND_DIE_FMT("Could not write Arm64 guest rt_sigframe");
    }

    const uint64_t RestorerAddr =
      ((GuestAction->sa_flags & SA_RESTORER) && GuestAction->restorer)
        ? reinterpret_cast<uintptr_t>(GuestAction->restorer)
        : GetOrCreateArm64SigreturnTrampoline(Frame);

    std::memcpy(&Frame->State, &Backup.GuestState, sizeof(Frame->State));
    Frame->InSyscallInfo = 0;
    Frame->SynchronousFaultData = {};
    Frame->State.rip = HandlerRIP;
    Frame->State.gregs[0] = static_cast<uint64_t>(Signal);
    Frame->State.gregs[1] = FrameAddr;
    Frame->State.gregs[2] = FrameAddr + offsetof(Arm64RTSigFrame, uc);
    Frame->State.GuestExt.ExtGPR[29u - 16u] = 0;
    Frame->State.GuestExt.ExtGPR[30u - 16u] = RestorerAddr;
    Frame->State.GuestExt.ExtGPR[31u - 16u] = FrameAddr;

    if (OriginalGuestAltStack.ss_flags & SS_AUTODISARM) {
      ThreadObject->SignalInfo.GuestAltStack = stack_t {
        .ss_sp = nullptr,
        .ss_flags = SS_DISABLE,
        .ss_size = 0,
      };
    }
    ThreadObject->SignalInfo.CurrentSignalMask.Val = HandlerMask;

    if (!FrameUsesAltStack) {
      std::erase_if(FlattenedSignalStack, [&](const std::unique_ptr<FlattenedSignalEntry>& Entry) {
        return Entry->Thread == Thread && !Entry->FrameUsesAltStack && OldGuestSP > Entry->ExpectedHandlerRestoreRSP;
      });
    }
    if (FlattenedSignalStack.size() >= 256) {
      FlattenedSignalStack.erase(FlattenedSignalStack.begin());
    }
    auto Entry = std::make_unique<FlattenedSignalEntry>();
    Entry->Thread = Thread;
    Entry->Delegator = this;
    Entry->CTX = CTX;
    std::memcpy(&Entry->Backup, &Backup, sizeof(Backup));
    Entry->ExpectedHandlerRestoreRSP = FrameAddr;
    Entry->WasmFPControl = Frame->WasmFPControl;
    Entry->Is64Bit = true;
    Entry->IsArm64 = true;
    Entry->FrameUsesAltStack = FrameUsesAltStack;
    Entry->RestoreFn = [](FlattenedSignalEntry& E, FEXCore::Core::CpuStateFrame* RestoreFrame) -> uint64_t {
      auto* T = RestoreFrame->Thread;
      auto* TO = ThreadManager::GetStateObjectFromFEXCoreThread(T);
      if (!TO || TO->Thread != T || !E.Delegator || !E.CTX) {
        ERROR_AND_DIE_FMT("Wasm Arm64 flattened signal return has an invalid thread or delegator");
      }
      const uint64_t RestoreFrameAddr = RestoreFrame->State.GuestExt.ExtGPR[31u - 16u];
      Arm64RTSigFrame SigFrameOut {};
      if (Wasm64CopyFromUser(&SigFrameOut, reinterpret_cast<const void*>(static_cast<uintptr_t>(RestoreFrameAddr)),
                             sizeof(SigFrameOut)) != 0) {
        ERROR_AND_DIE_FMT("Could not read Arm64 guest rt_sigframe during rt_sigreturn");
      }
      std::memcpy(&RestoreFrame->State, &E.Backup.GuestState, sizeof(RestoreFrame->State));
      RestoreFrame->InSyscallInfo = E.Backup.InSyscallInfo;
      for (size_t i = 0; i < 16; ++i) {
        RestoreFrame->State.gregs[i] = SigFrameOut.uc.uc_mcontext.regs[i];
      }
      for (size_t i = 16; i < 31; ++i) {
        RestoreFrame->State.GuestExt.ExtGPR[i - 16] = SigFrameOut.uc.uc_mcontext.regs[i];
      }
      RestoreFrame->State.GuestExt.ExtGPR[31u - 16u] = SigFrameOut.uc.uc_mcontext.sp;
      RestoreFrame->State.rip = SigFrameOut.uc.uc_mcontext.pc;
      const uint32_t RestoredNZCV = static_cast<uint32_t>(SigFrameOut.uc.uc_mcontext.pstate & 0xF0000000ULL);
      std::memcpy(&RestoreFrame->State.flags[FEXCore::X86State::RFLAG_NZCV_LOC], &RestoredNZCV, sizeof(RestoredNZCV));

      Arm64FpsimdContext FpOut {};
      std::memcpy(&FpOut, SigFrameOut.uc.uc_mcontext.reserved, sizeof(FpOut));
      if (FpOut.magic == Arm64FpsimdMagic && FpOut.size >= sizeof(FpOut)) {
        RestoreFrame->State.GuestExt.FPSR = FpOut.fpsr;
        RestoreFrame->State.GuestExt.FPCR = FpOut.fpcr;
        for (size_t i = 0; i < 16; ++i) {
          RestoreFrame->State.xmm.sse.data[i][0] = FpOut.vregs[i][0];
          RestoreFrame->State.xmm.sse.data[i][1] = FpOut.vregs[i][1];
          RestoreFrame->State.GuestExt.ExtVec[i][0] = FpOut.vregs[16 + i][0];
          RestoreFrame->State.GuestExt.ExtVec[i][1] = FpOut.vregs[16 + i][1];
        }
      }

      if (!(SigFrameOut.uc.uc_stack.ss_flags & SS_ONSTACK)) {
        TO->SignalInfo.GuestAltStack = stack_t {
          .ss_sp = reinterpret_cast<void*>(static_cast<uintptr_t>(SigFrameOut.uc.uc_stack.ss_sp)),
          .ss_flags = SigFrameOut.uc.uc_stack.ss_flags,
          .ss_size = SigFrameOut.uc.uc_stack.ss_size,
        };
      }
      const uint64_t RestoredGuestMask = FilterGuestSignalMask(SigFrameOut.uc.uc_sigmask[0]);
      TO->SignalInfo.CurrentSignalMask.Val = RestoredGuestMask;
      return E.Delegator->GetWasmHostSignalMask(RestoredGuestMask);
    };
    RegisterWasmFlattenedSignalReturnHandler(&TryHandleWasmFlattenedSignalReturn);
    FlattenedSignalStack.push_back(std::move(Entry));
    StoreHostSignalMask(HostContext, HostMaskForHandler);
    HostMaskScope.KeepMaskOnExit(HostMaskForHandler);
    if (HasInterruptedSyscall && HasKernelSignalFrame) {
      const WasmSignals::SignalSyscallState FinishState {
        .Result = -EINTR,
        .Flags = WasmSignals::ValidSyscall,
      };
      if (WasmSignals::WafexSignalSyscallFinish(&FinishState) != 0) {
        ERROR_AND_DIE_FMT("Failed to cancel the interrupted Wasm Arm64 guest syscall on signal delivery");
      }
    }
    if (Frame->WasmSignalRestoreGeneration == std::numeric_limits<uint64_t>::max()) {
      ERROR_AND_DIE_FMT("Wasm signal-restore generation overflow");
    }
    ++Frame->WasmSignalRestoreGeneration;
    return true;
  }

  std::memcpy(&Frame->State, &Backup.GuestState, sizeof(Frame->State));
  Frame->State.gregs[FEXCore::X86State::REG_RAX] = ExpectedReturnRAX;
  Frame->InSyscallInfo = 0;
  if (!FlattenSignal) {
    Frame->WasmSyscallDepth = 0;
  }
  Frame->SynchronousFaultData.FaultToTopAndGeneratedException = false;

  if (!Is64Bit) {
    auto AlignDown = [](uint64_t Value, size_t Alignment) {
      return Value & ~(static_cast<uint64_t>(Alignment) - 1);
    };
    auto SubtractAndAlignDown = [&](uint64_t Value, size_t Size, size_t Alignment) {
      if (Value < Size) {
        ERROR_AND_DIE_FMT("32-bit guest signal frame address underflowed before assembly");
      }
      return AlignDown(Value - Size, Alignment);
    };
    const size_t FPStateSize = SupportsAVX ? sizeof(FEXCore::x86::xstate) : sizeof(FEXCore::x86::_libc_fpstate);
    const size_t FPStateAlignment = SupportsAVX ? alignof(FEXCore::x86::xstate) : alignof(FEXCore::x86::_libc_fpstate);
    const size_t SignalFrameSize = IsRealtime32 ? sizeof(RTSigFrame_i32) : sizeof(SigFrame_i32);
    const size_t SignalFrameAlignment = IsRealtime32 ? alignof(RTSigFrame_i32) : alignof(SigFrame_i32);
    uint64_t PredictedGuestSP = SubtractAndAlignDown(NewGuestSP, sizeof(uint64_t), alignof(uint64_t));
    PredictedGuestSP = SubtractAndAlignDown(PredictedGuestSP, FPStateSize, FPStateAlignment);
    PredictedGuestSP = SubtractAndAlignDown(PredictedGuestSP, SignalFrameSize, SignalFrameAlignment);
    if (PredictedGuestSP > std::numeric_limits<uint32_t>::max()) {
      ERROR_AND_DIE_FMT("32-bit guest signal frame address is not representable before assembly");
    }
    if (FrameUsesAltStack && PredictedGuestSP < AltStackBase) {
      ERROR_AND_DIE_FMT("Guest signal frame would overflow the configured alternate signal stack");
    }
  }

  if (Is64Bit) {
    NewGuestSP = SetupFrame_x64(Thread, &Backup, Frame, Signal, HostSigInfo, ucontext, GuestAction, &FrameGuestStack, NewGuestSP, EFlags, Backup.sa_mask);
  } else if (IsRealtime32) {
    NewGuestSP = SetupRTFrame_ia32(Thread, &Backup, Frame, Signal, HostSigInfo, ucontext, GuestAction, &FrameGuestStack, NewGuestSP, EFlags, Backup.sa_mask);
  } else {
    NewGuestSP = SetupFrame_ia32(Thread, &Backup, Frame, Signal, HostSigInfo, ucontext, GuestAction, &FrameGuestStack, NewGuestSP, EFlags, Backup.sa_mask);
  }
  Frame->SynchronousFaultData = {};

  Frame->State.rip = HandlerRIP;
  Frame->State.gregs[FEXCore::X86State::REG_RSP] = NewGuestSP;
  if (!Is64Bit) {
    Frame->State.gregs[FEXCore::X86State::REG_RSP] = static_cast<uint32_t>(NewGuestSP);
  }

  // Linux clears DF, RF, and TF on signal delivery and starts handlers with clean x87/SIMD state.
  Frame->State.flags[FEXCore::X86State::RFLAG_DF_RAW_LOC] = 1;
  Frame->State.flags[FEXCore::X86State::RFLAG_RF_LOC] = 0;
  Frame->State.flags[FEXCore::X86State::RFLAG_TF_RAW_LOC] = 0;
  WafexSetSignalEntrySegments(Frame, ThreadObject, Is64Bit);
  std::memset(Frame->State.xmm.avx.data, 0, sizeof(Frame->State.xmm));
  std::memset(Frame->State.mm, 0, sizeof(Frame->State.mm));
  Frame->State.mxcsr = 0x1F80;
  Frame->WasmFPControl = 0;
  Frame->State.FCW = 0x37F;
  Frame->State.AbridgedFTW = 0;
  for (unsigned Flag = FEXCore::X86State::X87FLAG_BASE; Flag <= FEXCore::X86State::X87FLAG_B_LOC; ++Flag) {
    Frame->State.flags[Flag] = 0;
  }

  if (OriginalGuestAltStack.ss_flags & SS_AUTODISARM) {
    ThreadObject->SignalInfo.GuestAltStack = stack_t {
      .ss_sp = nullptr,
      .ss_flags = SS_DISABLE,
      .ss_size = 0,
    };
  }

  ThreadObject->SignalInfo.CurrentSignalMask.Val = HandlerMask;

  if (FlattenSignal) {
    const uint64_t ExpectedRestoreRSP =
      Is64Bit ? (NewGuestSP + sizeof(uint64_t))
              : static_cast<uint32_t>(NewGuestSP + (IsRealtime32 ? sizeof(uint32_t) : 2 * sizeof(uint32_t)));
    if (!FrameUsesAltStack) {
      std::erase_if(FlattenedSignalStack, [&](const std::unique_ptr<FlattenedSignalEntry>& Entry) {
        return Entry->Thread == Thread && !Entry->FrameUsesAltStack && OldGuestSP > Entry->ExpectedHandlerRestoreRSP;
      });
    }
    if (FlattenedSignalStack.size() >= 256) {
      FlattenedSignalStack.erase(FlattenedSignalStack.begin());
    }
    auto Entry = std::make_unique<FlattenedSignalEntry>();
    Entry->Thread = Thread;
    Entry->Delegator = this;
    Entry->CTX = CTX;
    std::memcpy(&Entry->Backup, &Backup, sizeof(Backup));
    Entry->ExpectedHandlerRestoreRSP = ExpectedRestoreRSP;
    Entry->WasmFPControl = SavedEntryWasmFPControl;
    Entry->Is64Bit = Is64Bit;
    Entry->IsRealtime32 = IsRealtime32;
    Entry->SupportsAVX = SupportsAVX;
    Entry->FrameUsesAltStack = FrameUsesAltStack;
    Entry->RestoreFn = [](FlattenedSignalEntry& E, FEXCore::Core::CpuStateFrame* RestoreFrame) -> uint64_t {
      auto* T = RestoreFrame->Thread;
      auto* TO = ThreadManager::GetStateObjectFromFEXCoreThread(T);
      if (!TO || TO->Thread != T || !E.Delegator || !E.CTX) {
        ERROR_AND_DIE_FMT("Wasm flattened signal return has an invalid thread or delegator");
      }
      auto* Del = E.Delegator;
      const uint64_t RestoredMask = RestoreSignalContextCommon(
        E.CTX, T, TO, RestoreFrame, E.Backup, E.WasmFPControl, E.Is64Bit, E.IsRealtime32, E.SupportsAVX, nullptr,
        [Del](FEXCore::Core::InternalThreadState* Th, ArchHelpers::Context::ContextBackup* Ctx,
              FEXCore::Core::CpuStateFrame* Fr, void* UC) { Del->RestoreFrame_x64(Th, Ctx, Fr, UC, nullptr); },
        [Del](FEXCore::Core::InternalThreadState* Th, ArchHelpers::Context::ContextBackup* Ctx,
              FEXCore::Core::CpuStateFrame* Fr, void* UC) { Del->RestoreRTFrame_ia32(Th, Ctx, Fr, UC, nullptr); },
        [Del](FEXCore::Core::InternalThreadState* Th, ArchHelpers::Context::ContextBackup* Ctx,
              FEXCore::Core::CpuStateFrame* Fr, void* UC) { Del->RestoreFrame_ia32(Th, Ctx, Fr, UC, nullptr); },
        [Del](ThreadStateObject* TObj, uint64_t Addr, bool RT32) {
          Del->RestoreWasmGuestSignalStack(TObj, Addr, RT32);
        });
      return Del->GetWasmHostSignalMask(RestoredMask);
    };
    RegisterWasmFlattenedSignalReturnHandler(&TryHandleWasmFlattenedSignalReturn);
    FlattenedSignalStack.push_back(std::move(Entry));
    StoreHostSignalMask(HostContext, HostMaskForHandler);
    HostMaskScope.KeepMaskOnExit(HostMaskForHandler);
    if (HasInterruptedSyscall && HasKernelSignalFrame) {
      const WasmSignals::SignalSyscallState FinishState {
        .Result = -EINTR,
        .Flags = WasmSignals::ValidSyscall,
      };
      if (WasmSignals::WafexSignalSyscallFinish(&FinishState) != 0) {
        ERROR_AND_DIE_FMT("Failed to cancel the interrupted Wasm guest syscall on flattened signal delivery");
      }
    }
    if (Frame->WasmSignalRestoreGeneration == std::numeric_limits<uint64_t>::max()) {
      ERROR_AND_DIE_FMT("Wasm signal-restore generation overflow");
    }
    ++Frame->WasmSignalRestoreGeneration;
    return true;
  }

  if (Frame->SignalHandlerRefCounter == std::numeric_limits<uint32_t>::max() ||
      Frame->WasmSignalHandlerDepth == std::numeric_limits<uint32_t>::max()) {
    ERROR_AND_DIE_FMT("Wasm guest signal-handler nesting counter overflow");
  }
  ++Frame->SignalHandlerRefCounter;
  ++Frame->WasmSignalHandlerDepth;

  HostMaskScope.Set(HostMaskForHandler);
  const uint64_t ExitReason = CTX->RunWasmSignalHandler(Thread);
  HostMaskScope.BlockAll();

  const auto ExpectedExitReason = Is64Bit || IsRealtime32 ? FEXCore::CPU::WasmExitReason::SignalReturn
                                                          : FEXCore::CPU::WasmExitReason::LegacySignalReturn;
  if (ExitReason == 5) {
    std::memcpy(&Frame->State, &Backup.GuestState, sizeof(Frame->State));
    Frame->InSyscallInfo = Backup.InSyscallInfo;
    ThreadObject->SignalInfo.GuestAltStack = OriginalGuestAltStack;
    ThreadObject->SignalInfo.CurrentSignalMask.Val = Backup.sa_mask;
    StoreHostSignalMask(HostContext, GetWasmHostSignalMask(Backup.sa_mask));
    if (HasKernelSyscall && RestartInterruptedSyscall) {
      const WasmSignals::SignalSyscallState FinishState {
        .Result = -EINTR,
        .Flags = WasmSignals::ValidSyscall,
      };
      if (WasmSignals::WafexSignalSyscallFinish(&FinishState) != 0) {
        ERROR_AND_DIE_FMT("Failed to cancel the interrupted Wasm guest syscall while stopping signal dispatch");
      }
    }
    // The outer dispatcher observes the sticky stop after this callback unwinds.
    return true;
  }
  if (ExitReason != static_cast<uint64_t>(ExpectedExitReason)) {
    ERROR_AND_DIE_FMT("Wasm signal handler returned with unexpected exit reason {}", ExitReason);
  }

  const uint64_t RestoredGuestMask = RestoreSignalContextCommon(
    CTX, Thread, ThreadObject, Frame, Backup, FrameScope->WasmFPControl, Is64Bit, IsRealtime32, SupportsAVX, ucontext,
    [this](FEXCore::Core::InternalThreadState* Th, ArchHelpers::Context::ContextBackup* Ctx,
           FEXCore::Core::CpuStateFrame* Fr, void* UC) { RestoreFrame_x64(Th, Ctx, Fr, UC, nullptr); },
    [this](FEXCore::Core::InternalThreadState* Th, ArchHelpers::Context::ContextBackup* Ctx,
           FEXCore::Core::CpuStateFrame* Fr, void* UC) { RestoreRTFrame_ia32(Th, Ctx, Fr, UC, nullptr); },
    [this](FEXCore::Core::InternalThreadState* Th, ArchHelpers::Context::ContextBackup* Ctx,
           FEXCore::Core::CpuStateFrame* Fr, void* UC) { RestoreFrame_ia32(Th, Ctx, Fr, UC, nullptr); },
    [this](ThreadStateObject* TObj, uint64_t Addr, bool RT32) { RestoreWasmGuestSignalStack(TObj, Addr, RT32); });
  StoreHostSignalMask(HostContext, GetWasmHostSignalMask(RestoredGuestMask));

  const bool HandlerChangedSyscallControl = HasInterruptedSyscall &&
    (Frame->State.rip != ExpectedReturnRIP || Frame->State.gregs[FEXCore::X86State::REG_RAX] != ExpectedReturnRAX);
  if (HasInterruptedSyscall) {
    if (HandlerChangedSyscallControl) {
      const WasmSignals::SignalSyscallState FinishState {
        .Result = -EINTR,
        .Flags = WasmSignals::ValidSyscall,
      };
      if (Frame->WasmSignalRestoreGeneration == std::numeric_limits<uint64_t>::max()) {
        ERROR_AND_DIE_FMT("Wasm signal-restore generation overflow");
      }
      if (WasmSignals::WafexSignalSyscallFinish(&FinishState) != 0) {
        ERROR_AND_DIE_FMT("Failed to cancel the interrupted Wasm guest syscall after sigreturn");
      }
      ++Frame->WasmSignalRestoreGeneration;
    } else {
      // Keep the outer HLE syscall's normal SetResult, RIP advance, and tracing path intact.
      Frame->State.rip = OriginalRIP;
      Frame->State.gregs[FEXCore::X86State::REG_RAX] = OriginalRAX;
    }
  } else if (Frame->State.rip != OriginalRIP) {
    if (Frame->WasmSignalRestoreGeneration == std::numeric_limits<uint64_t>::max()) {
      ERROR_AND_DIE_FMT("Wasm signal-restore generation overflow");
    }
    if (HasInterruptedSyscall) {
      const WasmSignals::SignalSyscallState FinishState {
        .Result = -EINTR,
        .Flags = WasmSignals::ValidSyscall,
      };
      if (WasmSignals::WafexSignalSyscallFinish(&FinishState) != 0) {
        ERROR_AND_DIE_FMT("Failed to cancel the interrupted Wasm guest syscall after control-flow modification");
      }
    }
    ++Frame->WasmSignalRestoreGeneration;
  }

  if (Frame->WasmSignalHandlerDepth != FrameScope->WasmSignalHandlerDepth + 1 ||
      Frame->SignalHandlerRefCounter != FrameScope->SignalHandlerRefCounter + 1 || Frame->WasmSyscallDepth != 0) {
    ERROR_AND_DIE_FMT("Wasm guest signal-handler state did not unwind to its entry depth");
  }
  return true;
}

bool TryHandleWasmFlattenedSignalReturn(FEXCore::Core::CpuStateFrame* Frame, bool Is64BitMode,
                                        std::uint64_t SyscallNumber) {
  if (!Frame || !Frame->Thread || FlattenedSignalStack.empty()) {
    return false;
  }

  auto* Thread = Frame->Thread;
  const bool IsArm64Guest =
    (static_cast<FEXCore::GuestArch>(Frame->State.GuestExt.GuestArchTag) == FEXCore::GuestArch::Arm64);
  const uint64_t HandlerRestoreRSP =
    IsArm64Guest ? Frame->State.GuestExt.ExtGPR[31u - 16u]
                 : (Is64BitMode ? Frame->State.gregs[FEXCore::X86State::REG_RSP]
                                : static_cast<uint32_t>(Frame->State.gregs[FEXCore::X86State::REG_RSP]));
  const bool IsRealtime32 = !IsArm64Guest && !Is64BitMode && SyscallNumber == 173;

  auto Match = FlattenedSignalStack.end();
  for (auto It = FlattenedSignalStack.end(); It != FlattenedSignalStack.begin();) {
    --It;
    if ((*It)->Thread == Thread && (*It)->IsArm64 == IsArm64Guest && (*It)->Is64Bit == Is64BitMode &&
        (IsArm64Guest || Is64BitMode || (*It)->IsRealtime32 == IsRealtime32) &&
        (*It)->ExpectedHandlerRestoreRSP == HandlerRestoreRSP) {
      Match = It;
      break;
    }
  }
  if (Match == FlattenedSignalStack.end()) {
    return false;
  }

  std::unique_ptr<FlattenedSignalEntry> Entry = std::move(*Match);
  FlattenedSignalStack.erase(Match, FlattenedSignalStack.end());

  const uint64_t HostMask = Entry->RestoreFn(*Entry, Frame);
  ApplyWasmHostSignalMask(HostMask);

  if (Frame->WasmSignalRestoreGeneration == std::numeric_limits<uint64_t>::max()) {
    ERROR_AND_DIE_FMT("Wasm signal-restore generation overflow");
  }
  ++Frame->WasmSignalRestoreGeneration;
  return true;
}

void ClearWasmFlattenedSignals() noexcept {
  FlattenedSignalStack.clear();
}

namespace {
  struct FlattenedSignalReturnRegistrar {
    FlattenedSignalReturnRegistrar() noexcept {
      RegisterWasmFlattenedSignalReturnHandler(&TryHandleWasmFlattenedSignalReturn);
    }
  } FlattenedSignalReturnRegistrarInstance;
} // namespace

uint64_t ComputeWasmHostSignalMask(uint64_t GuestMask) noexcept;
} // namespace FEX::HLE

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexBeginTemporarySyscallSignalMask(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestTempMask, std::uint64_t* OutHostMask) noexcept {
  if (Frame == nullptr || Frame->Thread == nullptr) {
    if (OutHostMask != nullptr) {
      *OutHostMask = GuestTempMask;
    }
    return 0;
  }
  auto* ThreadObject = FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame);
  if (ThreadObject == nullptr) {
    if (OutHostMask != nullptr) {
      *OutHostMask = GuestTempMask;
    }
    return 0;
  }
  const std::uint64_t OriginalMask = ThreadObject->SignalInfo.CurrentSignalMask.Val;
  FEX::HLE::SavedSyscallSignalMask = OriginalMask;
  const std::uint64_t FilteredGuestMask = FEX::HLE::FilterGuestSignalMask(GuestTempMask);
  ThreadObject->SignalInfo.CurrentSignalMask.Val = FilteredGuestMask;
  if (OutHostMask != nullptr) {
    *OutHostMask = FEX::HLE::ComputeWasmHostSignalMask(FilteredGuestMask);
  }
  return OriginalMask;
}

extern "C" FEX_DEFAULT_VISIBILITY void WafexEndTemporarySyscallSignalMask(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t OriginalMask) noexcept {
  if (FEX::HLE::SavedSyscallSignalMask.has_value()) {
    if (Frame != nullptr && Frame->Thread != nullptr) {
      if (auto* ThreadObject = FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame)) {
        ThreadObject->SignalInfo.CurrentSignalMask.Val = OriginalMask;
      }
    }
    FEX::HLE::SavedSyscallSignalMask.reset();
  }
}

extern "C" FEX_DEFAULT_VISIBILITY void WafexResetSignalDeliveryThreadState() noexcept {
  FEX::HLE::SavedSyscallSignalMask.reset();
  FEX::HLE::FlattenedSignalStack.clear();
}
#endif
