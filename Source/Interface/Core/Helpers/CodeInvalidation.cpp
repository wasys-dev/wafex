// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/CodeInvalidation.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Interface/Core/TailCache.h"

#include "Interface/Context/Context.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/LogManager.h>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm code invalidation ABI requires 64-bit pointers");

namespace FEXCore::CPU {
void Wasm64NotifyTrackActiveThread() noexcept {
  WafexTrackActiveThread();
}
void Wasm64NotifyUntrackActiveThread() noexcept {
  WafexUntrackActiveThread();
}
void Wasm64NotifyBumpTailCacheEpoch() noexcept {
  WafexBumpTailCacheEpoch();
}

void WafexInvalidateCodeRange(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Base, std::uint64_t Length) noexcept {
  if (Frame == nullptr || Frame->Thread == nullptr || Frame->Thread->CTX == nullptr || Length == 0) {
    return;
  }
  Frame->CooperativeDispatchBudget = 0;
  WasmGuestMemorySuspendJitReadScope SuspendJitRead;
  WafexBumpTailCacheEpoch();
  auto* Context = static_cast<FEXCore::Context::ContextImpl*>(Frame->Thread->CTX);
  if (Context->SyscallHandler != nullptr) {
    Context->SyscallHandler->InvalidateGuestCodeRange(Frame->Thread, Base, Length);
  }
}
} // namespace FEXCore::CPU

extern "C" FEX_DEFAULT_VISIBILITY void WafexInvalidateCode(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Entry) {
  if (Frame == nullptr) {
    ERROR_AND_DIE_FMT("Wasm code-invalidation bridge called without a CPU state frame");
  }

  FEXCore::Core::InternalThreadState* Thread = Frame->Thread;
  if (Thread == nullptr) {
    ERROR_AND_DIE_FMT("Wasm code-invalidation bridge called without an internal thread state");
  }
  if (Thread->CTX == nullptr) {
    ERROR_AND_DIE_FMT("Wasm code-invalidation bridge called without a context");
  }

  // Reuse the standard HLE invalidation path so lookup-cache entries and JIT
  // code generations are retired with the same lifetime rules as native FEX.
  FEXCore::CPU::WasmGuestMemorySuspendJitReadScope SuspendJitRead;
  FEXCore::CPU::WafexBumpTailCacheEpoch();
  FEXCore::Context::ContextImpl::ThreadRemoveCodeEntryFromJit(Frame, Entry);
}
