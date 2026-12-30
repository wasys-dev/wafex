// SPDX-License-Identifier: MIT
#include "Snapshot.h"
#include "Runtime/ExternalGuestIsa.h"
#include "Runtime/SnapshotFrame.h"
#include "GuestIRCompiler.h"
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
#include "Interface/Core/ColdFrontendReuseIRSnapshot.h"
#endif
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>
#include <cstdio>
#include <cstring>

static uint64_t base;
static const uint8_t* code;
static size_t size;
static unsigned reads;
static unsigned dispatch;
static bool is_arm64_snapshot;
static bool need_page;
// H1-w303 (v1.9.38): non-contiguous 2nd branch-page staging (0 new imports,
// 1 multiplexed export keeping exports == 16 <= 16 ceiling; pairs with C3-w131).
#ifndef WAFEX_SNAPSHOT_FLAG_BRANCH_PAGE
#define WAFEX_SNAPSHOT_FLAG_BRANCH_PAGE 0x01000000u
#endif
static bool branch_page_allowed;
static bool need_branch_page;
static uint64_t requested_branch_page;
static uint64_t page2_base;
static size_t page2_size;
static bool page2_staged;
static uint8_t page2_buf[4096];
static uint64_t last_used_page2_base;
static uint64_t last_page2_span;
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
static uint64_t pre_ra_code_page_epoch = 1u;
#endif
// Optional i32 export argument from JS. Omitted arguments become zero.
// Keep the full offset stream for existing callers and operation tracing.
static constexpr uint32_t kMarkerCountMode = 0x4d430001u;
static bool marker_batch_active;
static unsigned marker_batch_count;
static bool marker_batch_rmw;
void request_snapshot_page() { need_page = true; }
bool dispatch_snapshot() { return dispatch != 0; }
bool memory_snapshot() { return dispatch == 2; }
unsigned snapshot_get_reads() { return reads; }
bool snapshot_branch_page_allowed() { return branch_page_allowed; }
bool snapshot_has_page2() { return page2_staged && page2_size != 0; }
bool snapshot_get_page2(uint64_t* out_base, size_t* out_size) {
  if (!page2_staged || page2_size == 0) return false;
  if (out_base) *out_base = page2_base;
  if (out_size) *out_size = page2_size;
  return true;
}
const uint8_t* snapshot_get_page2_ptr() {
  return (page2_staged && page2_size != 0) ? page2_buf : nullptr;
}
void snapshot_record_used_page2(uint64_t used_base, uint32_t min_off, uint32_t span_len) {
  last_used_page2_base = used_base;
  last_page2_span = (uint64_t{min_off} << 32) | uint64_t{span_len};
}
bool snapshot_has_branch_page_request() { return need_branch_page; }
bool snapshot_try_request_branch_page(uint64_t target_pc) {
  if (!branch_page_allowed || page2_staged || need_branch_page || !code || size == 0) return false;
  if (target_pc >= (1ULL << 47)) return false;
  const uint64_t p1 = base & ~4095ULL;
  const uint64_t p2 = target_pc & ~4095ULL;
  if (p2 == p1) return false;
  // Match C3-w129/w130/w131 signed 24-bit page1_delta (excluding 0).
  const int64_t delta_pages = static_cast<int64_t>(p2 >> 12) - static_cast<int64_t>(p1 >> 12);
  if (delta_pages < -0x7fffffLL || delta_pages > 0x7fffffLL || delta_pages == 0) return false;
  // Do not hijack a sequential end-of-page1 partial instruction fetch (NeedPage = 4).
  if (target_pc >= base && target_pc - base == size && size == 4096 - (base & 4095)) return false;
  requested_branch_page = p2;
  need_branch_page = true;
  return true;
}
extern "C" __attribute__((export_name("WafexBranchPageControl")))
uint64_t branch_page_control(uint32_t op, uint64_t arg0, uint32_t arg1) {
  switch (op) {
  case 0u: return requested_branch_page;
  case 1u:
    if (arg1 == 0u || arg1 > sizeof(page2_buf) || (arg0 & 4095ULL) != 0ULL || arg0 >= (1ULL << 47)) {
      page2_staged = false;
      page2_base = 0;
      page2_size = 0;
      return 0;
    }
    page2_base = arg0;
    page2_size = arg1;
    page2_staged = true;
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
    ++pre_ra_code_page_epoch;
#endif
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(page2_buf));
  case 2u: return last_used_page2_base;
  case 3u: return last_page2_span;
  case 4u:
    page2_staged = false;
    page2_base = 0;
    page2_size = 0;
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
    ++pre_ra_code_page_epoch;
#endif
    return 0;
  default: return 0;
  }
}
static bool rmw;
bool isolated_rmw() { return rmw; }
void set_isolated_rmw(bool value) { rmw = value; }
static bool split_store;
bool isolated_split_store() { return split_store; }
void set_isolated_split_store(bool value) { split_store = value; }

