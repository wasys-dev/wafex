// SPDX-License-Identifier: MIT
#include "Interface/Context/ContextRuntime.h"

#if defined(ARCHITECTURE_wasm64)
#include "Interface/Core/Frontend.h"
#include "Interface/Core/JIT/DebugData.h"
#include "Interface/Core/LookupCache.h"
#include "FEXWasm/GuestAddressSpace.h"
#include "FEXWasm/GeneratedCodeFork.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/TypeDefines.h>

#include <memory>
#include <mutex>
#include <shared_mutex>
#include <utility>

namespace FEXCore::Context {
#if defined(FEX_WASM_PRIVATE_CODE_ARENA) && FEX_WASM_PRIVATE_CODE_ARENA
bool ContextImpl::WasmThreadRuntime::ResetAfterFork(ContextImpl& Context, Core::InternalThreadState* Thread) {
  std::shared_ptr<WasmThreadRuntime> Runtime;
  {
    std::scoped_lock Lock {Context.CodeBufferListLock};
    const auto It = Context.WasmRuntimes.find(Thread);
    if (It == Context.WasmRuntimes.end() || !It->second) {
      return false;
    }
    Runtime = It->second;
  }
  // The child owns copied C++ cache state, but its Worker never owned the
  // parent's host arena. Detach that ID before retiring the copied handles.
  if (!Runtime->Transport.BeginForkChildReset()) {
    return false;
  }
  {
    auto LookupLock = Thread->LookupCache->AcquireWriteLock();
    Thread->LookupCache->ClearCache(LookupLock);
  }
  Runtime->SingleStepBlocks.clear();
  Thread->CPUBackend->ClearCache();
  return Runtime->Transport.FinishForkChildReset();
}
#endif

CPU::WasmGuestAddressSpace& ContextImpl::GetWasmAddressSpace() {
  std::scoped_lock lk {CodeBufferListLock};
  if (!WasmAddressSpace) {
    WasmAddressSpace = std::make_shared<CPU::WasmGuestAddressSpace>();
  }
  return *WasmAddressSpace;
}

CPU::CodeManager& ContextImpl::GetWasmCodeManager(Core::InternalThreadState* Thread) {
  if (!Thread || Thread->CTX != this) {
    ERROR_AND_DIE_FMT("Invalid Wasm code manager owner");
  }

  // Initialize the Context-owned address space before taking the runtime map
  // lock. GetWasmAddressSpace uses that same lock for lazy construction.
  Thread->CurrentFrame->WasmAddressSpace = &GetWasmAddressSpace();

  std::shared_ptr<WasmThreadRuntime> Runtime;
  {
    std::scoped_lock lk {CodeBufferListLock};
    auto It = WasmRuntimes.find(Thread);
    if (It == WasmRuntimes.end()) {
      Runtime = std::make_shared<WasmThreadRuntime>();
      WasmRuntimes.emplace(Thread, Runtime);
    } else {
      Runtime = It->second;
      if (!Runtime) {
        Runtime = std::make_shared<WasmThreadRuntime>();
        It->second = Runtime;
      }
    }
  }
  return Runtime->Manager;
}

std::optional<CPU::CodeHandle> ContextImpl::CompileWasmBlock(Core::CpuStateFrame* Frame, uint64_t GuestRIP, uint64_t MaxInst) {
  auto* Thread = Frame->Thread;
  SyscallHandler->PreCompile();
  auto Lock = GuardSignalDeferringSection<std::shared_lock>(CodeInvalidationMutex, Thread);
  auto& Manager = GetWasmCodeManager(Thread);
  const bool SingleStep = Frame->State.flags[X86State::RFLAG_TF_RAW_LOC] != 0;
  if (SingleStep) {
    MaxInst = 1;
  }
  std::shared_ptr<WasmThreadRuntime> Runtime;
  {
    std::scoped_lock lk {CodeBufferListLock};
    Runtime = WasmRuntimes.at(Thread);
  }
  if (auto Cached = Thread->LookupCache->FindWasmBlock(Thread, GuestRIP)) {
    if (!Manager.ResolveFunction(*Cached).has_value()) {
      ERROR_AND_DIE_FMT("Cached Wasm code handle is not callable");
    }
    const auto StepBlock = Runtime->SingleStepBlocks.find(GuestRIP);
    if (!SingleStep || (StepBlock != Runtime->SingleStepBlocks.end() && StepBlock->second == Cached->Id())) {
      return Cached;
    }
  }

#if defined(FEX_WASM_PRIVATE_CODE_ARENA) && FEX_WASM_PRIVATE_CODE_ARENA
  if (Runtime->Transport.ShouldEvictBeforeCompilation()) {
    // This thread owns its Wasm lookup map and every handle in its code
    // manager. Remove all entry points before making their slots reusable.
    // A nested dispatcher can reach this path through a generated call;
    // the transport keeps the outer call active until it has unwound.
    {
      auto LookupLock = Thread->LookupCache->AcquireWriteLock();
      Thread->LookupCache->ClearCache(LookupLock);
    }
    Runtime->SingleStepBlocks.clear();
    Thread->CPUBackend->ClearCache();
  }
#endif

  Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, GuestRIP, MaxInst);
  auto Result = CompileCode(Thread, GuestRIP, MaxInst);
  if (Result.CompiledCode.WasmStatus != CPU::WasmArtifactStatus::Ready) {
    return std::nullopt;
  }
  auto Entry = Result.CompiledCode.WasmEntrypoints.find(GuestRIP);
  if (Entry == Result.CompiledCode.WasmEntrypoints.end() || !Manager.ResolveFunction(Entry->second)) {
    return std::nullopt;
  }

