// SPDX-License-Identifier: MIT
#include "Common/Config.h"
#include "Common/FEXServerClient.h"
#include "Common/FileFormatCheck.h"
#include "ELFCodeLoader.h"
#include "LinuxSyscalls/SignalDelegator.h"
#include "LinuxSyscalls/Syscalls.h"
#include "Interface/Core/FrameProfile.h"
#include "Interface/Core/GeneratedCodeFork.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Tools/LinuxEmulation/GuestInProcessExec.h"
#include "Tools/LinuxEmulation/GuestZygote.h"
#include "VDSO_Emulation.h"
#include "Wasm64InterpreterHooks.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/GuestArch.h>
#include <FEXCore/Utils/FileLoading.h>
#include <FEXCore/Utils/PrctlUtils.h>
#include <FEXCore/fextl/string.h>
#include <FEXCore/fextl/unordered_set.h>
#include <FEXCore/fextl/vector.h>
#include <FEXHeaderUtils/Filesystem.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <memory>
#include <optional>
#include <string_view>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace FEX::HLE {

bool Wasm64ShouldSetupFEXServer() noexcept {
  FEX_CONFIG_OPT(InitialRootFS, ROOTFS);
  FEX_CONFIG_OPT(InitialSilentLog, SILENTLOG);
  FEX_CONFIG_OPT(InitialOutputLog, OUTPUTLOG);
  return (!InitialRootFS().empty() &&
          (FEX::FormatCheck::IsSquashFS(InitialRootFS()) || FEX::FormatCheck::IsEroFS(InitialRootFS()))) ||
         (!InitialSilentLog() && InitialOutputLog() == "server") ||
         FEXCore::Config::Get_ENABLECODECACHINGWIP();
}