// One straight-line guest block. Post-RA markers must still describe the
// complete instruction stream in execution order before a block can run.
static unsigned markers;
unsigned snapshot_get_markers() { return markers; }
static uint32_t last_decoded_bytes = 0u;
#if defined(WAFEX_H3_REGION_MEMBERS) && defined(WAFEX_SNAPSHOT_COMPILER)
#if !defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
#error WAFEX_H3_REGION_MEMBERS requires the existing CI PreRA control export
#endif
// Published only for a successful ordinary compile; empty means unavailable.
static std::vector<uint32_t> last_region_members;
static bool pin_fixed_regions = false;
bool snapshot_pin_fixed_regions() { return pin_fixed_regions; }
// Enabled only when the host promises same-page-offset bindings on every
// lookup, install, and rebind. A legacy frame consumer must not accept it.
static bool aligned_region_origin = false;
static bool aligned_region_candidate = false;
// Trial-only, one-shot decode hints. No page authority, IR, or Wasm state is
// imported. FEX fetches every selected block from the current snapshot.
static uint64_t warm_pending, warm_active, warm_root;
static unsigned warm_queried, warm_added;
extern "C" void WafexWarmGrew(uint64_t root, uint64_t target) {
  if (root == warm_root && root == base && target > root && target - root < size && warm_queried)
    warm_added = static_cast<unsigned>(target - root);
}
extern "C" unsigned WafexWarmTargets(uint64_t root, uint64_t *out, unsigned capacity) {
  if (!warm_active || !code || !out || !capacity || root != warm_root ||
      root != base || size > 4096u - (root & 4095u))
    return 0;
  unsigned count = 0;
  const auto packed = warm_active;
  warm_active = 0; // never leak hints to a prefix retry or a nested decode
  for (unsigned i = 0; i < 4 && count < capacity; ++i) {
    const auto offset = (packed >> (i * 16u)) & 65535u;
    if (!offset || offset >= size) continue;
    out[count++] = root + offset;
  }
  warm_queried = count;
  return count;
}
bool snapshot_aligned_region_origin() { return aligned_region_origin; }
void snapshot_certify_aligned_region_binding() { aligned_region_candidate = true; }
#endif
static uint64_t marker_base;
static bool in_batch_compile = false;
static uint32_t offsets[256];
static bool normalize_carry[256];
static bool report_markers = true;
static bool saved_leaf_report_markers = true;
static bool saved_leaf_in_batch = false;
void snapshot_begin_leaf_batch() {
  saved_leaf_report_markers = report_markers;
  saved_leaf_in_batch = in_batch_compile;
  report_markers = false;
  in_batch_compile = true;
}
void snapshot_end_leaf_batch() {
  report_markers = saved_leaf_report_markers;
  in_batch_compile = saved_leaf_in_batch;
}
extern "C" __attribute__((import_module("pilot"), import_name("marker")))
void report_marker(uint32_t, uint32_t);
void set_snapshot_marker_base(uint64_t entry_pc) {
  marker_base = entry_pc;
}
void reset_snapshot_markers() {
  markers = 0;
  set_isolated_rmw(false);
  set_isolated_split_store(false);
  set_snapshot_decoded_end(0);
  last_decoded_bytes = 0u;
}
void snapshot_reset_batch_region(uint64_t entry_pc) {
  reset_snapshot_markers();
  set_snapshot_marker_base(entry_pc);
}
void record_snapshot_marker(uint32_t offset, bool normalizeCarry) {
  if (markers == 256) __builtin_trap();
  if (!page2_staged) {
    const uint64_t end_off = (marker_base >= base && marker_base - base < size) ? (size - (marker_base - base)) : 0;
    if (offset >= end_off || (!markers ? offset != 0 : offset <= offsets[markers - 1])) __builtin_trap();
  }
  normalize_carry[markers] = normalizeCarry;
  offsets[markers++] = offset;
  // Internal offsets are needed for recovery even without host telemetry.
  if (!report_markers) return;
  if (marker_batch_active) {
    ++marker_batch_count;
    marker_batch_rmw |= rmw;
  } else {
    report_marker(offset, rmw);
  }
}
bool snapshot_normalize_carry(unsigned prefix) {
  if (is_arm64_snapshot && markers == 0) return false;
  if (prefix >= markers) __builtin_trap();
  return normalize_carry[prefix];
}
static uint32_t decoded_end_offset;
void set_snapshot_decoded_end(uint32_t end_offset) {
  decoded_end_offset = end_offset;
}
unsigned snapshot_prefix(uint64_t rip) {
  for (unsigned i = 0; i < markers; ++i)
    if (marker_base + offsets[i] == rip) return i;
  if (page2_staged) {
    for (unsigned i = 0; i < markers; ++i)
      if (marker_base + static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(offsets[i]))) == rip) return i;
  }
  if (is_arm64_snapshot && markers == 0) return 0;
  __builtin_trap();
}
uint64_t snapshot_next_rip(uint64_t rip) {
  for (unsigned i = 0; i < markers; ++i) {
    if (marker_base + offsets[i] == rip) {
      if (i + 1u < markers) return marker_base + offsets[i + 1u];
      // Match record_snapshot_marker(): decoded_end_offset is relative to marker_base, not base.
      const uint64_t end_off = (marker_base >= base && marker_base - base < size) ? (size - (marker_base - base)) : 0;
      if (decoded_end_offset > offsets[i] && decoded_end_offset <= end_off) {
        return marker_base + decoded_end_offset;
      }
      return 0;
    }
  }
  return 0;
}
bool snapshot_is_call_at(uint64_t rip) {
  if (!code || rip < base || rip - base >= size) return false;
  size_t pos = static_cast<size_t>(rip - base);
  while (pos < size) {
    const uint8_t b = code[pos];
    if (b == 0x66 || b == 0x67 || b == 0xf2 || b == 0xf3 ||
        b == 0x26 || b == 0x2e || b == 0x36 || b == 0x3e ||
        b == 0x64 || b == 0x65 || b == 0xf0) {
      ++pos;
    } else {
      break;
    }
  }
  if (pos < size && (code[pos] & 0xf0) == 0x40) ++pos;
  if (pos >= size) return false;
  const uint8_t op = code[pos++];
  if (op == 0xe8 || op == 0x9a) return true;
  if (op == 0xff && pos < size) {
    const unsigned reg = (code[pos] >> 3) & 7u;
    return reg == 2u || reg == 3u;
  }
  return false;
}
static bool read_snapshot_guest_byte(uint64_t pc, uint8_t& out) {
  if (code && pc >= base && pc - base < size) {
    out = code[pc - base];
    return true;
  }
  if (page2_staged && page2_size != 0 && pc >= page2_base && pc - page2_base < page2_size) {
    out = page2_buf[pc - page2_base];
    return true;
  }
  return false;
}

bool snapshot_is_rep_cmps_scas_at(uint64_t rip) {
  // H2-w397: Read across page1 and page2_staged (handles cross-page branch targets
  // and REP instructions straddling page1->page2), capped at 15-byte x86-64 max len.
  constexpr size_t kMaxX86InsnLen = 15;
  size_t len = 0;
  bool has_rep = false;
  uint8_t b = 0;
  while (len < kMaxX86InsnLen) {
    if (!read_snapshot_guest_byte(rip + len, b)) return false;
    if (b == 0xf2 || b == 0xf3) {
      has_rep = true;
      ++len;
    } else if (b == 0x66 || b == 0x67 ||
               b == 0x26 || b == 0x2e || b == 0x36 || b == 0x3e ||
               b == 0x64 || b == 0x65) {
      ++len;
    } else {
      break;
    }
  }
  if (!has_rep || len >= kMaxX86InsnLen) return false;
  if ((b & 0xf0) == 0x40) { // optional REX
    ++len;
    if (len >= kMaxX86InsnLen || !read_snapshot_guest_byte(rip + len, b)) return false;
  }
  return b == 0xa6 || b == 0xa7 || b == 0xae || b == 0xaf;
}

static bool report_operations = true;
extern "C" __attribute__((import_module("pilot"), import_name("operation")))
void record_operation(const char*, size_t);
bool report_snapshot_operations() { return report_operations; }
void record_snapshot_op(const char* name, size_t length) { if (report_operations) record_operation(name, length); }

bool bind_snapshot(uint64_t pc, const uint8_t* bytes, size_t length) {
  if (!bytes || !length || (length > 4096 - (pc & 4095) && (!dispatch_snapshot() || length > 15))) return false;
  base = pc;
  if (!in_batch_compile) marker_base = pc;
  code = bytes;
  size = length;
  return true;
}

