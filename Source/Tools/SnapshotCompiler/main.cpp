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
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(page2_buf));
  case 2u: return last_used_page2_base;
  case 3u: return last_page2_span;
  case 4u:
    page2_staged = false;
    page2_base = 0;
    page2_size = 0;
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
static uint64_t h1_w306_skipped_double_compile = 0u;
static uint64_t h1_w306_try_calls = 0u;
static uint64_t h1_w306_try_batch_calls = 0u;
static uint64_t h1_w306_batch_declines = 0u;
static uint64_t h1_w306_decl_scan = 0u;
void snapshot_inc_h1_w306_skipped_double_compile() {
  ++h1_w306_skipped_double_compile;
}
void snapshot_record_h1_w306_attempt(uint32_t kind) {
  if (kind == 0u) ++h1_w306_try_calls;
  else if (kind == 1u) ++h1_w306_try_batch_calls;
  else if (kind == 2u) ++h1_w306_batch_declines;
  else if (kind == 3u) ++h1_w306_decl_scan;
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
static uint64_t pre_ra_export_hits = 0u;
static uint64_t pre_ra_export_declines = 0u;
static uint64_t pre_ra_total_ra_runs = 0u;
static uint64_t pre_ra_total_frontend_decodes = 0u;
static uint64_t pre_ra_cold_ir_gen = 0u;
static uint64_t pre_ra_cold_ir_cache_hits = 0u;
static uint64_t pre_ra_wasm_module_emit_count = 0u;
static uint64_t pre_ra_session_id = 1u;
static std::unique_ptr<Wafex::GuestIR::ColdProbeFallbackReuseSession> pre_ra_reuse_session_ptr;
static Wafex::GuestIR::ColdProbeFallbackReuseSession& get_pre_ra_reuse_session() {
  if (!pre_ra_reuse_session_ptr) {
    pre_ra_reuse_session_ptr = std::make_unique<Wafex::GuestIR::ColdProbeFallbackReuseSession>();
  }
  return *pre_ra_reuse_session_ptr;
}
static Wafex::GuestIR::ColdProbeFallbackStats pre_ra_stats_base {};
struct ColdIRCacheEntry {
  uint64_t EntryPC {0};
  uint32_t DecodedBytes {0};
  uint64_t CodePageEpoch {0};
  uint64_t PageAuthFlags {0};
  uint32_t MaxInstructions {0};
  uint32_t Isa {0};
  uint32_t AddrMode {0};
  uint32_t Mode {0};
  bool ReadOnly {false};
  bool Compat32 {false};
  uint32_t DecodedInsns {0};
  uint32_t BlockCount {0};
  uint32_t OpCount {0};
  uint32_t VerifiedReads {0};
  bool IsolatedRmw {false};
  std::vector<uint32_t> MarkerOffsets;
  std::vector<uint8_t> GuestBytes;
  std::vector<uint8_t> Cir3Bytes;
  uint64_t LastUse {0};
};
static constexpr size_t kMaxColdIRCacheEntries = 512u;
static constexpr size_t kMaxColdIRCacheBytes = 4u * 1024u * 1024u;
static std::vector<ColdIRCacheEntry> pre_ra_cir3_cache;
static size_t pre_ra_cir3_cache_bytes = 0u;
static uint64_t pre_ra_cir3_cache_clock = 0u;
static void clear_cir3_cache() {
  pre_ra_cir3_cache.clear();
  pre_ra_cir3_cache_bytes = 0u;
}
static size_t invalidate_cir3_cache_page(uint64_t page_base) {
  const uint64_t page_end = (page_base <= UINT64_MAX - 4096ULL) ? (page_base + 4096ULL) : UINT64_MAX;
  size_t removed = 0u;
  size_t write = 0u;
  for (size_t i = 0; i < pre_ra_cir3_cache.size(); ++i) {
    auto& e = pre_ra_cir3_cache[i];
    const uint64_t end = (e.EntryPC <= UINT64_MAX - e.DecodedBytes)
        ? (e.EntryPC + e.DecodedBytes) : UINT64_MAX;
    if (e.EntryPC < page_end && end > page_base) {
      const size_t entry_bytes = e.GuestBytes.size() + e.Cir3Bytes.size();
      if (pre_ra_cir3_cache_bytes >= entry_bytes) {
        pre_ra_cir3_cache_bytes -= entry_bytes;
      } else {
        pre_ra_cir3_cache_bytes = 0u;
      }
      ++removed;
    } else {
      if (write != i) {
        pre_ra_cir3_cache[write] = std::move(e);
      }
      ++write;
    }
  }
  pre_ra_cir3_cache.resize(write);
  return removed;
}
static const ColdIRCacheEntry* lookup_cir3_cache(
    uint64_t pc, const uint8_t* bytes, size_t length,
    uint64_t epoch, uint64_t page_auth, uint32_t max_insns,
    uint32_t isa, uint32_t addr_mode, uint32_t mode,
    bool read_only, bool compat32) {
  for (auto& e : pre_ra_cir3_cache) {
    if (e.EntryPC == pc && e.CodePageEpoch == epoch && e.PageAuthFlags == page_auth &&
        e.MaxInstructions == max_insns && e.Isa == isa && e.AddrMode == addr_mode &&
        e.Mode == mode && e.ReadOnly == read_only && e.Compat32 == compat32 &&
        e.DecodedBytes > 0u && length >= e.DecodedBytes &&
        std::memcmp(bytes, e.GuestBytes.data(), e.DecodedBytes) == 0) {
      e.LastUse = ++pre_ra_cir3_cache_clock;
      return &e;
    }
  }
  return nullptr;
}
static void store_cir3_cache(ColdIRCacheEntry entry) {
  const size_t entry_bytes = entry.GuestBytes.size() + entry.Cir3Bytes.size();
  if (entry_bytes == 0u || entry_bytes > kMaxColdIRCacheBytes) {
    return;
  }
  entry.LastUse = ++pre_ra_cir3_cache_clock;
  for (auto& e : pre_ra_cir3_cache) {
    if (e.EntryPC == entry.EntryPC && e.CodePageEpoch == entry.CodePageEpoch &&
        e.PageAuthFlags == entry.PageAuthFlags && e.MaxInstructions == entry.MaxInstructions &&
        e.Isa == entry.Isa && e.AddrMode == entry.AddrMode && e.Mode == entry.Mode &&
        e.ReadOnly == entry.ReadOnly && e.Compat32 == entry.Compat32) {
      const size_t old_bytes = e.GuestBytes.size() + e.Cir3Bytes.size();
      pre_ra_cir3_cache_bytes = (pre_ra_cir3_cache_bytes >= old_bytes)
          ? (pre_ra_cir3_cache_bytes - old_bytes) : 0u;
      e = std::move(entry);
      pre_ra_cir3_cache_bytes += entry_bytes;
      return;
    }
  }
  while (!pre_ra_cir3_cache.empty() &&
         (pre_ra_cir3_cache.size() >= kMaxColdIRCacheEntries ||
          pre_ra_cir3_cache_bytes + entry_bytes > kMaxColdIRCacheBytes)) {
    size_t victim = 0u;
    for (size_t i = 1; i < pre_ra_cir3_cache.size(); ++i) {
      if (pre_ra_cir3_cache[i].LastUse < pre_ra_cir3_cache[victim].LastUse) {
        victim = i;
      }
    }
    const size_t v_bytes = pre_ra_cir3_cache[victim].GuestBytes.size() +
                           pre_ra_cir3_cache[victim].Cir3Bytes.size();
    pre_ra_cir3_cache_bytes = (pre_ra_cir3_cache_bytes >= v_bytes)
        ? (pre_ra_cir3_cache_bytes - v_bytes) : 0u;
    pre_ra_cir3_cache[victim] = std::move(pre_ra_cir3_cache.back());
    pre_ra_cir3_cache.pop_back();
  }
  pre_ra_cir3_cache_bytes += entry_bytes;
  pre_ra_cir3_cache.push_back(std::move(entry));
}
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
      multiblock || tail_chaining || want_branch_page || page2_staged)) return 2;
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
  const bool run_reuse_session = (pre_ra_flags & 2u) != 0u;
  const bool run_inner_cir_cache = (pre_ra_flags & 4u) != 0u;
  const bool run_exact_jit_capture = (pre_ra_flags & 8u) != 0u;
  const bool run_diff_pc_reuse = (pre_ra_flags & 16u) != 0u;
  if (run_prera_export && run_inner_cir_cache && !page2_staged) {
    if (const auto* cached = lookup_cir3_cache(
            r.pc, r.bytes, r.length, pre_ra_code_page_epoch, page_auth_flags,
            r.count, isa, static_cast<uint32_t>(addr_mode), mode, cold_read_only, compat32)) {
      ++pre_ra_export_hits;
      ++pre_ra_cold_ir_cache_hits;
      last_decoded_bytes = (cached->DecodedBytes <= 0xffffu) ? cached->DecodedBytes : 0u;
      code = nullptr;
      size = 0;
      page2_staged = false;
      page2_base = 0;
      page2_size = 0;
      branch_page_allowed = false;
      if (report_markers) {
        if (marker_batch_active) {
          if (cached->DecodedInsns > 256u) __builtin_trap();
          report_marker(cached->DecodedInsns, cached->IsolatedRmw ? 1u : 0u);
        } else {
          for (uint32_t off : cached->MarkerOffsets) {
            report_marker(off, cached->IsolatedRmw ? 1u : 0u);
          }
        }
      }
      marker_batch_active = false;
      send_result(cached->Cir3Bytes.data(), cached->Cir3Bytes.size(),
                  cached->DecodedInsns, cached->BlockCount, cached->OpCount,
                  cached->VerifiedReads);
      return 6;
    }
  }
  get_pre_ra_reuse_session().SetStoreOnlyBudgetProofEligible(true);
  compiler->SetPreRACir3Mode({run_prera_export, false, cold_read_only, false});
  compiler->SetColdFrontendReuseSession(
      run_reuse_session ? &get_pre_ra_reuse_session() : nullptr,
      pre_ra_session_id, pre_ra_code_page_epoch, page_auth_flags,
      run_exact_jit_capture,
      run_diff_pc_reuse);
  compiler->SetColdFrontendReuseReadOnlyConsumer((pre_ra_flags & 32u) != 0u);
  compiler->SetColdFrontendReuseInSpanInlinedCall((pre_ra_flags & 64u) != 0u);
