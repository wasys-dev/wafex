// SPDX-License-Identifier: MIT
// Combined regression fixture for Z3 W319 (exit-flush, FlatSpanOps overflow, SnapshotCompiler isolation).
// Auto-executed by test/remote-units/run.sh scalar lane under GCC & Clang ASan+UBSan -Wall -Wextra -Werror.
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <type_traits>

namespace {

struct PhysicalRegister {
  uint8_t Raw;
  PhysicalRegister() = delete;
  constexpr explicit PhysicalRegister(uint8_t R) : Raw(R) {}
};
static_assert(!std::is_default_constructible_v<PhysicalRegister>);

struct ExitState {
  uint32_t NZCV = 0;
  uint32_t FrameNZCV = 0;
  uint64_t Scratch0 = 0;
  uint64_t Scratch1 = 0;
  uint64_t PendingDelta = 0;
  uint64_t R11Local = 0;
  uint64_t FrameR11 = 0;
  uint64_t FrameRDI = 0;
  uint64_t FrameArg0 = 0;
  uint32_t BudgetLocal = 0;
  uint32_t FrameBudget = 0;
  uint64_t Prefix = 0;
  bool PendingCarryInvert = false;
  bool HasDeferredSyscallR11 = false;
  bool HasLocalBudget = false;
  bool FastMem = false;

  void FlushR11() {
    if (PendingDelta != 0) {
      if (!FastMem) {
        Scratch0 = 0xDEAD0000ULL;
      }
      R11Local = 0xCAFE1111ULL;
      FrameR11 = R11Local;
      PendingDelta = 0;
    }
  }
  void FlushBudget() { FrameBudget = BudgetLocal; }
  void Materialize() {
    FrameNZCV = NZCV;
    FrameR11 = R11Local;
  }
};

// Models H3-w368 GuestFaultOps.cpp & Z2-w391 SSEExceptionOps.cpp
void SimFaultExit(ExitState& S, bool UseSharedColdExit) {
  if (S.PendingCarryInvert) {
    S.NZCV ^= (1u << 29);
  }
  if (UseSharedColdExit) {
    if (S.HasDeferredSyscallR11) S.FlushR11();
    if (S.HasLocalBudget) S.FlushBudget();
    S.Materialize();
    return;
  }
  if (S.HasDeferredSyscallR11) S.FlushR11();
  if (S.HasLocalBudget) S.FlushBudget();
  S.Materialize();
}

// Models H3-w368 CodeInvalidationOps.cpp (flush BEFORE writing Scratch0/1)
void SimCodeInvalidateExit(ExitState& S, uint64_t Entry) {
  if (S.HasDeferredSyscallR11) S.FlushR11();
  if (S.HasLocalBudget) S.FlushBudget();
  S.Scratch0 = Entry;
  S.Materialize();
  S.FrameArg0 = S.Scratch0;
}

// Models Z3-w314 StringOps.cpp EmitLoopBodyEnd + EmitBulkSetFastPath
void SimRepLoopPreemptExit(ExitState& S) {
  if (S.PendingCarryInvert) {
    S.NZCV ^= (1u << 29);
  }
  S.Materialize();
  S.FrameRDI = static_cast<uint32_t>(S.Scratch0 - S.Prefix);
  if (S.HasDeferredSyscallR11) S.FlushR11();
  if (S.HasLocalBudget) S.FlushBudget();
}

uint64_t SimBulkSetUpdateDst(uint64_t DstLocal, uint64_t DeltaBytes, bool Forward,
                             bool IsAddr32, bool GuestIs32, bool HasPrefix) {
  uint64_t Next = Forward ? (DstLocal + DeltaBytes) : (DstLocal - DeltaBytes);
  if (IsAddr32 || !HasPrefix) {
    if (IsAddr32 || GuestIs32) {
      Next = static_cast<uint32_t>(Next);
    }
  }
  return Next;
}

// Models Z3-w314 CallbackOps.cpp & SegmentDescriptorOps.cpp
void SimCallbackReturn(ExitState& S) {
  if (S.PendingCarryInvert) S.NZCV ^= (1u << 29);
  if (S.HasDeferredSyscallR11) S.FlushR11();
  if (S.HasLocalBudget) S.FlushBudget();
  S.Materialize();
}

void SimSegmentDescriptorPreCall(ExitState& S) {
  if (S.HasDeferredSyscallR11) S.FlushR11();
  if (S.HasLocalBudget) S.FlushBudget();
  S.Materialize();
}

// Models Z3-w317 FlatSpanOps.cpp int64_t overflow guards
constexpr uint32_t WasmMemoryPageSize = 65536;
struct FlatRange {
  unsigned Base {};
  int32_t Low {};
  int32_t High {};
  unsigned Count {};
  bool Extend(unsigned Reg, int32_t Offset, int32_t Width) {
    if ((Count && Base != Reg) || Width <= 0) return false;
    const int64_t Off64 = Offset;
    const int64_t End64 = Off64 + static_cast<int64_t>(Width);
    const int64_t Begin = Count ? std::min<int64_t>(Low, Off64) : Off64;
    const int64_t End = Count ? std::max<int64_t>(High, End64) : End64;
    if (Begin < std::numeric_limits<int32_t>::min() || End > std::numeric_limits<int32_t>::max() ||
        (End - Begin) > static_cast<int64_t>(WasmMemoryPageSize)) {
      return false;
    }
    Base = Reg;
    Low = static_cast<int32_t>(Begin);
    High = static_cast<int32_t>(End);
    ++Count;
    return true;
  }
};

std::optional<int32_t> CheckedAddI32(int32_t A, int32_t B) {
  const int64_t Sum = static_cast<int64_t>(A) + static_cast<int64_t>(B);
  if (Sum < std::numeric_limits<int32_t>::min() || Sum > std::numeric_limits<int32_t>::max()) {
    return std::nullopt;
  }
  return static_cast<int32_t>(Sum);
}

// Models Z3-w316 SnapshotCompiler/main.cpp bounds & batch isolation
struct SnapshotState {
  uint64_t base = 0;
  size_t size = 0;
  uint64_t marker_base = 0;
  unsigned markers = 0;
  uint32_t offsets[2] {};
  uint32_t decoded_end_offset = 0;
  bool page2_staged = false;
  uint64_t page2_base = 0;
  size_t page2_size = 0;
  uint32_t last_decoded_bytes = 0;