// Only this standalone tool redirects the wasm64 decoder's instruction fetch.
extern "C" bool __wrap__ZN7FEXCore3CPU31Wasm64ReadGuestInstructionBytesEPNS_4Core19InternalThreadStateEmPvmPm(
    void*, uint64_t pc, void* dest, size_t len, uint64_t* fault) noexcept {
  if (code && pc >= base && len <= size && pc - base <= size - len) {
    std::memcpy(dest, code + (pc - base), len);
    ++reads;
    return true;
  }
  if (page2_staged && page2_size != 0 && pc >= page2_base &&
      len <= page2_size && pc - page2_base <= page2_size - len) {
    std::memcpy(dest, page2_buf + (pc - page2_base), len);
    ++reads;
    return true;
  }
  if (fault) *fault = (code && pc >= base && pc - base < size) ? base + size : pc;
  return false;
}

struct Request {
  uint64_t pc;
  uint32_t count, pages, length, dispatch;
  uint8_t bytes[4096];
};
__attribute__((import_module("pilot"), import_name("request")))
extern "C" void receive(Request*);
__attribute__((import_module("pilot"), import_name("result")))
extern "C" void send_result(const void*, size_t, uint32_t, uint32_t, uint32_t, uint32_t);
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
__attribute__((import_module("pilot"), import_name("decline")))
extern "C" void send_decline(const char*, uint32_t, const char*, uint32_t);
#endif

// One compiler per Wasm instance. Requests cannot change the scheduling
// policy or retain a pointer into another request's bounded code snapshot.
static std::unique_ptr<Wafex::GuestIR::GuestIRCompiler> compiler;
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
static std::vector<uint8_t>* cold_destination;
static bool cold_probe_active;
static bool cold_read_only;
static bool cold_probe_declined;
static char cold_decline_reason[48];
static char cold_decline_op_name[48];
static uint32_t cold_decline_reason_len;
static uint32_t cold_decline_op_name_len;
// Opt-in (default OFF) Pre-RA CIR3 + ColdProbeFallbackReuseSession control state.
static uint32_t pre_ra_flags = 0u;
static bool portable_jit = false;
static bool portable_candidate = false;
// Diagnostic only. This field cannot certify a template for relocation.
static uint32_t binding_outcome;
void snapshot_note_binding_outcome(uint32_t outcome) { binding_outcome = outcome; }
static bool portable_cold_jit = false;
static bool frame_entry_pc = false;
static bool frame_boundary = false;
bool snapshot_allow_frame_boundary() {
  return frame_boundary && !cold_destination;
}
static bool capture_cold_reason = false;
static bool early_cold_prefix = false;
static uint64_t early_prefix_count = 0;
bool snapshot_early_cold_prefix() { return early_cold_prefix; }
void snapshot_count_early_prefix() { ++early_prefix_count; }
static char post_ra_decline[96] {};
bool snapshot_use_entry_binding(bool Multiblock) {
  // Normal and fallback JIT profiles must never share a template namespace.
  const bool admitted = Multiblock ? !cold_destination :
      portable_cold_jit && cold_destination && !cold_probe_active && !cold_read_only;
  return !frame_entry_pc && portable_jit && admitted && !page2_staged && !branch_page_allowed &&
         !in_batch_compile && !report_operations;
}
bool snapshot_use_frame_entry_binding(bool Multiblock) {
  // A cold trial can emit a JIT block after CIR rejection. Admit only its
  // single-block fallback, with the separate cold-JIT opt-in. Probes, two-page
  // requests, batches and operation-reporting requests keep their old ABI.
  const bool admitted = !cold_destination || (portable_cold_jit && !Multiblock);
  return frame_entry_pc && admitted && !cold_probe_active && !cold_read_only &&
         !page2_staged && !branch_page_allowed && !in_batch_compile && !report_operations;
}
void snapshot_certify_entry_binding() { portable_candidate = true; }
static uint64_t pre_ra_export_hits = 0u;
static uint64_t pre_ra_export_declines = 0u;
static uint64_t pre_ra_total_ra_runs = 0u;
static uint64_t pre_ra_total_frontend_decodes = 0u;
static uint64_t pre_ra_total_lower_calls = 0u;
static uint32_t cold_header_relocations = 0u;
static uint32_t cold_expanded_header_relocations = 0u;
static Wafex::ColdIR::Cir3BodyRelocations cold_body_relocations {};
static uint64_t pre_ra_session_id = 1u;
static Wafex::GuestIR::ColdProbeFallbackReuseSession pre_ra_reuse_session;
static Wafex::GuestIR::ColdProbeFallbackStats pre_ra_stats_base {};
std::vector<uint8_t>* snapshot_cold_destination() { return cold_destination; }
bool snapshot_cold_probe_active() { return cold_probe_active; }
bool snapshot_cold_read_only() { return cold_read_only; }
static uint32_t copy_cold_identifier(char* dst, uint32_t capacity,
                                     const char* src, bool required) {
  if (!capacity) return 0u;
  if (!src || !*src) {
    if (!required) {
      dst[0] = '\0';
      return 0u;
    }
    src = "unknown";
  }
  uint32_t len = 0u;
  bool valid = true;
  while (src[len] && len + 1u < capacity) {
    const unsigned char c = static_cast<unsigned char>(src[len]);
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '_')) {
      valid = false;
      break;
    }
    ++len;
  }
  if (!valid) {
    src = "other";
    len = 5u;
    if (len + 1u > capacity) len = capacity - 1u;
  }
  for (uint32_t i = 0u; i < len; ++i) dst[i] = src[i];
  dst[len] = '\0';
  return len;
}
void snapshot_mark_cold_declined(const char* RejectReason, const char* RejectOpName) {
  cold_decline_reason_len = copy_cold_identifier(
      cold_decline_reason, static_cast<uint32_t>(sizeof(cold_decline_reason)),
      RejectReason, true);
  cold_decline_op_name_len = copy_cold_identifier(
      cold_decline_op_name, static_cast<uint32_t>(sizeof(cold_decline_op_name)),
      RejectOpName, false);
  cold_probe_declined = true;
}
#endif

