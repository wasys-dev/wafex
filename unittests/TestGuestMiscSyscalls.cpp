// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestIOBounce.h"
#include "FEXWasm/GuestMiscSyscalls.h"

#include <FEXCore/Core/CoreState.h>

#include <cassert>
#include <cerrno>
#include <cstdint>
#include <linux/membarrier.h>
#include <sys/mman.h>

namespace FEXCore::CPU {
WasmGuestExecutionScope::WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept
  : PreviousFrame {Frame} {}
WasmGuestExecutionScope::~WasmGuestExecutionScope() noexcept = default;
} // namespace FEXCore::CPU

namespace {
std::uint64_t Err(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}
} // namespace

int main() {
  FEXCore::Core::CpuStateFrame Frame {};

  // 1. remap_file_pages -> ENOSYS.
  assert(FEXWasmGuestRemapFilePages64(&Frame, 0x10000, 0x1000, 0, 0, 0) == Err(ENOSYS));

  // 2. pkey_alloc / pkey_free.
  assert(FEXWasmGuestPkeyAlloc64(&Frame, 0, 0) == Err(ENOSYS));
  assert(FEXWasmGuestPkeyAlloc64(&Frame, 1, 0) == Err(EINVAL));
  assert(FEXWasmGuestPkeyAlloc64(&Frame, 0, 0x10) == Err(EINVAL));
  assert(FEXWasmGuestPkeyFree64(&Frame, 0) == Err(EINVAL));

  // 3. membarrier: bad flags -> EINVAL, MEMBARRIER_CMD_QUERY succeeds (>= 0) or ENOSYS.
  assert(FEXWasmGuestMembarrier64(&Frame, MEMBARRIER_CMD_QUERY, 1) == Err(EINVAL));
  const auto QueryRes = FEXWasmGuestMembarrier64(&Frame, MEMBARRIER_CMD_QUERY, 0);
  assert(static_cast<std::int64_t>(QueryRes) >= 0 || QueryRes == Err(ENOSYS));

  // 4. mlockall / munlockall.
  assert(FEXWasmGuestMlockall64(&Frame, 0) == Err(EINVAL));
  assert(FEXWasmGuestMlockall64(&Frame, MCL_ONFAULT) == Err(EINVAL));
  assert(FEXWasmGuestMlockall64(&Frame, 0x1000) == Err(EINVAL));
  assert(FEXWasmGuestMlockall64(&Frame, MCL_CURRENT | MCL_FUTURE) == 0);
  assert(FEXWasmGuestMunlockall64(&Frame) == 0);

  // 5. GuestIO stack bounce buffer avoids heap allocation for <= 4 KiB I/O.
  {
    std::byte Dummy {};
    std::byte StackBuf[FEX::HLE::kGuestIOStackBounceSize] {};
    FEX::HLE::GuestIOBounceBuffer HeapAlloc {nullptr};

    assert(FEX::HLE::SelectGuestIOBounceBuffer(0, &Dummy, StackBuf, sizeof(StackBuf), HeapAlloc) == &Dummy);
    assert(HeapAlloc == nullptr);

    assert(FEX::HLE::SelectGuestIOBounceBuffer(1, &Dummy, StackBuf, sizeof(StackBuf), HeapAlloc) == StackBuf);
    assert(HeapAlloc == nullptr);

    assert(FEX::HLE::SelectGuestIOBounceBuffer(sizeof(StackBuf), &Dummy, StackBuf, sizeof(StackBuf), HeapAlloc) == StackBuf);
    assert(HeapAlloc == nullptr);

    std::byte* Big = FEX::HLE::SelectGuestIOBounceBuffer(sizeof(StackBuf) + 1, &Dummy, StackBuf, sizeof(StackBuf), HeapAlloc);
    assert(Big != nullptr && Big != StackBuf && HeapAlloc.get() == Big);
  }

  // 6. GuestIOVector stack vector buffer avoids heap allocation for <= 16 iovecs.
  {
    std::uint64_t StackVec[FEX::HLE::kGuestIOVectorStackCount] {};
    FEX::HLE::GuestIOHeapAlloc<std::uint64_t> HeapVec {nullptr};

    assert(FEX::HLE::SelectGuestIOBuffer(1, StackVec, FEX::HLE::kGuestIOVectorStackCount, HeapVec) == StackVec);
    assert(HeapVec == nullptr);

    assert(FEX::HLE::SelectGuestIOBuffer(FEX::HLE::kGuestIOVectorStackCount, StackVec, FEX::HLE::kGuestIOVectorStackCount, HeapVec) == StackVec);
    assert(HeapVec == nullptr);

    std::uint64_t* BigVec = FEX::HLE::SelectGuestIOBuffer(FEX::HLE::kGuestIOVectorStackCount + 1, StackVec, FEX::HLE::kGuestIOVectorStackCount, HeapVec);
    assert(BigVec != nullptr && BigVec != StackVec && HeapVec.get() == BigVec);
  }

  return 0;
}
