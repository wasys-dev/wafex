// SPDX-License-Identifier: MIT
#include "Interface/Core/Dispatcher/ZygoteInProcExit.h"
#include "Interface/Core/Runtime/GuestAtomic.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <limits>

namespace {

void RequireTrue(bool Cond, const char* Msg) {
  if (!Cond) {
    std::fprintf(stderr, "FAIL: %s\n", Msg);
    std::exit(1);
  }
}

} // namespace

int main() {
  using namespace FEXCore::CPU;
  using namespace FEXCore::CPU::GuestAtomic;
  int Cases = 0;

  // 1. WidthMask handles valid widths and returns 0 without shift UB for invalid widths.
  {
    RequireTrue(WidthMask(1) == 0xFFULL, "width 1 mask");
    RequireTrue(WidthMask(2) == 0xFFFFULL, "width 2 mask");
    RequireTrue(WidthMask(4) == 0xFFFFFFFFULL, "width 4 mask");
    RequireTrue(WidthMask(8) == std::numeric_limits<uint64_t>::max(), "width 8 mask");
    for (uint32_t BadWidth : {0u, 3u, 5u, 7u, 9u, 16u, 64u, std::numeric_limits<uint32_t>::max()}) {
      RequireTrue(WidthMask(BadWidth) == 0ULL, "invalid width returns 0 safely");
    }
    ++Cases;
  }

  // 2. ApplyAtomicOperation and ShouldWriteAtomic mask upper bits of Old consistently.
  {
    const uint32_t CmpXchg = static_cast<uint32_t>(WasmGuestAtomicOperation::CompareExchange);
    const uint32_t OrOp = static_cast<uint32_t>(WasmGuestAtomicOperation::Or);
    const uint32_t XorOp = static_cast<uint32_t>(WasmGuestAtomicOperation::Xor);
    const uint32_t AddOp = static_cast<uint32_t>(WasmGuestAtomicOperation::Add);
    const uint32_t SubOp = static_cast<uint32_t>(WasmGuestAtomicOperation::Subtract);
    const uint32_t ClearOp = static_cast<uint32_t>(WasmGuestAtomicOperation::Clear);
    const uint32_t NegOp = static_cast<uint32_t>(WasmGuestAtomicOperation::Negate);

    RequireTrue(ShouldWriteAtomic(0x100ULL, 0x00ULL, 1, CmpXchg), "cmpxchg masks Old high bits (w=1)");
    RequireTrue(ApplyAtomicOperation(0x100ULL, 0x42ULL, 0x200ULL, 1, CmpXchg) == 0x42ULL,
                "cmpxchg replaces when masked Old == masked Expected");
    RequireTrue(ApplyAtomicOperation(0x1AAULL, 0x42ULL, 0x00ULL, 1, CmpXchg) == 0xAAULL,
                "cmpxchg miss returns masked Old");
    RequireTrue(ApplyAtomicOperation(0x12345601ULL, 0x10ULL, 0, 1, OrOp) == 0x11ULL,
                "or masks Old high bits");
    RequireTrue(ApplyAtomicOperation(0x123456FFULL, 0x0FULL, 0, 1, XorOp) == 0xF0ULL,
                "xor masks Old high bits");
    RequireTrue(ApplyAtomicOperation(0x123400FFULL, 0x01ULL, 0, 1, AddOp) == 0x00ULL, "add wraps w=1");
    RequireTrue(ApplyAtomicOperation(0x12340000ULL, 0x01ULL, 0, 1, SubOp) == 0xFFULL, "sub wraps w=1");
    RequireTrue(ApplyAtomicOperation(0x123400FFULL, 0x0FULL, 0, 1, ClearOp) == 0xF0ULL, "clear masks w=1");
    RequireTrue(ApplyAtomicOperation(0x12340001ULL, 0, 0, 1, NegOp) == 0xFFULL, "negate wraps w=1");
    ++Cases;
  }

  // 3. ExecuteFastPathAtomic across widths 1, 2, 4, 8.
  {
    uint32_t Slot = 0x10;
    const uint64_t Addr = reinterpret_cast<uint64_t>(&Slot);
    RequireTrue(ExecuteFastPathAtomic<uint32_t>(Addr, 0x25, 0x10,
                static_cast<uint32_t>(WasmGuestAtomicOperation::CompareExchange)) == 0x10 && Slot == 0x25,
                "fast cmpxchg hit");
    RequireTrue(ExecuteFastPathAtomic<uint32_t>(Addr, 0x99, 0x10,
                static_cast<uint32_t>(WasmGuestAtomicOperation::CompareExchange)) == 0x25 && Slot == 0x25,
                "fast cmpxchg miss");
    RequireTrue(ExecuteFastPathAtomic<uint32_t>(Addr, 0x01, 0,
                static_cast<uint32_t>(WasmGuestAtomicOperation::Negate)) == 0x25 && Slot == static_cast<uint32_t>(-0x25),
                "fast negate");
    uint8_t ByteSlot = 0x0F;
    RequireTrue(ExecuteFastPathAtomic<uint8_t>(reinterpret_cast<uint64_t>(&ByteSlot), 0x03, 0,
                static_cast<uint32_t>(WasmGuestAtomicOperation::Clear)) == 0x0F && ByteSlot == 0x0C,
                "fast clear u8");
    ++Cases;
  }

  // 4. ZygoteInProcExit resets stale suppression & protected FDs on Begin and gates Consume on Active.
  {
    using namespace Wafex;
    BeginZygoteInProcessExitScope();
    SetZygoteSuppressMapInvalidate(true);
    SetZygoteInProcessProtectedFds(10, 11, 12, 13, 14);
    RequireTrue(ShouldZygoteSuppressMapInvalidate(), "suppress active inside scope");
    RequireTrue(TryExitZygoteInProcess(0x142), "exit accepted while active");

    // Simulate abandoned scope followed by a fresh BeginZygoteInProcessExitScope().
    BeginZygoteInProcessExitScope();
    RequireTrue(!ShouldZygoteSuppressMapInvalidate(), "Begin resets stale SuppressMapInvalidate");
    const int* Fds = GetZygoteInProcessProtectedFds();
    for (int i = 0; i < 5; ++i) {
      RequireTrue(Fds[i] == -1, "Begin resets stale ProtectedFds");
    }
    int Code = -1;
    RequireTrue(!ConsumeZygoteInProcessExit(Code), "Begin clears stale Requested");

    // Inactive scope with manually set Requested must NOT consume.
    auto& State = GetZygoteInProcExitState();
    State.Active = false;
    State.Requested = true;
    State.ExitCode = 7;
    RequireTrue(!ConsumeZygoteInProcessExit(Code), "Consume rejects inactive scope");
    State.Requested = false;

    BeginZygoteInProcessExitScope();
    RequireTrue(TryExitZygoteInProcess(0x123), "exit requested");
    RequireTrue(IsZygoteInProcessExitRequested(), "exit reported requested");
    RequireTrue(ConsumeZygoteInProcessExit(Code) && Code == 0x23, "exit consumed masked to 0xFF");
    EndZygoteInProcessExitScope();
    RequireTrue(!IsZygoteInProcessActive() && !TryExitZygoteInProcess(1), "inactive after End");
    ++Cases;
  }

  std::printf("GUEST_ATOMIC_ZYGOTE_EXIT_TEST_PASS cases=%d\n", Cases);
  return 0;
}