extern "C" __attribute__((export_name("WafexCompileSnapshot"))) int compile_request(uint32_t marker_mode) {
#if defined(WAFEX_H3_REGION_MEMBERS) && defined(WAFEX_SNAPSHOT_COMPILER)
  const uint64_t warm_request = warm_pending;
  warm_pending = warm_active = 0;
  warm_added = warm_queried = 0;
  last_region_members.clear();
#endif
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
  cold_header_relocations = 0u;
  cold_expanded_header_relocations = 0u;
  cold_body_relocations = {};
#endif
  using Frame = FEXCore::Core::CpuStateFrame;
  static_assert(sizeof(Frame) == SnapshotFrameSize && offsetof(Frame, State.rip) == SnapshotRip &&
                offsetof(Frame, State.gregs) == SnapshotGpr && offsetof(Frame, State.xmm) == SnapshotXmm &&
                offsetof(Frame, CooperativeDispatchBudget) == SnapshotBudget);
  static_assert(offsetof(Request, bytes) == 24);
  static_assert(offsetof(Frame, State.xmm.sse.data) == SnapshotXmm &&
                sizeof(Frame::State.xmm.sse.data) == 16 * 16);
  static_assert(offsetof(Frame, State.pf_raw) == SnapshotParity && offsetof(Frame, State.af_raw) == SnapshotAux);
  static_assert(offsetof(Frame, State.flags) == SnapshotFlags);
  static_assert(offsetof(Frame, State.mm) == SnapshotMM && sizeof(Frame::State.mm) == 8 * 16);
  static_assert(offsetof(Frame, State.FCW) == SnapshotFCW && offsetof(Frame, State.AbridgedFTW) == SnapshotFTW);
  static_assert(offsetof(Frame, State.FIP) == SnapshotFIP);
  static_assert(FEXCore::X86State::X87FLAG_IE_LOC == 32 && FEXCore::X86State::X87FLAG_TOP_LOC == 43 &&
                FEXCore::X86State::X87FLAG_C3_LOC == 46 && FEXCore::X86State::X87FLAG_B_LOC == 47);
  static_assert(offsetof(Frame, State.mxcsr) == SnapshotMxcsr);
  static_assert(offsetof(Frame, State.fs_cached) == SnapshotFsBase && offsetof(Frame, State.gs_cached) == SnapshotGsBase);
  static_assert(offsetof(Frame, SynchronousFaultData.FaultToTopAndGeneratedException) == SnapshotFaultFlag);
  static_assert(offsetof(Frame, SynchronousFaultData.Signal) == SnapshotFaultSignal);
  static_assert(offsetof(Frame, SynchronousFaultData.TrapNo) == SnapshotFaultVector);
  static_assert(offsetof(Frame, SynchronousFaultData.si_code) == SnapshotFaultCode);
  static_assert(offsetof(Frame, SynchronousFaultData.err_code) == SnapshotFaultError);
  static_assert(offsetof(Frame, WasmMemoryFaultAddress) == SnapshotFaultAddress);
  Request r {};
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
  portable_candidate = false;
#if defined(WAFEX_H3_REGION_MEMBERS) && defined(WAFEX_SNAPSHOT_COMPILER)
  aligned_region_candidate = false;
#endif
  binding_outcome = 0;
#endif
  receive(&r);
  marker_batch_active = false;
  // Request.dispatch bitfield (non-overlapping, backward-compatible):
  //   bits  0..7 : dispatch mode (0, 1, 2)
  //   bit   8    : WAFEX_SNAPSHOT_FLAG_TAIL_CHAINING (0x100)
  //   bit   9    : WAFEX_SNAPSHOT_FLAG_MEM32_TABLE32 (0x200)
  //   bit   10   : WAFEX_SNAPSHOT_FLAG_HOIST_FASTMEM (0x400)
  //   bits 16..23: WafexGuestIsa (0 = X86_64, 1 = Arm64)
  const uint32_t allowed_mask =
      WAFEX_SNAPSHOT_DISPATCH_MODE_MASK |
      WAFEX_SNAPSHOT_FLAG_TAIL_CHAINING |
      WAFEX_SNAPSHOT_FLAG_MEM32_TABLE32 |
      WAFEX_SNAPSHOT_FLAG_HOIST_FASTMEM |
      WAFEX_SNAPSHOT_FLAG_ELIDE_STRAIGHTLINE_BUDGET_CHECK |
      WAFEX_SNAPSHOT_FLAG_MULTIBLOCK |
      WAFEX_SNAPSHOT_FLAG_INLINE_TLB |
      WAFEX_SNAPSHOT_FLAG_COMPAT32 |
      WAFEX_SNAPSHOT_FLAG_SKIP_OPERATIONS |
      WAFEX_SNAPSHOT_FLAG_BRANCH_PAGE |
      (WAFEX_SNAPSHOT_ISA_MASK << WAFEX_SNAPSHOT_ISA_SHIFT);
  if ((r.dispatch & ~allowed_mask) != 0) return 2;
  const uint32_t isa = WafexSnapshotUnpackIsa(r.dispatch);
  const bool tail_chaining = (r.dispatch & WAFEX_SNAPSHOT_FLAG_TAIL_CHAINING) != 0;
  const bool mem32_table32 = (r.dispatch & WAFEX_SNAPSHOT_FLAG_MEM32_TABLE32) != 0;
  const bool hoist_fastmem = (r.dispatch & WAFEX_SNAPSHOT_FLAG_HOIST_FASTMEM) != 0;
  const bool elide_straightline_budget = (r.dispatch & WAFEX_SNAPSHOT_FLAG_ELIDE_STRAIGHTLINE_BUDGET_CHECK) != 0;
  const bool multiblock = (r.dispatch & WAFEX_SNAPSHOT_FLAG_MULTIBLOCK) != 0;
  const bool inline_tlb = (r.dispatch & WAFEX_SNAPSHOT_FLAG_INLINE_TLB) != 0;
  const bool compat32 = (r.dispatch & WAFEX_SNAPSHOT_FLAG_COMPAT32) != 0;
  const bool want_branch_page = (r.dispatch & WAFEX_SNAPSHOT_FLAG_BRANCH_PAGE) != 0;
  report_markers = true;
  report_operations = (r.dispatch & WAFEX_SNAPSHOT_FLAG_SKIP_OPERATIONS) == 0;
  const unsigned mode = WafexSnapshotUnpackDispatchMode(r.dispatch);
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
  if (cold_destination && (mode != 2 || isa != WafexGuestIsaX86_64 || compat32 ||
      ((cold_probe_active || cold_read_only) &&
       (multiblock || tail_chaining || want_branch_page || page2_staged)))) return 2;
#endif
  if ((isa != WafexGuestIsaX86_64 && isa != WafexGuestIsaArm64) ||
      mode > 2 || (compiler && dispatch != mode)) return 2;
  // Allow tail chaining on Mode 0 (direct flat) and Mode 2 (ExternalMM snapshot);
  // keep Mode 1 rejecting tail chaining (status 2).
  if (tail_chaining && mode == 1) return 2;
  // Hoisted FastMem imports apply only to Mode 2 ExternalMM (both mem64 and mem32).
  if (hoist_fastmem && mode != 2) return 2;
  // Inline FastMem TLB (0x2000) requires HoistFastMem (0x0400).
  if (inline_tlb && !hoist_fastmem) return 2;
  // Opt-in compat32 guest decode (0x4000): x86 guest only.
  if (compat32 && isa != WafexGuestIsaX86_64) return 2;
  // Acyclic DAG prolog elision is sound only when an outer dispatcher enforces
  // budget/poll between blocks (incompatible with tail chaining 0x0100 or multiblock 0x1000).
  if (elide_straightline_budget && (tail_chaining || multiblock)) return 2;
  // Opt-in upstream FEX Multiblock (0x1000): bounded to fetched slice, Mode 0/2 x86_64 only.
  if (multiblock && (mode == 1 || isa != WafexGuestIsaX86_64)) return 2;
  dispatch = mode;
  is_arm64_snapshot = (isa == WafexGuestIsaArm64);
  if (!r.length || r.length > sizeof r.bytes || !r.count || r.count > 256 || !r.pages ||
      r.pages > 262144 || r.pc >= (1ULL << 47)) return 2;
  if (isa == WafexGuestIsaArm64) {
    if ((r.pc & 3ULL) != 0 || (r.length & 3u) != 0 || r.length > 4096 - (r.pc & 4095)) return 2;
  } else if (r.length > 4096 - (r.pc & 4095) && (r.count != 1 || r.length > 15 || r.pc + r.length > (1ULL << 47))) {
    return 2;
  }
  need_page = false;
  need_branch_page = false;
  requested_branch_page = 0;
  last_used_page2_base = 0;
  last_page2_span = 0;
  branch_page_allowed = want_branch_page && multiblock && isa == WafexGuestIsaX86_64 && mode == 2 && r.count > 1;
  if (!branch_page_allowed) {
    page2_staged = false;
    page2_base = 0;
    page2_size = 0;
  }
  reads = 0;
  markers = 0;
  marker_batch_count = 0;
  marker_batch_rmw = false;
  marker_batch_active = marker_mode == kMarkerCountMode &&
      isa == WafexGuestIsaX86_64 && mode == 2u && !report_operations;
  set_isolated_rmw(false);
  set_isolated_split_store(false);
  set_snapshot_decoded_end(0);
  last_decoded_bytes = 0u;
  if (!compiler) compiler = std::make_unique<Wafex::GuestIR::GuestIRCompiler>();
  const auto guest_arch = isa == WafexGuestIsaArm64 ? FEXCore::GuestArch::Arm64 : FEXCore::GuestArch::X86_64;
  const auto addr_mode = mem32_table32
      ? Wafex::GuestIR::WasmAddressMode::Mem32Table32
      : Wafex::GuestIR::WasmAddressMode::Mem64Table64;
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
  // Default OFF (pre_ra_flags == 0). Pre-RA export runs only on cold-probe calls
  // (cold_destination != nullptr) so immediately following WafexCompileSnapshot
  // JIT fallbacks act as consumers of ColdProbeFallbackReuseSession.
  // Keep page_auth_flags strictly to page-authorization & frontend-decode security bits.
  // Backend options (multiblock, tail_chaining, inline_tlb, hoist_fastmem,
  // elide_straightline_budget, mem32_table32) and CIR-export-only cold_read_only
  // live in their own typed fields on ColdFrontendReuseKey so closed single-block
  // read-only probes can reuse the common frontend stage into multiblock+tail_chaining
  // JIT without erasing security or backend differences.
  const uint64_t page_auth_flags =
      (static_cast<uint64_t>(mode) << 1) |
      (compat32 ? 8ULL : 0ULL) |
      (page2_staged ? 16ULL : 0ULL);
  const bool run_prera_export = (cold_destination != nullptr) && ((pre_ra_flags & 1u) != 0u);
  bool use_warm = false;
#if defined(WAFEX_H3_REGION_MEMBERS) && defined(WAFEX_SNAPSHOT_COMPILER)
  use_warm = warm_request && aligned_region_origin && multiblock && mode == 2u &&
      !compat32 && isa == WafexGuestIsaX86_64 && !cold_destination && !in_batch_compile &&
      !page2_staged && !want_branch_page && !report_operations && r.count > 1 &&
      r.length <= 4096u - (r.pc & 4095u);
  if (use_warm) {
    warm_root = r.pc;
    warm_active = warm_request;
  }
#endif
  // Unseeded frontend IR cannot describe the additional entry points.
  const bool run_reuse_session = !use_warm && (pre_ra_flags & 2u) != 0u;
  pre_ra_reuse_session.SetStoreOnlyBudgetProofEligible(true);
  compiler->SetPreRACir3Mode({run_prera_export, false, cold_read_only, false});
  compiler->SetColdFrontendReuseSession(
      run_reuse_session ? &pre_ra_reuse_session : nullptr,
      pre_ra_session_id, pre_ra_code_page_epoch, page_auth_flags);
#endif
  const auto out = compiler->CompileRegion(guest_arch, r.bytes, r.length, r.pc,
                                          r.pc, r.count, false, r.pages, tail_chaining, {}, addr_mode, hoist_fastmem, elide_straightline_budget, multiblock, inline_tlb, compat32);
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
#if defined(WAFEX_H3_REGION_MEMBERS) && defined(WAFEX_SNAPSHOT_COMPILER)
  warm_active = 0;
#endif
  pre_ra_total_ra_runs += out.Telemetry.RARunCount;
  pre_ra_total_frontend_decodes += out.Telemetry.FrontendDecodeCount;
  if (out.Telemetry.ShortCircuitedBeforeRA) {
    ++pre_ra_export_hits;
  }
  if (!out.Telemetry.ShortCircuitedBeforeRA && !out.WasmModuleBytes.empty()) {
    ++pre_ra_total_lower_calls;
  }
  if (out.Telemetry.PreRAHookInvoked && !out.Telemetry.PreRAHookAccepted) {
    ++pre_ra_export_declines;
  }
#endif
  code = nullptr;
  size = 0;
  page2_staged = false;
  page2_base = 0;
  page2_size = 0;
  branch_page_allowed = false;
  if (need_page) {
    marker_batch_active = false;
    return 4;
  }
  if (need_branch_page) {
    marker_batch_active = false;
    return 5;
  }
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
  // Preserve NeedPage and branch-page retries above. Status 7 is reserved for
  // a probe that reached PostRA but could not export CIR3; it has no Wasm
  // result payload and must not be confused with a compilation error.
  if (cold_probe_active && cold_probe_declined) {
    marker_batch_active = false;
    send_decline(cold_decline_reason, cold_decline_reason_len,
                 cold_decline_op_name, cold_decline_op_name_len);
    return 7;
  }
#endif
  const auto& t = out.Telemetry;
  const bool need_x86_markers = isa == WafexGuestIsaX86_64 && memory_snapshot() && !multiblock;
  const bool missing_reads = isa == WafexGuestIsaX86_64 && !reads;
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
  if (cold_destination && !cold_destination->empty()) {
    const bool valid_stage = t.ShortCircuitedBeforeRA
        ? (!t.PostRA && t.PreTotalOps > 0u)
        : (t.PostRA && t.PostTotalOps > 0u);
    if (!out.Success || !out.WasmModuleBytes.empty() || !valid_stage ||
        !out.DecodedInstructions || (!multiblock && markers != out.DecodedInstructions) ||
        out.DecodedInstructions > r.count || !out.DecodedBytes || out.DecodedBytes > r.length || missing_reads) return 3;
    last_decoded_bytes = out.DecodedBytes;
    if (capture_cold_reason) {
      for (auto& c : post_ra_decline) c = 0;
      if (!t.ShortCircuitedBeforeRA) {
        copy_cold_identifier(post_ra_decline, 48u, out.PreRARejectReason.c_str(), true);
        copy_cold_identifier(post_ra_decline + 48u, 48u, out.PreRARejectOpName.c_str(), false);
      }
    }
    if (t.ShortCircuitedBeforeRA && !compat32 && !multiblock && !cold_probe_active &&
        isa == WafexGuestIsaX86_64 && !cold_read_only && (page_auth_flags & 16ULL) == 0u && mode == 2u) {
      cold_header_relocations = t.ColdHeaderRelocations;
      cold_expanded_header_relocations = t.ColdExpandedHeaderRelocations;
      cold_body_relocations = t.ColdBodyRelocations;
    }
    const uint32_t blk_cnt = t.ShortCircuitedBeforeRA ? t.PreBlockCount : t.PostBlockCount;
    const uint32_t op_cnt = t.ShortCircuitedBeforeRA ? t.PreTotalOps : t.PostTotalOps;
    send_result(cold_destination->data(), cold_destination->size(), out.DecodedInstructions,
                blk_cnt, op_cnt, reads);
    return 6;
  }
  if (t.ReusedFrontendIR) {
    if (!out.Success || !t.PostRA || !t.PostTotalOps || !out.DecodedInstructions ||
        out.DecodedInstructions > r.count || !out.DecodedBytes || out.DecodedBytes > r.length ||
        t.FrontendDecodeCount != 0u || t.RARunCount != 0u ||
        t.VerifiedSnapshotReads == 0u || t.VerifiedMarkerCount != out.DecodedInstructions ||
        markers != out.DecodedInstructions || out.WasmModuleBytes.empty()) {
      std::fprintf(stderr, "wafex: reuse_check_failed (%u insns, %u bytes, dec=%u, ra=%u, r=%u, m=%u/%u)\n",
                   out.DecodedInstructions, out.DecodedBytes,
                   t.FrontendDecodeCount, t.RARunCount,
                   t.VerifiedSnapshotReads, markers, t.VerifiedMarkerCount);
      marker_batch_active = false;
      return 3;
    }
    last_decoded_bytes = (out.DecodedBytes <= 0xffffu) ? out.DecodedBytes : 0u;
    marker_batch_active = false;
    send_result(out.WasmModuleBytes.data(), out.WasmModuleBytes.size(), out.DecodedInstructions,
                t.PostBlockCount, t.PostTotalOps, t.VerifiedSnapshotReads);
    return 0;
  }
#endif
  if (!out.Success || !t.PostRA || !t.PostTotalOps || !out.DecodedInstructions ||
      (need_x86_markers && markers != out.DecodedInstructions) ||
      (dispatch ? out.DecodedInstructions > r.count : out.DecodedInstructions != r.count) ||
      missing_reads || out.WasmModuleBytes.empty()) {
    const char* reason = !out.Error.empty() ? out.Error.c_str()
        : !out.Success ? "compile_failed"
        : !t.PostRA ? "not_post_ra"
        : !t.PostTotalOps ? "zero_post_ops"
        : !out.DecodedInstructions ? "zero_decoded"
        : (need_x86_markers && markers != out.DecodedInstructions) ? "marker_count_mismatch"
        : (dispatch ? out.DecodedInstructions > r.count : out.DecodedInstructions != r.count) ? "decoded_count_mismatch"
        : missing_reads ? "zero_reads"
        : "empty_wasm";
    std::fprintf(stderr, "wafex: %s (%u instructions, %u markers, %u reads)\n",
                 reason, out.DecodedInstructions, markers, reads);
    marker_batch_active = false;
    return 3;
  }
  last_decoded_bytes = (out.Success && out.DecodedBytes > 0u &&
                        out.DecodedBytes <= r.length &&
                        out.DecodedBytes <= 0xffffu)
                           ? out.DecodedBytes
                           : 0u;
  if (marker_batch_active && marker_batch_count) {
    if (marker_batch_count > 256u) __builtin_trap();
    report_marker(marker_batch_count, marker_batch_rmw ? 1u : 0u);
  }
  marker_batch_active = false;
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
  if (cold_destination && !out.PreRARejectReason.empty()) {
    const uint32_t rlen = static_cast<uint32_t>(
        out.PreRARejectReason.size() < 47u ? out.PreRARejectReason.size() : 47u);
    const uint32_t olen = static_cast<uint32_t>(
        out.PreRARejectOpName.size() < 47u ? out.PreRARejectOpName.size() : 47u);
    send_decline(out.PreRARejectReason.data(), rlen,
                 out.PreRARejectOpName.data(), olen);
  }
#endif
#if defined(WAFEX_H3_REGION_MEMBERS) && defined(WAFEX_SNAPSHOT_COMPILER)
  last_region_members = out.RegionMemberOffsets;
#endif
  send_result(out.WasmModuleBytes.data(), out.WasmModuleBytes.size(), out.DecodedInstructions,
              t.PostBlockCount, t.PostTotalOps, reads);
  return 0;
}