  fextl::vector<uint64_t> CodePages;
  if (Result.NeedsAddGuestCodeRanges) {
    const auto* BlockInfo = Thread->FrontendDecoder->GetDecodedBlockInfo();
    CodePages.assign(BlockInfo->CodePages.begin(), BlockInfo->CodePages.end());
    for (auto CodePage : BlockInfo->CodePages) {
      if (Thread->LookupCache->AddBlockExecutableRange(Thread, BlockInfo->EntryPoints, CodePage, FEXCore::Utils::FEX_PAGE_SIZE)) {
        if (!HostFeatures.SupportsCodeByteValidation) {
          SyscallHandler->MarkGuestExecutableRange(Thread, CodePage, FEXCore::Utils::FEX_PAGE_SIZE);
        }
      }
    }
  }
  for (const auto& [Address, Handle] : Result.CompiledCode.WasmEntrypoints) {
    if (!Manager.ResolveFunction(Handle).has_value()) {
      ERROR_AND_DIE_FMT("Unpublished Wasm code entrypoint");
    }
    Thread->LookupCache->AddWasmBlockMapping(Thread, Address, CodePages, Handle);
    if (SingleStep) {
      Runtime->SingleStepBlocks.insert_or_assign(Address, Handle.Id());
    } else {
      Runtime->SingleStepBlocks.erase(Address);
    }
  }
  return Entry->second;
}
} // namespace FEXCore::Context

namespace FEXCore::CPU {
bool ResetWasmGeneratedCodeAfterFork(Core::InternalThreadState* Thread) {
#if defined(FEX_WASM_PRIVATE_CODE_ARENA) && FEX_WASM_PRIVATE_CODE_ARENA
  if (!Thread || !Thread->CTX) {
    return false;
  }
  auto* Context = static_cast<FEXCore::Context::ContextImpl*>(Thread->CTX);
  return FEXCore::Context::ResetWasmGeneratedCodeAfterFork(*Context, Thread);
#else
  (void)Thread;
  return true;
#endif
}
} // namespace FEXCore::CPU
#endif
