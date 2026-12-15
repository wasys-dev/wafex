// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstddef>
#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEXCore::CPU {
struct WasmMemoryPageCache;
using WasmGuestMemoryVector = uint32_t __attribute__((vector_size(16)));

// Private modes of the bulk imports, distinct from REP element widths.
// Count and the return value are bytes in these modes. A refused prefix
// leaves the count untouched and does not raise a speculative guest fault.
enum class WasmScalarLoop : uint32_t {
  CopyDword = 0x10004,
  FillFourDwords = 0x10010,
};

enum class WasmGuestAtomicOperation : uint32_t {
  CompareExchange,
  Swap,
  Add,
  Subtract,
  And,
  Clear,
  Or,
  Xor,
  Negate,
};

// A process-wide, non-suspending critical section shared by guest memory operations.
class WasmGuestMemoryGuard final {
public:
  WasmGuestMemoryGuard() noexcept;
  ~WasmGuestMemoryGuard();
  WasmGuestMemoryGuard(const WasmGuestMemoryGuard&) = delete;
  WasmGuestMemoryGuard& operator=(const WasmGuestMemoryGuard&) = delete;

private:
  size_t SuspendedStripe {0};
  uint64_t SeqBeforeSuspend {0};
  bool SuspendedJitRead {false};
};

struct WasmJitExecutionState {
  bool InJitBlock {false};
  bool InSingleStep {false};
};

WasmJitExecutionState& WafexGetThreadJitExecutionState() noexcept;

class WasmJitExecutionStateScope final {
public:
  WasmJitExecutionStateScope(bool InJitBlock, bool InSingleStep) noexcept
    : State(WafexGetThreadJitExecutionState()), Previous(State) {
    State.InJitBlock = InJitBlock;
    State.InSingleStep = InSingleStep;
  }
  ~WasmJitExecutionStateScope() {
    State = Previous;
  }
  WasmJitExecutionStateScope(const WasmJitExecutionStateScope&) = delete;
  WasmJitExecutionStateScope& operator=(const WasmJitExecutionStateScope&) = delete;

private:
  WasmJitExecutionState& State;
  WasmJitExecutionState Previous;
};

// Validate a guest write, optionally committing its bytes. False records the
// ordinary write fault. Validation and a requested write share one guard.
bool AccessWasmGuestIntegerStore(uint64_t Address, uint64_t Value, FEXCore::Core::CpuStateFrame* Frame, uint32_t Width, bool Write);
void MarkFrameDirtyRange(Core::CpuStateFrame* Frame, uint64_t Address, uint64_t Size) noexcept;
void WafexClearGuestMemoryPageCache() noexcept;
WasmMemoryPageCache* WafexGetThreadGuestMemoryPageCache() noexcept;
} // namespace FEXCore::CPU

// These leaf helpers perform no allocation, syscall, polling, or user callback.
// A failed access records SynchronousFaultData and WasmMemoryFaultAddress in Frame.
extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexMemoryLoad(uint64_t Address, FEXCore::Core::CpuStateFrame* Frame, uint32_t Width);
extern "C" FEX_DEFAULT_VISIBILITY void
WafexMemoryStore(uint64_t Address, uint64_t Value, FEXCore::Core::CpuStateFrame* Frame, uint32_t Width);
extern "C" FEX_DEFAULT_VISIBILITY FEXCore::CPU::WasmGuestMemoryVector
WafexMemoryLoadVector(uint64_t Address, FEXCore::Core::CpuStateFrame* Frame, uint32_t Width);
extern "C" FEX_DEFAULT_VISIBILITY void
WafexMemoryStoreVector(uint64_t Address, FEXCore::CPU::WasmGuestMemoryVector Value, FEXCore::Core::CpuStateFrame* Frame, uint32_t Width);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexMemoryAtomic(uint64_t Address, uint64_t Value, uint64_t Expected, FEXCore::Core::CpuStateFrame* Frame, uint32_t Width, uint32_t Operation);
extern "C" FEX_DEFAULT_VISIBILITY FEXCore::CPU::WasmGuestMemoryVector
WafexMemoryCAS128(uint64_t Address, FEXCore::CPU::WasmGuestMemoryVector Expected, FEXCore::CPU::WasmGuestMemoryVector Desired,
                    FEXCore::Core::CpuStateFrame* Frame);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexMemoryBulkSet(uint64_t DstAddr, uint64_t Value, uint64_t Count, uint32_t ElemWidth, FEXCore::Core::CpuStateFrame* Frame) noexcept;
extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexMemoryBulkCopy(uint64_t DstAddr, uint64_t SrcAddr, uint64_t Count, uint32_t ElemWidth, FEXCore::Core::CpuStateFrame* Frame) noexcept;