  uint64_t next_rip(uint64_t rip) const {
    for (unsigned i = 0; i < markers; ++i) {
      if (marker_base + offsets[i] == rip) {
        if (i + 1u < markers) return marker_base + offsets[i + 1u];
        const uint64_t end_off =
          (marker_base >= base && marker_base - base < size) ? (size - (marker_base - base)) : 0;
        if (decoded_end_offset > offsets[i] && decoded_end_offset <= end_off) {
          return marker_base + decoded_end_offset;
        }
        return 0;
      }
    }
    return 0;
  }

  void batch_reset() {
    page2_staged = false;
    page2_base = 0;
    page2_size = 0;
    last_decoded_bytes = 0u;
  }
};

} // namespace

int main() {
  constexpr PhysicalRegister R0(1);
  (void)R0;

  // H3-w368 / Z2-w391: GuestFault & #XM exits normalize CF unconditionally and flush R11/Budget.
  for (bool Shared : {false, true}) {
    ExitState S {};
    S.NZCV = (1u << 29);
    S.PendingDelta = 11;
    S.BudgetLocal = 42;
    S.PendingCarryInvert = true;
    S.HasDeferredSyscallR11 = true;
    S.HasLocalBudget = true;
    SimFaultExit(S, Shared);
    assert(S.FrameNZCV == 0u && S.FrameR11 == 0xCAFE1111ULL && S.FrameBudget == 42u && S.PendingDelta == 0);
  }

  // H3-w368: CodeInvalidation flushes R11/Budget before writing Scratch0.
  {
    ExitState S {};
    S.PendingDelta = 3;
    S.BudgetLocal = 7;
    S.HasDeferredSyscallR11 = true;
    S.HasLocalBudget = true;
    SimCodeInvalidateExit(S, 0x401234ULL);
    assert(S.FrameArg0 == 0x401234ULL && S.FrameR11 == 0xCAFE1111ULL && S.FrameBudget == 7u);
  }

  // Z3-w314: REP preemption preserves Scratch0 for EmitProgress, BulkSet preserves prefixed Addr+Prefix.
  {
    ExitState S {};
    S.NZCV = 0;
    S.Scratch0 = 0x110000004ULL;
    S.Prefix = 0xF0000000ULL;
    S.PendingDelta = 9;
    S.BudgetLocal = 55;
    S.PendingCarryInvert = true;
    S.HasDeferredSyscallR11 = true;
    S.HasLocalBudget = true;
    SimRepLoopPreemptExit(S);
    assert(S.FrameNZCV == (1u << 29) && S.FrameRDI == 0x20000004ULL && S.FrameR11 == 0xCAFE1111ULL && S.FrameBudget == 55u);
    assert(SimBulkSetUpdateDst(0x110000000ULL, 4, true, false, true, true) == 0x110000004ULL);
    assert(SimBulkSetUpdateDst(0x100000000ULL, 4, false, false, true, true) == 0xFFFFFFFCULL);
    assert(SimBulkSetUpdateDst(0xFFFFFFFFULL, 4, true, false, true, false) == 3ULL);
  }

  // Z3-w314: CallbackReturn & SegmentDescriptor idempotent flushes.
  {
    ExitState C {};
    C.PendingDelta = 5;
    C.BudgetLocal = 17;
    C.PendingCarryInvert = true;
    C.HasDeferredSyscallR11 = true;
    C.HasLocalBudget = true;
    SimCallbackReturn(C);
    assert(C.FrameNZCV == (1u << 29) && C.FrameR11 == 0xCAFE1111ULL && C.FrameBudget == 17u);

    ExitState D {};
    D.PendingDelta = 5;
    D.BudgetLocal = 21;
    D.HasDeferredSyscallR11 = true;
    D.HasLocalBudget = true;
    SimSegmentDescriptorPreCall(D);
    SimSegmentDescriptorPreCall(D);
    assert(D.FrameR11 == 0xCAFE1111ULL && D.FrameBudget == 21u);
  }

  // Z3-w317: FlatSpanOps overflow guards.
  {
    FlatRange R {};
    assert(!R.Extend(0, std::numeric_limits<int32_t>::max() - 1, 4));
    assert(R.Extend(0, -0x70000000, 4));
    assert(!R.Extend(0, 0x70000000, 4));
    assert(!CheckedAddI32(0x40000000, 0x40000000).has_value());
    assert(CheckedAddI32(16, -4) == 12);
  }

  // Z3-w316: SnapshotCompiler bounds & batch reset.
  {
    SnapshotState S {};
    S.base = 0x1000;
    S.size = 16;
    S.marker_base = 0x100C;
    S.markers = 1;
    S.offsets[0] = 0;
    S.decoded_end_offset = 8;
    assert(S.next_rip(0x100C) == 0);
    S.decoded_end_offset = 4;
    assert(S.next_rip(0x100C) == 0x1010);

    S.page2_staged = true;
    S.page2_base = 0x4000;
    S.page2_size = 128;
    S.last_decoded_bytes = 9;
    S.batch_reset();
    assert(!S.page2_staged && S.page2_base == 0 && S.page2_size == 0 && S.last_decoded_bytes == 0);
  }

  std::puts("PASS [Z3_W319_EXIT_FLUSH_SNAPSHOT_CLOSURE]");
  return 0;
}