#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
// Trial only: the caller supplies immutable single-page fixtures with no TF.
// This is not an authorization interface for executing arbitrary Linux pages.
static int run_cold_snapshot(bool ProbeOnly, bool ReadOnly) {
  if (cold_destination) return 2;
  std::vector<uint8_t> bytes;
  cold_destination = &bytes;
  cold_probe_active = ProbeOnly;
  cold_read_only = ReadOnly;
  cold_probe_declined = false;
  cold_decline_reason[0] = '\0';
  cold_decline_op_name[0] = '\0';
  cold_decline_reason_len = 0u;
  cold_decline_op_name_len = 0u;
  struct ResetColdSnapshotState {
    ~ResetColdSnapshotState() {
      cold_probe_active = false;
      cold_read_only = false;
      cold_probe_declined = false;
      cold_destination = nullptr;
      cold_decline_reason[0] = '\0';
      cold_decline_op_name[0] = '\0';
      cold_decline_reason_len = 0u;
      cold_decline_op_name_len = 0u;
    }
  };
  [[maybe_unused]] ResetColdSnapshotState Reset;
  const int status = compile_request(0u);
  return status;
}
extern "C" __attribute__((export_name("WafexTryColdSnapshot"))) int try_cold_snapshot() {
  return run_cold_snapshot(false, false);
}
extern "C" __attribute__((export_name("WafexProbeColdSnapshot"))) int probe_cold_snapshot() {
  return run_cold_snapshot(true, false);
}
extern "C" __attribute__((export_name("WafexProbeReadOnlyColdSnapshot"))) int probe_read_only_cold_snapshot() {
  return run_cold_snapshot(true, true);
}
extern "C" __attribute__((export_name("WafexPreRAColdControl")))
uint64_t pre_ra_cold_control(uint32_t op, uint64_t arg) {
  switch (op) {
  case 0u:
    return pre_ra_flags;
  case 1u:
    pre_ra_flags = static_cast<uint32_t>(arg & 3u);
    pre_ra_reuse_session.SetStoreOnlyBudgetProofEligible(true);
    if ((pre_ra_flags & 2u) == 0u) {
      (void)pre_ra_reuse_session.InvalidateAll();
    }
    if (compiler) {
      compiler->SetPreRACir3Mode({false, false, false, false});
      compiler->SetColdFrontendReuseSession(
          ((pre_ra_flags & 2u) != 0u) ? &pre_ra_reuse_session : nullptr,
          pre_ra_session_id, pre_ra_code_page_epoch, 0u);
    }
    return pre_ra_flags;
  case 2u:
    pre_ra_export_hits = 0u;
    pre_ra_export_declines = 0u;
    pre_ra_total_ra_runs = 0u;
    pre_ra_total_frontend_decodes = 0u;
    pre_ra_total_lower_calls = 0u;
    early_prefix_count = 0u;
    cold_header_relocations = 0u;
    cold_expanded_header_relocations = 0u;
    cold_body_relocations = {};
    (void)pre_ra_reuse_session.InvalidateAll();
    pre_ra_stats_base = pre_ra_reuse_session.SessionStats();
    return 0u;
  case 3u:
    return pre_ra_reuse_session.InvalidateByPageRange(arg & ~4095ULL, 4096ULL);
  case 4u:
    portable_jit = arg == 1u;
    portable_candidate = false;
    return portable_jit;
  case 5u:
    return portable_candidate;
#if defined(WAFEX_H3_REGION_MEMBERS) && defined(WAFEX_SNAPSHOT_COMPILER)
  // CI-only region-entry metadata. 14 is a capability/version probe;
  // 13 takes a zero-based index and returns UINT64_MAX when out of range.
  case 12u: return last_region_members.size();
  case 13u: return arg < last_region_members.size() ? last_region_members[static_cast<size_t>(arg)] : UINT64_MAX;
  case 14u: return 0x524d0001ULL;
  case 15u:
    pin_fixed_regions = arg == 1u;
    return pin_fixed_regions;
  // 16: host asserts all bindings preserve the root's page offset.
  // 17: last compile produced the separately certified wafex.ap form.
  case 16u:
    aligned_region_origin = arg == 1u;
    portable_candidate = false;
    aligned_region_candidate = false;
    return aligned_region_origin;
  case 17u:
    return aligned_region_candidate;
  case 40u: return 0x574d0001u;
  case 41u:
    warm_pending = arg;
    return warm_pending;
  case 42u: return warm_queried;
  case 43u: return warm_added;
#endif
  case 10u:
    return binding_outcome;
  case 11u:
    // Runtime has a reauthorized two-page input and keys the complete
    // 15-byte request. This does not enable segmented branch-page input.
    portable_candidate = false;
    frame_boundary = arg == 1u;
    return frame_boundary;
  case 6u:
    portable_cold_jit = arg == 1u;
    portable_candidate = false;
    return portable_cold_jit;
  case 7u:
    capture_cold_reason = arg == 1u;
    return capture_cold_reason;
  case 9u:
    early_cold_prefix = arg == 1u;
    return early_cold_prefix;
  case 8u:
    // Caller certifies that dispatch and every linked JIT source publish
    // the target State.rip before run(); foreign sources must dispatch.
    frame_entry_pc = arg == 1u;
    portable_candidate = false;
    return frame_entry_pc;
  default:
    return 0u;
  }
}
extern "C" __attribute__((export_name("WafexPreRAColdStats")))
uint64_t pre_ra_cold_stats(uint32_t metric) {
  const auto& cur = pre_ra_reuse_session.SessionStats();
  switch (metric) {
  case 0u: return pre_ra_export_hits;
  case 1u: return pre_ra_export_declines;
  case 2u: return pre_ra_total_ra_runs;
  case 3u: return pre_ra_total_frontend_decodes;
  case 4u: return cur.ProducerStores - pre_ra_stats_base.ProducerStores;
  case 5u: return cur.ConsumerHits - pre_ra_stats_base.ConsumerHits;
  case 6u: return cur.ConsumerRejects - pre_ra_stats_base.ConsumerRejects;
  case 7u: return cur.Invalidations - pre_ra_stats_base.Invalidations;
  case 8u: return cur.ProducerSkippedIneligible - pre_ra_stats_base.ProducerSkippedIneligible;
  case 9u: return pre_ra_total_lower_calls;
  case 10u: return cold_header_relocations;
  // Separate expanded proof: mask, count, then (width << 32) | byte offset.
  case 11u: return cold_expanded_header_relocations;
  case 12u: return cold_body_relocations.Count;
  case 140u: return early_prefix_count;
  default: {
    if (capture_cold_reason && metric >= 128u && metric < 140u) {
      uint64_t word = 0;
      const uint32_t offset = (metric - 128u) * 8u;
      for (unsigned i = 0; i < 8; ++i)
        word |= uint64_t{static_cast<uint8_t>(post_ra_decline[offset + i])} << (8u * i);
      return word;
    }
    const uint32_t index = metric - 13u;
    if (index >= cold_body_relocations.Count) return 0u;
    const auto& fixup = cold_body_relocations.Entries[index];
    return (uint64_t{fixup.Width} << 32) | uint64_t{fixup.Offset};
  }
  }
}
#endif

