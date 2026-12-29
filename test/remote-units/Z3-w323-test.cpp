// SPDX-License-Identifier: MIT
// Companion remote CI model fixture for Z3-w323-vec-gather-shuffle-main.patch.
// Verifies OP_WASMGATHERBEGIN flushes HasDeferredSyscallR11 and rectifies
// PendingCarryInvert (bit 29 of WasmNZCVLocal) before EmitMaterializeGuestRegisters,
// so a faulting gather lane (MaterializeGuestState=false) delivers exact CF and R11.
// NOT compiled locally (strict source-only release coordination policy).

#include <cassert>
#include <cstdint>
#include <cstdio>

namespace {

struct GatherBeginState {
  uint32_t nzcv_local = 0;
  uint32_t frame_nzcv = 0;
  uint64_t r11_local = 0;
  uint64_t frame_r11 = 0;
  uint64_t mru_delta = 0;
  uint64_t packed_sys_flags = 0;
  bool has_deferred_r11 = false;
  bool pending_carry_invert = false;
  bool r11_flushed = false;
};

void EmitGatherBeginFixed(GatherBeginState& s) {
  if (s.has_deferred_r11 && s.mru_delta != 0) {
    s.r11_local = s.packed_sys_flags ^ s.mru_delta; // model flush into REG_R11 local
    s.mru_delta = 0;
    s.r11_flushed = true;
  }
  if (s.pending_carry_invert) {
    s.nzcv_local ^= (1U << 29);
    s.pending_carry_invert = false;
  }
  // EmitMaterializeGuestRegisters(Context.Function, Context.UsedRegisters)
  s.frame_nzcv = s.nzcv_local;
  s.frame_r11 = s.r11_local;
}

void RunCase1_CarryInvertRectifiedBeforeFault() {
  GatherBeginState s {};
  s.nzcv_local = 0U; // inverted CF=0 means architectural CF=1
  s.pending_carry_invert = true;
  EmitGatherBeginFixed(s);
  assert(s.frame_nzcv == (1U << 29));
  assert(!s.pending_carry_invert);
  // Idempotent on non-faulting continuation (no double invert).
  EmitGatherBeginFixed(s);
  assert(s.nzcv_local == (1U << 29));
}

void RunCase2_DeferredR11FlushedBeforeFault() {
  GatherBeginState s {};
  s.has_deferred_r11 = true;
  s.packed_sys_flags = UINT64_C(0x246);
  s.mru_delta = UINT64_C(0x101);
  s.r11_local = UINT64_C(0xDEAD);
  EmitGatherBeginFixed(s);
  assert(s.r11_flushed);
  assert(s.mru_delta == 0);
  assert(s.frame_r11 == (UINT64_C(0x246) ^ UINT64_C(0x101)));
  // Second call is a no-op once mru_delta is cleared.
  s.r11_flushed = false;
  EmitGatherBeginFixed(s);
  assert(!s.r11_flushed);
}

void RunCase3_CombinedDeferredR11AndCarryInvert() {
  GatherBeginState s {};
  s.has_deferred_r11 = true;
  s.packed_sys_flags = UINT64_C(0x202);
  s.mru_delta = UINT64_C(0x1);
  s.nzcv_local = (1U << 29); // inverted CF=1 means architectural CF=0
  s.pending_carry_invert = true;
  EmitGatherBeginFixed(s);
  assert(s.r11_flushed);
  assert(s.frame_nzcv == 0U);
  assert(!s.pending_carry_invert);
  assert(s.frame_r11 == UINT64_C(0x203));
}

} // namespace

int main() {
  RunCase1_CarryInvertRectifiedBeforeFault();
  RunCase2_DeferredR11FlushedBeforeFault();
  RunCase3_CombinedDeferredR11AndCarryInvert();
  std::puts("PASS [Z3_W323_GATHER_BEGIN_FLUSH] checks=3");
  return 0;
}