void Wasm64ExecuteWithInProcessExec(FEXCore::Context::Context* CTX, FEX::HLE::SyscallHandler* SyscallHandler,
                                    FEX::HLE::SignalDelegator* SignalDelegation, const fextl::string& LDPath,
                                    const fextl::vector<fextl::string>& ParsedArgs,
                                    FEXCore::Config::Value<FEXCore::Config::StringArrayType>* Environment, bool HasDebugServer,
                                    FEXCore::Core::InternalThreadState* ParentThread, FEX::VDSO::VDSOMapping& VDSOMapping,
                                    int LoggingOutputFD, int FEXServerLogFD) {
  struct InProcessExecState {
    FEXCore::Context::Context* CTX {};
    FEX::HLE::SyscallHandler* Handler {};
    FEX::HLE::SignalDelegator* SignalDelegation {};
    const fextl::string* LDPath {};
    const fextl::vector<fextl::string>* ParsedArgs {};
    FEXCore::Config::Value<FEXCore::Config::StringArrayType>* Environment {};
    bool HasDebugServer {};
    int LoggingOutputFD {-1};
    int FEXServerLogFD {-1};
    std::unique_ptr<ELFCodeLoader> ActiveLoader {};
    FEX::VDSO::VDSOMapping ActiveVDSO {};
    fextl::unordered_set<fextl::string> MissingAppConfigNames {};
    bool AllowCodeCacheRetention = false;
    Wafex::ZygoteExecCodeIdentity LastExecIdentity {};
  };
  static InProcessExecState* CurrentExecState = nullptr;

  InProcessExecState ExecState {
    .CTX = CTX,
    .Handler = SyscallHandler,
    .SignalDelegation = SignalDelegation,
    .LDPath = &LDPath,
    .ParsedArgs = &ParsedArgs,
    .Environment = Environment,
    .HasDebugServer = HasDebugServer,
    .LoggingOutputFD = LoggingOutputFD,
    .FEXServerLogFD = FEXServerLogFD,
    .ActiveVDSO = VDSOMapping,
  };
  CurrentExecState = &ExecState;

  auto InProcessExecHandler = [](FEXCore::Core::CpuStateFrame* Frame,
                                 const FEX::HLE::WasmInProcessExecRequest& Req) -> std::optional<std::uint64_t> {
    auto* State = CurrentExecState;
    if (!State || !Frame || !Frame->Thread || State->HasDebugServer || FEXCore::Config::Get_ENABLECODECACHINGWIP()) {
      return std::nullopt;
    }

    fextl::string ProcessPathStr(Req.ProcessPath);
    const size_t SlashPos = ProcessPathStr.rfind('/');
    const fextl::string ProgramName =
      SlashPos == fextl::string::npos ? ProcessPathStr : ProcessPathStr.substr(SlashPos + 1);

    if (!State->MissingAppConfigNames.contains(ProgramName)) {
      if (FHU::Filesystem::Exists(FEXCore::Config::GetApplicationConfig(ProgramName, false)) ||
          FHU::Filesystem::Exists(FEXCore::Config::GetApplicationConfig(ProgramName, true))) {
        return std::nullopt;
      }
      if (State->MissingAppConfigNames.size() < 64) {
        State->MissingAppConfigNames.insert(ProgramName);
      }
    }

    const int LoaderFD = ::fcntl(Req.ExecFD, F_DUPFD_CLOEXEC, 3);
    if (LoaderFD < 0) {
      return static_cast<std::uint64_t>(-errno);
    }

    fextl::vector<fextl::string> NewArgs;
    NewArgs.emplace_back("");
    if (Req.Argv && *Req.Argv) {
      for (auto Entry = Req.Argv; *Entry; ++Entry) {
        NewArgs.emplace_back(*Entry);
      }
    } else {
      NewArgs.emplace_back("");
    }

    fextl::vector<char*> FilteredEnvp;
    if (Req.Envp) {
      for (auto Entry = Req.Envp; *Entry; ++Entry) {
        const std::string_view Value {*Entry};
        if (!Value.starts_with("FEX_EXECVEFD=") && !Value.starts_with("FEX_SECCOMPFD=") &&
            !FEX::HLE::IsWasmGuestExecFilenameEnvironment(Value)) {
          FilteredEnvp.push_back(*Entry);
        }
      }
    }
    FilteredEnvp.push_back(nullptr);

    static const bool ZygoteProf = []() noexcept {
      const char* V = std::getenv("WAFEX_ZYGOTE_PROF");
      return V && V[0] == '1';
    }();
    auto NowNs = []() noexcept -> uint64_t {
      struct timespec Ts {};
      ::clock_gettime(CLOCK_MONOTONIC, &Ts);
      return static_cast<uint64_t>(Ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(Ts.tv_nsec);
    };
    const uint64_t T0 = ZygoteProf ? NowNs() : 0;

    auto NewLoader = std::make_unique<ELFCodeLoader>(
      ProcessPathStr, LoaderFD, *State->LDPath, NewArgs, *State->ParsedArgs,
      Req.Envp ? FilteredEnvp.data() : nullptr, State->Environment, false, Req.GuestName);
    if (!NewLoader->ELFWasLoaded() || NewLoader->Is64BitMode() != State->Handler->Is64BitMode()) {
      NewLoader->CloseFDs();
      return static_cast<std::uint64_t>(-ENOEXEC);
    }
    const uint64_t TLoader = ZygoteProf ? NowNs() : 0;

    const int* ZygoteFDs = Wafex::GetZygoteInProcessProtectedFds();
    const std::array<int, 12> ProtectedFDs {
      Req.ExecFD,
      LoaderFD,
      FEXServerClient::GetServerFD(),
      State->LoggingOutputFD,
      State->FEXServerLogFD,
      State->Handler->FM.GetWasmRootFSFD(),
      State->Handler->FM.GetWasmProcFD(),
      ZygoteFDs[0],
      ZygoteFDs[1],
      ZygoteFDs[2],
      ZygoteFDs[3],
      ZygoteFDs[4],
    };
    FEX::HLE::CloseWasmCloexecGuestFDs(ProtectedFDs);
    const uint64_t TCloseFd = ZygoteProf ? NowNs() : 0;

    auto* ThreadObject = FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame);
    const bool Is64Bit = State->Handler->Is64BitMode();
    Wafex::ZygoteExecCodeIdentity NextIdentity {};
    struct stat ExecStat {};
    if (State->AllowCodeCacheRetention && ::fstat(LoaderFD, &ExecStat) == 0 && S_ISREG(ExecStat.st_mode)) {
      NextIdentity.Valid = true;
      NextIdentity.Dev = static_cast<uint64_t>(ExecStat.st_dev);
      NextIdentity.Ino = static_cast<uint64_t>(ExecStat.st_ino);
      NextIdentity.Size = static_cast<int64_t>(ExecStat.st_size);
      NextIdentity.MTimeSec = static_cast<int64_t>(ExecStat.st_mtim.tv_sec);
      NextIdentity.MTimeNSec = static_cast<int64_t>(ExecStat.st_mtim.tv_nsec);
      NextIdentity.EntryRIP = NewLoader->DefaultRIP();
      NextIdentity.Is64Bit = Is64Bit;
    }
    const uint64_t CurCodeWriteGen =
      Frame->WasmAddressSpace ? Frame->WasmAddressSpace->GetCodeWriteGeneration() : 0;
    const auto CurGuestArch = static_cast<FEXCore::GuestArch>(Frame->State.GuestExt.GuestArchTag);
    const auto NewGuestArch = NewLoader->GetGuestArch();
    const bool PreserveCodeCache =
      Frame->WasmAddressSpace != nullptr &&
      NewGuestArch == CurGuestArch &&
      Wafex::ShouldPreserveZygoteCodeCache(
        State->AllowCodeCacheRetention, State->LastExecIdentity, NextIdentity, CurCodeWriteGen);

    FEX::HLE::ResetWasmGuestStateForExecWithCacheMode(State->Handler, ThreadObject, Frame, PreserveCodeCache);
    const uint64_t TReset = ZygoteProf ? NowNs() : 0;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_APP_FILENAME, ProcessPathStr);
    FEXCore::Config::Set(FEXCore::Config::CONFIG_APP_CONFIG_NAME, ProgramName);
    State->Handler->UpdateWasmAppFilename(ProcessPathStr);
    FEX::HLE::SetWasmGuestProcExePath(ProcessPathStr);
    ::prctl(PR_SET_NAME, ProgramName.c_str(), 0, 0, 0);

    auto NewVDSO = FEX::VDSO::LoadVDSOThunks(Frame->Thread, Is64Bit, State->Handler);
    State->SignalDelegation->SetVDSOSymbols();
    NewLoader->SetVDSOBase(NewVDSO.VDSOBase);
    NewLoader->CalculateHWCaps(State->CTX);
    const uint64_t TVdso = ZygoteProf ? NowNs() : 0;

    if (PreserveCodeCache) {
      Wafex::SetZygoteSuppressMapInvalidate(true);
    }
    const bool Mapped = NewLoader->MapMemory(State->Handler, Frame->Thread);
    Wafex::SetZygoteSuppressMapInvalidate(false);
    if (!Mapped) {
      std::_Exit(127);
    }
    if (State->AllowCodeCacheRetention && NextIdentity.Valid && Frame->WasmAddressSpace) {
      NextIdentity.CodeWriteGen = Frame->WasmAddressSpace->GetCodeWriteGeneration();
      State->LastExecIdentity = NextIdentity;
    } else {
      State->LastExecIdentity = {};
    }
    const uint64_t TMap = ZygoteProf ? NowNs() : 0;
    if (ZygoteProf) {
      std::fprintf(stderr, "[zygote-prof] retain=%u load=%.2f closefd=%.2f reset=%.2f vdso=%.2f map=%.2f\n",
                   PreserveCodeCache ? 1u : 0u,
                   (TLoader - T0) / 1e6, (TCloseFd - TLoader) / 1e6,
                   (TReset - TCloseFd) / 1e6, (TVdso - TReset) / 1e6,
                   (TMap - TVdso) / 1e6);
    }

    auto BRKInfo = NewLoader->GetBRKInfo();
    State->Handler->DefaultProgramBreak(BRKInfo.Base, BRKInfo.Size);

    Frame->State.GuestExt.GuestArchTag = static_cast<uint32_t>(NewGuestArch);
    Frame->State.GuestExt.ModeFlags = 0;
    Frame->State.rip = NewLoader->DefaultRIP();
    Frame->State.gregs[FEXCore::X86State::REG_RSP] = NewLoader->GetStackPointer();
    if (NewGuestArch == FEXCore::GuestArch::Arm64) {
      Frame->State.GuestExt.ExtGPR[15] = NewLoader->GetStackPointer();
    } else if (NewGuestArch == FEXCore::GuestArch::Arm32) {
      Frame->State.gregs[13] = NewLoader->GetStackPointer();
      if ((NewLoader->DefaultRIP() & 1ULL) != 0) {
        Frame->State.GuestExt.ModeFlags |= 1U;
        Frame->State.rip &= ~1ULL;
      }
    } else if (NewGuestArch == FEXCore::GuestArch::RiscV64 || NewGuestArch == FEXCore::GuestArch::RiscV32) {
      Frame->State.gregs[2] = NewLoader->GetStackPointer();
    }
    NewLoader->CloseFDs();

    State->ActiveLoader = std::move(NewLoader);
    State->ActiveVDSO = NewVDSO;
    State->Handler->SetCodeLoader(State->ActiveLoader.get());
    ++Frame->WasmSignalRestoreGeneration;
    return 0;
  };

  FEX::HLE::SetWasmInProcessExecHandler(+InProcessExecHandler);
  const char* ZygoteSock = std::getenv("WAFEX_ZYGOTE_SOCKET");
  const char* ZygoteRole = std::getenv("WAFEX_ZYGOTE_ROLE");
  if (ZygoteSock && ZygoteSock[0] != '\0' && ZygoteRole && std::string_view(ZygoteRole) == "server") {
    Wafex::GuestZygoteServer Server;
    if (Server.Start(ZygoteSock)) {
      const char* ZygoteInProc = std::getenv("WAFEX_ZYGOTE_INPROC");
      const bool UseInProcess = (ZygoteInProc && std::string_view(ZygoteInProc) == "1");
      auto HandleZygoteRequest = [&](const Wafex::ZygoteExecRequest& ZReq) -> int {
        if (ZReq.Argv.empty()) {
          return 127;
        }
        auto* Frame = ParentThread->CurrentFrame;
        if (!UseInProcess && !FEXCore::CPU::ResetWasmGeneratedCodeAfterFork(Frame->Thread)) {
          return 127;
        }
        const int ExecFD = ::open(ZReq.Argv[0].c_str(), O_RDONLY | O_CLOEXEC);
        if (ExecFD < 0) {
          return 127;
        }
        std::optional<std::uint64_t> LoadRes;
        {
          fextl::vector<char*> ArgvPtrs;
          ArgvPtrs.reserve(ZReq.Argv.size() + 1);
          for (const auto& A : ZReq.Argv) {
            ArgvPtrs.push_back(const_cast<char*>(A.c_str()));
          }
          ArgvPtrs.push_back(nullptr);
          fextl::vector<char*> EnvpPtrs;
          EnvpPtrs.reserve(ZReq.Envp.size() + 1);
          for (const auto& E : ZReq.Envp) {
            EnvpPtrs.push_back(const_cast<char*>(E.c_str()));
          }
          EnvpPtrs.push_back(nullptr);
          const FEX::HLE::WasmInProcessExecRequest ExecReq {
            .ExecFD = ExecFD,
            .ProcessPath = ZReq.Argv[0],
            .GuestName = ZReq.Argv[0],
            .Argv = ArgvPtrs.data(),
            .Envp = ZReq.Envp.empty() ? nullptr : EnvpPtrs.data(),
            .TargetIs64Bit = SyscallHandler->Is64BitMode(),
          };
          ExecState.AllowCodeCacheRetention = UseInProcess;
        LoadRes = InProcessExecHandler(Frame, ExecReq);
        ExecState.AllowCodeCacheRetention = false;
        }
        ::close(ExecFD);
        if (!LoadRes.has_value() || *LoadRes != 0) {
          return 126;
        }
        static const bool ZygoteProfExec = []() noexcept {
          const char* V = std::getenv("WAFEX_ZYGOTE_PROF");
          return V && V[0] == '1';
        }();
        uint64_t ExecT0 = 0;
        FEXCore::CPU::WasmThreadFrameProfile ProfBefore {};
        if (ZygoteProfExec) {
          struct timespec Ts {};
          ::clock_gettime(CLOCK_MONOTONIC, &Ts);
          ExecT0 = static_cast<uint64_t>(Ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(Ts.tv_nsec);
          ProfBefore = FEXCore::CPU::WafexGetThreadFrameProfile();
        }
        CTX->ExecuteThread(ParentThread);
        if (ZygoteProfExec) {
          struct timespec Ts {};
          ::clock_gettime(CLOCK_MONOTONIC, &Ts);
          const uint64_t ExecT1 = static_cast<uint64_t>(Ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(Ts.tv_nsec);
          const auto& ProfAfter = FEXCore::CPU::WafexGetThreadFrameProfile();
          std::fprintf(stderr,
                       "[zygote-prof] exec=%.2f disp=%llu comp=%llu comp_ms=%.2f jit_ms=%.2f sys=%llu sys_ms=%.2f tail_slow=%llu ld_slow=%llu st_slow=%llu faults=%llu\n",
                       (ExecT1 - ExecT0) / 1e6,
                       static_cast<unsigned long long>(ProfAfter.DispIters - ProfBefore.DispIters),
                       static_cast<unsigned long long>(ProfAfter.CompileCount - ProfBefore.CompileCount),
                       (ProfAfter.CompileNs - ProfBefore.CompileNs) / 1e6,
                       (ProfAfter.JitNs - ProfBefore.JitNs) / 1e6,
                       static_cast<unsigned long long>(ProfAfter.SysOtherCount - ProfBefore.SysOtherCount),
                       (ProfAfter.SysOtherNs - ProfBefore.SysOtherNs) / 1e6,
                       static_cast<unsigned long long>(ProfAfter.TailSlowCount - ProfBefore.TailSlowCount),
                       static_cast<unsigned long long>(ProfAfter.MemSlowLoadCount - ProfBefore.MemSlowLoadCount),
                       static_cast<unsigned long long>(ProfAfter.MemSlowStoreCount - ProfBefore.MemSlowStoreCount),
                       static_cast<unsigned long long>(ProfAfter.FaultCount - ProfBefore.FaultCount));
        }
        return 0;
      };
      if (UseInProcess) {
        std::vector<int> ProtectedFDs {
          FEXServerClient::GetServerFD(),
          LoggingOutputFD,
          FEXServerLogFD,
          SyscallHandler->FM.GetWasmRootFSFD(),
          SyscallHandler->FM.GetWasmProcFD(),
        };
        Server.RunInProcess(HandleZygoteRequest, ProtectedFDs);
      } else {
        Server.Run(HandleZygoteRequest);
      }
      Server.Stop();
      FEX::HLE::SetWasmInProcessExecHandler(nullptr);
      CurrentExecState = nullptr;
      VDSOMapping = ExecState.ActiveVDSO;
      return;
    }
  }
  CTX->ExecuteThread(ParentThread);
  FEX::HLE::SetWasmInProcessExecHandler(nullptr);
  CurrentExecState = nullptr;
  VDSOMapping = ExecState.ActiveVDSO;
}

} // namespace FEX::HLE