#endif
  const auto out = compiler->CompileRegion(guest_arch, r.bytes, r.length, r.pc,
                                          r.pc, r.count, false, r.pages, tail_chaining, {}, addr_mode, hoist_fastmem, elide_straightline_budget, multiblock, inline_tlb, compat32);
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
  pre_ra_total_ra_runs += out.Telemetry.RARunCount;
  pre_ra_total_frontend_decodes += out.Telemetry.FrontendDecodeCount;
  if (out.Telemetry.ShortCircuitedBeforeRA) {
    ++pre_ra_export_hits;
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
        !out.DecodedInstructions || markers != out.DecodedInstructions ||
        out.DecodedInstructions > r.count || !out.DecodedBytes || out.DecodedBytes > r.length || missing_reads) return 3;
    last_decoded_bytes = out.DecodedBytes;
    const uint32_t blk_cnt = t.ShortCircuitedBeforeRA ? t.PreBlockCount : t.PostBlockCount;
    const uint32_t op_cnt = t.ShortCircuitedBeforeRA ? t.PreTotalOps : t.PostTotalOps;
    if (t.ShortCircuitedBeforeRA) {
      ++pre_ra_cold_ir_gen;
      if (run_inner_cir_cache && !page2_staged && out.DecodedBytes > 0u &&
          out.DecodedBytes <= r.length && markers == out.DecodedInstructions) {
        ColdIRCacheEntry entry {};
        entry.EntryPC = r.pc;
        entry.DecodedBytes = out.DecodedBytes;
        entry.CodePageEpoch = pre_ra_code_page_epoch;
        entry.PageAuthFlags = page_auth_flags;
        entry.MaxInstructions = r.count;
        entry.Isa = isa;
        entry.AddrMode = static_cast<uint32_t>(addr_mode);
        entry.Mode = mode;
        entry.ReadOnly = cold_read_only;
        entry.Compat32 = compat32;
        entry.DecodedInsns = out.DecodedInstructions;
        entry.BlockCount = blk_cnt;
        entry.OpCount = op_cnt;
        entry.VerifiedReads = reads;
        entry.IsolatedRmw = rmw;
        entry.MarkerOffsets.assign(offsets, offsets + markers);
        entry.GuestBytes.assign(r.bytes, r.bytes + out.DecodedBytes);
        entry.Cir3Bytes.assign(cold_destination->begin(), cold_destination->end());
        store_cir3_cache(std::move(entry));
      }
    }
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
    ++pre_ra_wasm_module_emit_count;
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
  ++pre_ra_wasm_module_emit_count;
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
    // Bitmask: 0x01=Pre-RA cold export, 0x02=cold-decline->JIT reuse,
    //          0x04=opt-in inner CIR3/CIR4 payload cache,
    //          0x08=opt-in same-PC MultiBlockJIT exact-frontend capture,
    //          0x10=opt-in different-PC MultiBlockJIT frontend IR reuse,
    //          0x20=opt-in readOnlyConsumer (lookup/reuse without Store on miss),
    //          0x40=opt-in AllowInSpanInlinedCall (Z3 W468).
    pre_ra_flags = static_cast<uint32_t>(arg & 127u);
    get_pre_ra_reuse_session().SetStoreOnlyBudgetProofEligible(true);
    if ((pre_ra_flags & 2u) == 0u) {
      (void)get_pre_ra_reuse_session().InvalidateAll();
    }
    if ((pre_ra_flags & 4u) == 0u) {
      clear_cir3_cache();
    }
    if (compiler) {
      compiler->SetPreRACir3Mode({false, false, false, false});
      compiler->SetColdFrontendReuseSession(
          ((pre_ra_flags & 2u) != 0u) ? &get_pre_ra_reuse_session() : nullptr,
          pre_ra_session_id, pre_ra_code_page_epoch, 0u,
          (pre_ra_flags & 8u) != 0u,
          (pre_ra_flags & 16u) != 0u);
      compiler->SetColdFrontendReuseReadOnlyConsumer((pre_ra_flags & 32u) != 0u);
  compiler->SetColdFrontendReuseInSpanInlinedCall((pre_ra_flags & 64u) != 0u);
    }
    return pre_ra_flags;
  case 2u:
    pre_ra_export_hits = 0u;
    pre_ra_export_declines = 0u;
    pre_ra_total_ra_runs = 0u;
    pre_ra_total_frontend_decodes = 0u;
    pre_ra_cold_ir_gen = 0u;
    pre_ra_cold_ir_cache_hits = 0u;
    pre_ra_wasm_module_emit_count = 0u;
    h1_w306_skipped_double_compile = 0u;
    h1_w306_try_calls = 0u;
    h1_w306_try_batch_calls = 0u;
    h1_w306_batch_declines = 0u;
    h1_w306_decl_scan = 0u;
    clear_cir3_cache();
    (void)get_pre_ra_reuse_session().InvalidateAll();
    pre_ra_stats_base = get_pre_ra_reuse_session().SessionStats();
    return 0u;
  case 3u:
    invalidate_cir3_cache_page(arg & ~4095ULL);
    return get_pre_ra_reuse_session().InvalidateByPageRange(arg & ~4095ULL, 4096ULL);
  case 4u:
    get_pre_ra_reuse_session().SetHotDecodedCapacity(static_cast<size_t>(arg));
    return get_pre_ra_reuse_session().GetHotDecodedCapacity();
  case 5u: {
    const size_t new_cap = (arg > 0u && arg <= 16384u)
        ? static_cast<size_t>(arg)
        : Wafex::GuestIR::ColdFrontendReuseCache::kDefaultMaxEntries;
    const bool keep_lz = get_pre_ra_reuse_session().IsInMemoryLZEnabled();
    const size_t keep_hot = get_pre_ra_reuse_session().GetHotDecodedCapacity();
    clear_cir3_cache();
    pre_ra_reuse_session_ptr =
        std::make_unique<Wafex::GuestIR::ColdProbeFallbackReuseSession>(new_cap);
    get_pre_ra_reuse_session().SetStoreOnlyBudgetProofEligible(true);
    get_pre_ra_reuse_session().SetEnableInMemoryLZ(keep_lz);
    get_pre_ra_reuse_session().SetHotDecodedCapacity(keep_hot);
    pre_ra_stats_base = get_pre_ra_reuse_session().SessionStats();
    if (compiler) {
      compiler->SetColdFrontendReuseSession(
          ((pre_ra_flags & 2u) != 0u) ? &get_pre_ra_reuse_session() : nullptr,
          pre_ra_session_id, pre_ra_code_page_epoch, 0u,
          (pre_ra_flags & 8u) != 0u,
          (pre_ra_flags & 16u) != 0u);
      compiler->SetColdFrontendReuseReadOnlyConsumer((pre_ra_flags & 32u) != 0u);
  compiler->SetColdFrontendReuseInSpanInlinedCall((pre_ra_flags & 64u) != 0u);
    }
    return get_pre_ra_reuse_session().Capacity();
  }
  case 6u: {
    using WireMode = Wafex::GuestIR::ColdProbeFallbackReuseSession::ExportWireMode;
    WireMode wm = WireMode::MaxRatio;
    if (arg == 1u) {
      wm = WireMode::FastLZ;
    } else if (arg == 2u) {
      wm = WireMode::HuffmanOnly;
    } else if (arg == 3u) {
      wm = WireMode::RawFast;
    } else if (arg != 0u) {
      return UINT64_MAX;
    }
    get_pre_ra_reuse_session().SetExportWireMode(wm);
    return static_cast<uint64_t>(get_pre_ra_reuse_session().GetExportWireMode());
  }
  default:
    return 0u;
  }
}
extern "C" __attribute__((export_name("WafexPreRAColdStats")))
uint64_t pre_ra_cold_stats(uint32_t metric) {
  const auto& cur = get_pre_ra_reuse_session().SessionStats();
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
  case 9u: return pre_ra_cold_ir_cache_hits;
  case 10u: return cur.ExactRepeatableHits - pre_ra_stats_base.ExactRepeatableHits;
  case 11u: return pre_ra_wasm_module_emit_count;
  case 12u: return pre_ra_cold_ir_gen;
  case 13u: return cur.ImmediateHandoffHits - pre_ra_stats_base.ImmediateHandoffHits;
  case 14u: return cur.DiffPCHits - pre_ra_stats_base.DiffPCHits;
  case 15u: return cur.DiffPCRejects - pre_ra_stats_base.DiffPCRejects;
  case 16u: return cur.DiffPCPageCrossRejects - pre_ra_stats_base.DiffPCPageCrossRejects;
  case 17u: return get_pre_ra_reuse_session().TotalStorageBytes();
  case 18u:
  case 19u:
  case 20u:
  case 21u: {
    size_t hot_entries = 0u, hot_bytes = 0u, hot_hits = 0u, hot_misses = 0u;
    get_pre_ra_reuse_session().GetHotTierStats(hot_entries, hot_bytes, hot_hits, hot_misses);
    if (metric == 18u) return hot_entries;
    if (metric == 19u) return hot_bytes;
    if (metric == 20u) return hot_hits;
    return hot_misses;
  }
  case 22u: return h1_w306_skipped_double_compile;
  case 23u: return get_pre_ra_reuse_session().GetCurrentInsertSeq();
  case 24u: return h1_w306_try_calls;
  case 25u: return h1_w306_try_batch_calls;
  case 26u: return h1_w306_batch_declines;
  case 27u: return h1_w306_decl_scan;
  case 28u: {
    const auto r = get_pre_ra_reuse_session().GetReuseVsInstallSummary();
    const uint64_t base_attempts =
        pre_ra_stats_base.ConsumerHits + pre_ra_stats_base.DiffPCHits +
        pre_ra_stats_base.ConsumerMisses + pre_ra_stats_base.ConsumerRejects +
        pre_ra_stats_base.DiffPCMisses + pre_ra_stats_base.DiffPCRejects;
    return r.LookupAttempts - base_attempts;
  }
  case 29u: {
    const auto r = get_pre_ra_reuse_session().GetReuseVsInstallSummary();
    return r.RebindDeclines - pre_ra_stats_base.DiffPCRejects;
  }
  case 30u: {
    const auto r = get_pre_ra_reuse_session().GetReuseVsInstallSummary();
    const uint64_t base_misses =
        pre_ra_stats_base.ConsumerMisses + pre_ra_stats_base.ConsumerRejects +
        pre_ra_stats_base.DiffPCMisses;
    return r.ContentOrOptionMisses - base_misses;
  }
  default: return 0u;
  }
}
static std::vector<uint8_t> pre_ra_cfir_scratch;
static std::vector<uint8_t> pre_ra_cfir_export_buf;
static constexpr uint32_t kMaxCfirLinearBytes = 16u * 1024u * 1024u;
extern "C" __attribute__((export_name("WafexColdFrontendBatchBuffer")))
uint32_t cold_frontend_batch_buffer(uint32_t min_cap) {
  if (min_cap > kMaxCfirLinearBytes) {
    return 0u;
  }
  const uint32_t target = (min_cap < 64u) ? 64u : min_cap;
  if (pre_ra_cfir_scratch.size() < target) {
    pre_ra_cfir_scratch.resize(target);
  }
  return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pre_ra_cfir_scratch.data()));
}
extern "C" __attribute__((export_name("WafexColdFrontendExportBatchSince")))
int32_t cold_frontend_export_batch_since(uint64_t since_seq,
                                         uint32_t out_ptr,
                                         uint32_t out_cap,
                                         uint32_t out_meta_ptr) {
  if (out_cap > kMaxCfirLinearBytes) {
    return -1;
  }
  uint64_t new_seq = since_seq;
  if (!get_pre_ra_reuse_session().ExportBatchSince(since_seq, pre_ra_cfir_export_buf, &new_seq)) {
    return -1;
  }
  uint64_t entry_count = 0u;
  if (pre_ra_cfir_export_buf.size() >= 12u) {
    uint32_t raw_count = 0u;
    std::memcpy(&raw_count, pre_ra_cfir_export_buf.data() + 8u, sizeof(raw_count));
    entry_count = raw_count;
  }
  if (out_meta_ptr != 0u) {
    uint64_t meta[2] = {new_seq, entry_count};
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(out_meta_ptr)), meta, sizeof(meta));
  }
  const size_t needed = pre_ra_cfir_export_buf.size();
  if (needed > static_cast<size_t>(INT32_MAX)) {
    return -1;
  }
  if (out_ptr == 0u || out_cap < needed) {
    return -static_cast<int32_t>(needed);
  }
  if (needed > 0u) {
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(out_ptr)),
                pre_ra_cfir_export_buf.data(), needed);
  }
  return static_cast<int32_t>(needed);
}
extern "C" __attribute__((export_name("WafexColdFrontendExportBatchCompressedSince")))
int32_t cold_frontend_export_batch_compressed_since(uint64_t since_seq,
                                                    uint32_t out_ptr,
                                                    uint32_t out_cap,
                                                    uint32_t out_meta_ptr) {
  if (out_cap > kMaxCfirLinearBytes) {
    return -1;
  }
  uint64_t new_seq = since_seq;
  if (!get_pre_ra_reuse_session().ExportBatchCompressedSince(since_seq, pre_ra_cfir_export_buf, &new_seq)) {
    return -1;
  }
  uint64_t entry_count = 0u;
  if (pre_ra_cfir_export_buf.size() >= 12u) {
    uint32_t raw_count = 0u;
    std::memcpy(&raw_count, pre_ra_cfir_export_buf.data() + 8u, sizeof(raw_count));
    entry_count = raw_count;
  }
  if (out_meta_ptr != 0u) {
    uint64_t meta[2] = {new_seq, entry_count};
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(out_meta_ptr)), meta, sizeof(meta));
  }
  const size_t needed = pre_ra_cfir_export_buf.size();
  if (needed > static_cast<size_t>(INT32_MAX)) {
    return -1;
  }
  if (out_ptr == 0u || out_cap < needed) {
    return -static_cast<int32_t>(needed);
  }
  if (needed > 0u) {
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(out_ptr)),
                pre_ra_cfir_export_buf.data(), needed);
  }
  return static_cast<int32_t>(needed);
}
extern "C" __attribute__((export_name("WafexColdFrontendSetInMemoryLZ")))
int32_t cold_frontend_set_in_memory_lz(uint32_t enable) {
  get_pre_ra_reuse_session().SetEnableInMemoryLZ(enable != 0u);
  return get_pre_ra_reuse_session().IsInMemoryLZEnabled() ? 1 : 0;
}
extern "C" __attribute__((export_name("WafexColdFrontendExportBatchBlobPoolSince")))
int32_t cold_frontend_export_batch_blob_pool_since(uint64_t since_seq,
                                                   uint32_t out_ptr,
                                                   uint32_t out_cap,
                                                   uint32_t out_meta_ptr) {
  if (out_cap > kMaxCfirLinearBytes) {
    return -1;
  }
  uint64_t new_seq = since_seq;
  if (!get_pre_ra_reuse_session().ExportBatchBlobPoolSince(since_seq, pre_ra_cfir_export_buf, &new_seq)) {
    return -1;
  }
  uint64_t entry_count = 0u;
  if (pre_ra_cfir_export_buf.size() >= 12u) {
    uint32_t raw_count = 0u;
    std::memcpy(&raw_count, pre_ra_cfir_export_buf.data() + 8u, sizeof(raw_count));
    entry_count = raw_count;
  }
  if (out_meta_ptr != 0u) {
    uint64_t meta[2] = {new_seq, entry_count};
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(out_meta_ptr)), meta, sizeof(meta));
  }
  const size_t needed = pre_ra_cfir_export_buf.size();
  if (needed > static_cast<size_t>(INT32_MAX)) {
    return -1;
  }
  if (out_ptr == 0u || out_cap < needed) {
    return -static_cast<int32_t>(needed);
  }
  if (needed > 0u) {
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(out_ptr)),
                pre_ra_cfir_export_buf.data(), needed);
  }
  return static_cast<int32_t>(needed);
}
extern "C" __attribute__((export_name("WafexColdFrontendExportBatchBlobPoolLZSince")))
int32_t cold_frontend_export_batch_blob_pool_lz_since(uint64_t since_seq,
                                                       uint32_t out_ptr,
                                                       uint32_t out_cap,
                                                       uint32_t out_meta_ptr) {
  if (out_cap > kMaxCfirLinearBytes) {
    return -1;
  }
  uint64_t new_seq = since_seq;
  if (!get_pre_ra_reuse_session().ExportBatchBlobPoolLZSince(since_seq, pre_ra_cfir_export_buf, &new_seq)) {
    return -1;
  }
  uint64_t entry_count = 0u;
  if (pre_ra_cfir_export_buf.size() >= 12u) {
    uint32_t raw_count = 0u;
    std::memcpy(&raw_count, pre_ra_cfir_export_buf.data() + 8u, sizeof(raw_count));
    entry_count = raw_count;
  }
  if (out_meta_ptr != 0u) {
    uint64_t meta[2] = {new_seq, entry_count};
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(out_meta_ptr)), meta, sizeof(meta));
  }
  const size_t needed = pre_ra_cfir_export_buf.size();
  if (needed > static_cast<size_t>(INT32_MAX)) {
    return -1;
  }
  if (out_ptr == 0u || out_cap < needed) {
    return -static_cast<int32_t>(needed);
  }
  if (needed > 0u) {
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(out_ptr)),
                pre_ra_cfir_export_buf.data(), needed);
  }
  return static_cast<int32_t>(needed);
}
extern "C" __attribute__((export_name("WafexColdFrontendExportBatchBlobPoolLZChunk")))
int32_t cold_frontend_export_batch_blob_pool_lz_chunk(uint64_t since_seq,
                                                        uint32_t max_entries,
                                                        uint32_t out_ptr,
                                                        uint32_t out_cap,
                                                        uint32_t out_meta_ptr) {
  if (out_cap > kMaxCfirLinearBytes) {
    return -1;
  }
  uint64_t new_seq = since_seq;
  bool has_more = false;
  if (!get_pre_ra_reuse_session().ExportBatchBlobPoolLZChunk(
          since_seq, static_cast<size_t>(max_entries),
          pre_ra_cfir_export_buf, &new_seq, &has_more)) {
    return -1;
  }
  uint64_t entry_count = 0u;
  if (pre_ra_cfir_export_buf.size() >= 12u) {
    uint32_t raw_count = 0u;
    std::memcpy(&raw_count, pre_ra_cfir_export_buf.data() + 8u, sizeof(raw_count));
    entry_count = raw_count;
  }
  if (out_meta_ptr != 0u) {
    uint64_t meta[3] = {new_seq, entry_count, has_more ? 1ULL : 0ULL};
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(out_meta_ptr)), meta, sizeof(meta));
  }
  const size_t needed = pre_ra_cfir_export_buf.size();
  if (needed > static_cast<size_t>(INT32_MAX)) {
    return -1;
  }
  if (out_ptr == 0u || out_cap < needed) {
    return -static_cast<int32_t>(needed);
  }
  if (needed > 0u) {
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(out_ptr)),
                pre_ra_cfir_export_buf.data(), needed);
  }
  return static_cast<int32_t>(needed);
}
extern "C" __attribute__((export_name("WafexColdFrontendPeekBranchPage")))
uint64_t cold_frontend_peek_branch_page(uint64_t entry_pc,
                                        uint32_t bytes_ptr,
                                        uint32_t bytes_len,
                                        uint32_t max_insns,
                                        uint32_t dispatch_flags,
                                        uint64_t budget_pages) {
  if (bytes_ptr == 0u || bytes_len == 0u || bytes_len > 4096u || (pre_ra_flags & 16u) == 0u) {
    return 0ULL;
  }
  const bool tail_chaining = (dispatch_flags & WAFEX_SNAPSHOT_FLAG_TAIL_CHAINING) != 0;
  const bool mem32_table32 = (dispatch_flags & WAFEX_SNAPSHOT_FLAG_MEM32_TABLE32) != 0;
  const bool hoist_fastmem = (dispatch_flags & WAFEX_SNAPSHOT_FLAG_HOIST_FASTMEM) != 0;
  const bool elide_budget = (dispatch_flags & WAFEX_SNAPSHOT_FLAG_ELIDE_STRAIGHTLINE_BUDGET_CHECK) != 0;
  const bool multiblock = (dispatch_flags & WAFEX_SNAPSHOT_FLAG_MULTIBLOCK) != 0;
  const bool inline_tlb = (dispatch_flags & WAFEX_SNAPSHOT_FLAG_INLINE_TLB) != 0;
  const bool compat32 = (dispatch_flags & WAFEX_SNAPSHOT_FLAG_COMPAT32) != 0;
  if (compat32 || !multiblock) {
    return 0ULL;
  }
  Wafex::GuestIR::ColdFrontendReuseKeyView q {};
  q.GuestArch = static_cast<uint8_t>(FEXCore::GuestArch::X86_64);
  q.EntryPC = entry_pc;
  q.BasePC = entry_pc;
  q.RegionCodeSize = bytes_len;
  q.DecodedBytes = bytes_len;
  q.HasPage2 = false;
  q.GuestBytesPtr = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(bytes_ptr));
  q.GuestBytesSize = bytes_len;
  q.MaxInstructions = max_insns;
  q.BudgetContextSafe = true;
  q.BudgetMemoryPages = budget_pages;
  q.Compat32 = false;
  q.EnableMultiblock = true;
  q.EnableTailChaining = tail_chaining;
  q.HoistFastMemHelpers = hoist_fastmem;
  q.ElideStraightlineBudgetCheck = elide_budget;
  q.InlineExternalTLB = inline_tlb;
  q.ReadOnlyMemory = false;
  q.TrapFlagOrSingleStep = false;
  q.AddressMode = static_cast<uint8_t>(
      mem32_table32 ? Wafex::GuestIR::WasmAddressMode::Mem32Table32
                    : Wafex::GuestIR::WasmAddressMode::Mem64Table64);
  q.DispatchMode = 0u;
  q.RegionKind = Wafex::GuestIR::FrontendRegionKind::MultiBlockJIT;
  q.CodePageEpoch = pre_ra_code_page_epoch;
  const uint32_t mode = WafexSnapshotUnpackDispatchMode(dispatch_flags);
  q.PageAuthFlags = (static_cast<uint64_t>(mode) << 1) | 16ULL;
  q.SessionId = pre_ra_session_id;
  uint64_t p2_base = 0ULL;
  return get_pre_ra_reuse_session().PeekRequiredBranchPagePC(q, p2_base) ? p2_base : 0ULL;
}
extern "C" __attribute__((export_name("WafexColdFrontendImportBatch")))
int32_t cold_frontend_import_batch(uint32_t in_ptr,
                                   uint32_t in_len,
                                   uint64_t override_session_id,
                                   uint32_t merge_flag) {
  if ((in_ptr == 0u && in_len > 0u) || in_len > kMaxCfirLinearBytes) {
    return -1;
  }
  get_pre_ra_reuse_session().SetStoreOnlyBudgetProofEligible(true);
  const uint8_t* ptr = (in_len > 0u)
      ? reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(in_ptr))
      : nullptr;
  size_t count = 0u;
  const bool ok = (merge_flag != 0u)
      ? get_pre_ra_reuse_session().ImportBatchMerge(ptr, in_len, &count, override_session_id)
      : get_pre_ra_reuse_session().ImportBatch(ptr, in_len, &count, override_session_id);
  if (!ok || count > static_cast<size_t>(INT32_MAX)) {
    return -1;
  }
  if (merge_flag == 0u && override_session_id != 0u) {
    pre_ra_session_id = override_session_id;
  }
  return static_cast<int32_t>(count);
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
  (void)get_pre_ra_reuse_session().InvalidateAll();
#endif
  compiler.reset();
}

int main() {
  const int status = compile_request(0u);
  close_compiler();
  return status;
}