extern "C" __attribute__((export_name("WafexGetLastDecodedBytes")))
uint32_t get_last_decoded_bytes() {
  return last_decoded_bytes;
}

struct BatchRegionEntry {
  uint64_t entry_pc;
  uint32_t max_instructions;
  uint32_t flags; // bit 0: is_return_target
};
struct BatchRequest {
  uint64_t page_pc;
  uint32_t page_length;
  uint32_t pages;
  uint32_t dispatch;
  uint32_t region_count;
  BatchRegionEntry regions[8];
  uint8_t bytes[4096];
};
__attribute__((import_module("pilot"), import_name("batch_request")))
extern "C" void receive_batch(BatchRequest*);
__attribute__((import_module("pilot"), import_name("batch_result")))
extern "C" void send_batch_result(const void*, size_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const uint32_t*, uint32_t);

static void batch_before_region(uint64_t entry_pc) {
  reset_snapshot_markers();
  set_snapshot_marker_base(entry_pc);
}

extern "C" __attribute__((export_name("WafexCompileRegionBatch"))) int compile_region_batch() {
#if defined(WAFEX_H3_REGION_MEMBERS) && defined(WAFEX_SNAPSHOT_COMPILER)
  last_region_members.clear();
#endif
  BatchRequest r {};
  receive_batch(&r);
  const uint32_t allowed_mask =
      WAFEX_SNAPSHOT_DISPATCH_MODE_MASK |
      WAFEX_SNAPSHOT_FLAG_TAIL_CHAINING |
      WAFEX_SNAPSHOT_FLAG_MEM32_TABLE32 |
      WAFEX_SNAPSHOT_FLAG_HOIST_FASTMEM |
      WAFEX_SNAPSHOT_FLAG_ELIDE_STRAIGHTLINE_BUDGET_CHECK |
      WAFEX_SNAPSHOT_FLAG_MULTIBLOCK |
      WAFEX_SNAPSHOT_FLAG_INLINE_TLB |
      WAFEX_SNAPSHOT_FLAG_COMPAT32 |
      WAFEX_SNAPSHOT_FLAG_SKIP_OPERATIONS |
      (WAFEX_SNAPSHOT_ISA_MASK << WAFEX_SNAPSHOT_ISA_SHIFT);
  if ((r.dispatch & ~allowed_mask) != 0) return 2;
  const uint32_t isa = WafexSnapshotUnpackIsa(r.dispatch);
  const unsigned mode = WafexSnapshotUnpackDispatchMode(r.dispatch);
  const bool tail_chaining = (r.dispatch & WAFEX_SNAPSHOT_FLAG_TAIL_CHAINING) != 0;
  const bool mem32_table32 = (r.dispatch & WAFEX_SNAPSHOT_FLAG_MEM32_TABLE32) != 0;
  const bool hoist_fastmem = (r.dispatch & WAFEX_SNAPSHOT_FLAG_HOIST_FASTMEM) != 0;
  const bool elide_straightline_budget = (r.dispatch & WAFEX_SNAPSHOT_FLAG_ELIDE_STRAIGHTLINE_BUDGET_CHECK) != 0;
  const bool multiblock = (r.dispatch & WAFEX_SNAPSHOT_FLAG_MULTIBLOCK) != 0;
  const bool inline_tlb = (r.dispatch & WAFEX_SNAPSHOT_FLAG_INLINE_TLB) != 0;
  const bool compat32 = (r.dispatch & WAFEX_SNAPSHOT_FLAG_COMPAT32) != 0;
  if (isa != WafexGuestIsaX86_64 || mode != 2 || (compiler && dispatch != mode)) return 2;
  if (inline_tlb && !hoist_fastmem) return 2;
  if (elide_straightline_budget && (tail_chaining || multiblock)) return 2;
  if (!r.page_length || r.page_length > sizeof r.bytes ||
      r.page_length > 4096 - (r.page_pc & 4095) ||
      !r.pages || r.pages > 262144 || r.page_pc >= (1ULL << 47)) return 2;
  if (!r.region_count || r.region_count > 8) return 2;

  Wafex::GuestIR::GuestRegionSpec specs[8] {};
  for (uint32_t i = 0; i < r.region_count; ++i) {
    const auto& e = r.regions[i];
    if (e.entry_pc < r.page_pc || e.entry_pc >= r.page_pc + r.page_length ||
        !e.max_instructions || e.max_instructions > 256) return 2;
    for (uint32_t j = 0; j < i; ++j) {
      if (r.regions[j].entry_pc == e.entry_pc) return 2;
    }
    specs[i].Code = r.bytes;
    specs[i].CodeSize = r.page_length;
    specs[i].BasePC = r.page_pc;
    specs[i].EntryPC = e.entry_pc;
    specs[i].MaxInstructions = e.max_instructions;
    specs[i].IsReturnTarget = (e.flags & 1u) != 0;
  }

  dispatch = mode;
  is_arm64_snapshot = false;
  report_markers = false;
  report_operations = false;
  need_page = false;
  need_branch_page = false;
  requested_branch_page = 0;
  last_used_page2_base = 0;
  last_page2_span = 0;
  branch_page_allowed = false;
  page2_staged = false;
  page2_base = 0;
  page2_size = 0;
  last_decoded_bytes = 0u;
  reads = 0;
  if (!bind_snapshot(r.page_pc, r.bytes, r.page_length)) return 2;
  in_batch_compile = true;
  if (!compiler) compiler = std::make_unique<Wafex::GuestIR::GuestIRCompiler>();
  const auto addr_mode = mem32_table32
      ? Wafex::GuestIR::WasmAddressMode::Mem32Table32
      : Wafex::GuestIR::WasmAddressMode::Mem64Table64;
  const auto out = compiler->CompileBatchRegionsExternalMM(
      FEXCore::GuestArch::X86_64,
      std::span<const Wafex::GuestIR::GuestRegionSpec>(specs, r.region_count),
      r.pages,
      tail_chaining,
      /*EnableDirectModuleCalls=*/true,
      addr_mode,
      hoist_fastmem,
      elide_straightline_budget,
      multiblock,
      inline_tlb,
      compat32,
      batch_before_region);
  in_batch_compile = false;
  code = nullptr;
  size = 0;
  report_markers = true;
  if (need_page) return 4;
  if (!out.Success || out.WasmModuleBytes.empty() || out.RegionCount != r.region_count) {
    std::fprintf(stderr, "wafex-batch: %s (regions=%u)\n",
                 out.Error.empty() ? "compile_failed" : out.Error.c_str(), out.RegionCount);
    return 3;
  }
  uint32_t meta[8 * 4] {};
  for (uint32_t i = 0; i < out.RegionCount; ++i) {
    const uint64_t epc = specs[i].EntryPC;
    meta[i * 4 + 0] = static_cast<uint32_t>(epc & 0xffffffffULL);
    meta[i * 4 + 1] = static_cast<uint32_t>(epc >> 32);
    meta[i * 4 + 2] = out.DecodedInstructions[i];
    meta[i * 4 + 3] = out.DecodedBytes[i];
  }
  send_batch_result(out.WasmModuleBytes.data(), out.WasmModuleBytes.size(),
                    out.RegionCount, out.DirectTargetCount, out.DirectReturnTargetCount,
                    out.ImportCount, out.FirstRegionFuncIndex, meta, reads);
  return 0;
}

extern "C" __attribute__((export_name("WafexCloseCompiler"))) void close_compiler() {
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
  (void)pre_ra_reuse_session.InvalidateAll();
#endif
  compiler.reset();
}

int main() {
  const int status = compile_request(0u);
  close_compiler();
  return status;
}
