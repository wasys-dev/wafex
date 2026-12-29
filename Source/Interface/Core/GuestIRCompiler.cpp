// SPDX-License-Identifier: MIT
#include "GuestIRCompiler.h"
#if defined(WAFEX_SNAPSHOT_COMPILER)
#include "Snapshot.h"
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
#include "Interpreter/ColdIR2BExport.h"
// A non-null destination exists only for the separate CIR trial entry.
std::vector<uint8_t>* snapshot_cold_destination();
bool snapshot_cold_probe_active();
bool snapshot_cold_read_only();
void snapshot_mark_cold_declined(const char* RejectReason, const char* RejectOpName);
#endif
#include "Runtime/RuntimeImports.h"
#if defined(WAFEX_SOFTWARE_PROBE)
#include <FEXCore/Core/CoreState.h>
void BindSoftwareProbeThread(FEXCore::Core::InternalThreadState*);
#endif
#endif
#include <FEXCore/Core/GuestState.h>
#include <algorithm>

#include "Common/HostFeatures.h"
#include "Interface/Context/Context.h"
#include "Interface/Core/CodeManager.h"
#include "Interface/Core/Runtime/PersistentBlockCache.h"
#include "Interface/Core/Frontends/GuestFrontend.h"
#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/Core/OpcodeDispatcher.h"
#include "Interface/IR/IREmitter.h"
#include "Interface/IR/IntrusiveIRList.h"
#include "Interface/IR/PassManager.h"

#include <CodeEmitter/Wasm/Emitter.h>

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/IR/IR.h>

#include "Interface/IR/WasmPasses.h"

#include <cstddef>
#include <cstring>
#include <optional>
#include <sys/mman.h>
#include <utility>
#include <vector>

#if defined(WAFEX_SNAPSHOT_COMPILER_FRONTEND_REUSE)
// Z3 W500: opt-in (default OFF) cross-ASLR / cross-instance frontend reuse for
// WAFEX_SNAPSHOT_COMPILER (compiler.wasm, ARCHITECTURE_wasm64). Separate link
// target only; stock compiler.wasm is completely untouched.
#include "Interface/Core/ColdFrontendReuseIRSnapshot.h"
#include <chrono>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#endif

#if !defined(WAFEX_SNAPSHOT_COMPILER) && !defined(ARCHITECTURE_wasm64)
// Z3 W497: opt-in (default OFF) cross-process frontend reuse hook. Native
// WafexGuestIR builds only; snapshot/wasm64 compilers are untouched.
#define WAFEX_FRONTEND_REUSE_HOOK 1
#include "Interface/Core/ColdFrontendReuseIRSnapshot.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <unistd.h>
#endif

#if !defined(ARCHITECTURE_wasm64)
namespace FEX {
void ApplyWasmHostFeatures(FEXCore::HostFeatures& HostFeatures);
} // namespace FEX
#endif

#if defined(WAFEX_GUEST_IR_PROVIDE_STUBS)
namespace FEXCore::CPU {
bool AccessWasmGuestIntegerStore(uint64_t, uint64_t, FEXCore::Core::CpuStateFrame*, uint32_t, bool) {
  return false;
}
} // namespace FEXCore::CPU
#endif

#if defined(WAFEX_SNAPSHOT_COMPILER)
// H1-w303 (v1.9.38): Defined in SnapshotCompiler/main.cpp (zero header edits).
bool snapshot_branch_page_allowed();
bool snapshot_has_page2();
bool snapshot_get_page2(uint64_t* out_base, size_t* out_size);
const uint8_t* snapshot_get_page2_ptr();
static thread_local bool g_inline_leaf_omit_epoch = false;
void snapshot_record_used_page2(uint64_t used_base, uint32_t min_off, uint32_t span_len);
bool snapshot_has_branch_page_request();
bool snapshot_try_request_branch_page(uint64_t target_pc);
void snapshot_begin_leaf_batch();
void snapshot_end_leaf_batch();
void snapshot_reset_batch_region(uint64_t entry_pc);
#if defined(WAFEX_SNAPSHOT_COMPILER_FRONTEND_REUSE)
void snapshot_verify_candidate(bool enabled);
void snapshot_get_markers(uint32_t* out_offsets, uint8_t* out_norm_bits, uint32_t* out_count);
void snapshot_replay_markers(const uint32_t* in_offsets, const uint8_t* in_norm_bits,
                             uint32_t count, bool is_rmw);
#endif
#endif

#if defined(WAFEX_SNAPSHOT_COMPILER_FRONTEND_REUSE)
namespace Wafex::GuestIR {
// Z3 W500: Snapshot-compiler opt-in reuse state (strictly default OFF per request).
struct SnapshotReuseState {
  bool Enabled {false};
  bool ActiveForRequest {false};
  bool Read {true};
  bool Write {false};
  bool Verify {false};
  bool AllowSyscall {false};
  bool LastHit {false};
  bool Mem32 {false};
  bool TailChaining {false};
  bool Hoist {false};
  bool Elide {false};
  bool InlineTLB {false};
  uint32_t MemoryPages {0};
  uint64_t EpochKey {1ULL};
  uint64_t SessionId {0x5A350001ULL};
  std::unique_ptr<Wafex::GuestIR::ColdProbeFallbackReuseSession> Session;
  Wafex::GuestIR::CapturedIRListSnapshot Scratch;
  std::vector<uint8_t> ExportWire;
  std::vector<uint8_t> ImportStage;
  uint64_t Lookups {0}, Hits {0}, Misses {0}, Skipped {0}, P2Skips {0};
  uint64_t Decodes {0}, Recorded {0}, RecordRejects {0};
  uint64_t VerifyExact {0}, VerifyMismatch {0};
  uint64_t Imported {0}, ImportFailed {0};
  uint64_t VerifyP2Aborts {0}, Status5Aborts {0};
  uint64_t P1Hits {0}, P2Hits {0}, P2Recorded {0}, P2PeekHits {0};
  uint64_t DiagRejCounts[32] {};
  // Z3 W502b: opt-in (default OFF via op=11) compiler-tracked explicit-relocation
  // Wasm template cache skipping BOTH GenerateIR and CompileWasm64IR on exact P1+P2 hits.
  bool TemplateMode {false};
  bool TemplateVerify {false};
  bool TemplateOnly {false};
  bool TemplateVerifyActive {false};
  struct WasmTemplateReloc {
    uint32_t ModuleOffset {0};
    int64_t DeltaFromEntry {0};
  };
  static constexpr size_t kTplNull = static_cast<size_t>(-1);
  struct WasmTemplateEntry {
    uint64_t ModeHash {0};
    uint64_t EntryPageOff {0};
    uint64_t BasePC {0};
    uint64_t P2Base {0};
    uint64_t BucketKey {0};
    size_t BucketPos {kTplNull};
    size_t LruPrev {kTplNull};
    size_t LruNext {kTplNull};
    bool Alive {false};
    bool Ref {false};
    bool HasPage2 {false};
    bool HasCallSite {false};
    int64_t CallSiteTargetDelta {0};
    uint32_t P1Offset {0};
    uint32_t P2Offset {0};
    uint32_t P1Len {0};
    uint32_t P2Len {0};
    uint32_t WLen {0};
    std::vector<uint8_t> Blob {}; // Single allocation: [P1][P2][Wasm]
    const uint8_t* P1Data() const noexcept { return Blob.data(); }
    const uint8_t* P2Data() const noexcept { return Blob.data() + P1Len; }
    const uint8_t* WasmData() const noexcept { return Blob.data() + P1Len + P2Len; }
    std::vector<WasmTemplateReloc> Relocs {};
    uint32_t DecodedInsns {0};
    uint32_t DecodedBytes {0};
    uint32_t PostBlockCount {0};
    uint32_t PostTotalOps {0};
    uint32_t SnapshotMarkerFlags {0};
    uint32_t VerP2Offset {0};
    uint32_t VerP2Span {0};
    uint32_t MarkerCount {0};
    std::vector<uint32_t> MarkerOffsets {};
    const uint32_t* MarkerOffsetsView {nullptr};
    uint8_t MarkerNormBits[32] {};
  };
  struct PendingTemplateCapture {
    bool Active {false};
    bool HasPage2 {false};
    uint64_t EntryPC {0};
    uint64_t BasePC {0};
    uint64_t ModeHash {0};
    uint64_t P2Base {0};
    uint32_t P1Offset {0};
    uint32_t P1Len {0};
    uint32_t P2Offset {0};
    uint32_t P2Len {0};
    uint32_t VerP2Offset {0};
    uint32_t VerP2Len {0};
    const uint8_t* P1Ptr {nullptr};
    const uint8_t* P2Ptr {nullptr};
    uint32_t SnapshotMarkerFlags {0};
  } PendingTpl {};
  std::vector<WasmTemplateEntry> Templates {};
  std::unordered_map<uint64_t, std::vector<size_t>> TemplatePrefixIdx {};
  size_t TemplateLruHead {kTplNull};
  size_t TemplateLruTail {kTplNull};
  size_t TemplateSieveHand {kTplNull};
  size_t TemplateFreeHead {kTplNull};
  size_t TemplateLiveCount {0U};
  uint16_t TemplatePrefixLenMask {0U};
  size_t TemplateCap {4096U};
  size_t TemplateBytes {0U};
  size_t TemplateMaxBytes {64ULL * 1024ULL * 1024ULL};
  uint64_t TemplateHits {0}, TemplateMisses {0}, TemplateRecorded {0}, TemplateDeclines {0};
  uint64_t TemplateDeclineReasons[8] {};
  uint64_t TemplateD0Sub[5] {};
  uint64_t CodegenCallsSaved {0}, TemplateVerifyExact {0}, TemplateVerifyMismatch {0};
  uint64_t TemplateEvictions {0};
  uint64_t TemplateP2Peeks {0};
  uint32_t RequestedMaxInsns {0};
  uint32_t LastTplImportReject {0};
};
static SnapshotReuseState g_snap_reuse;

static uint64_t SnapshotReuseMixEpoch(uint64_t Epoch) {
  uint64_t H = 0xCBF29CE484222325ULL;
  const char* const Tag = "z3-w500-snap-reuse-v1";
  for (const char* P = Tag; *P; ++P) {
    H ^= static_cast<uint8_t>(*P);
    H *= 0x100000001B3ULL;
  }
  H ^= Epoch;
  H *= 0x100000001B3ULL;
  return H | 1ULL;
}

void snapshot_reuse_configure(uint64_t Epoch, uint32_t Cap) {
  const size_t UseCap = Cap == 0U ? 4096U : static_cast<size_t>(Cap);
  g_snap_reuse = SnapshotReuseState {};
  g_snap_reuse.Enabled = true;
  g_snap_reuse.Write = true;
  g_snap_reuse.EpochKey = SnapshotReuseMixEpoch(Epoch == 0ULL ? 1ULL : Epoch);
  g_snap_reuse.Session = std::make_unique<Wafex::GuestIR::ColdProbeFallbackReuseSession>(
      UseCap, 32ULL * 1024ULL * 1024ULL);
  g_snap_reuse.Session->SetExportWireMode(
      Wafex::GuestIR::ColdProbeFallbackReuseSession::ExportWireMode::RawFast);
  g_snap_reuse.TemplateCap = UseCap;
  const size_t ReserveN = UseCap < 512U ? UseCap : 512U;
  g_snap_reuse.Templates.reserve(ReserveN);
  g_snap_reuse.TemplatePrefixIdx.reserve(ReserveN);
  const size_t BudgetBytes = UseCap * 16ULL * 1024ULL;
  g_snap_reuse.TemplateMaxBytes =
      BudgetBytes <= 64ULL * 1024ULL * 1024ULL ? 64ULL * 1024ULL * 1024ULL
      : (BudgetBytes >= 128ULL * 1024ULL * 1024ULL ? 128ULL * 1024ULL * 1024ULL : BudgetBytes);
}

void snapshot_reuse_set_template_mode(bool Enable, bool Verify, bool OnlyTemplate = false) {
  g_snap_reuse.TemplateMode = Enable;
  g_snap_reuse.TemplateVerify = Enable && Verify;
  g_snap_reuse.TemplateOnly = Enable && OnlyTemplate;
}

static uint64_t SnapshotTemplateModeHash(uint32_t MaxInsns, bool HasPage2,
                                         uint64_t EntryPC, size_t CodeSize) {
  uint64_t H = 0xCBF29CE484222325ULL;
  auto Mix = [&](uint64_t V) {
    H ^= V;
    H *= 0x100000001B3ULL;
    H ^= H >> 32;
  };
  const bool SinglePageShortTail =
      (!HasPage2 && CodeSize < 15U && CodeSize == 4096U - (EntryPC & 4095ULL));
  Mix(g_snap_reuse.EpochKey);
  Mix(g_snap_reuse.SessionId);
  Mix(g_snap_reuse.MemoryPages);
  Mix(MaxInsns);
  const uint64_t Flags =
      (g_snap_reuse.Mem32 ? 1ULL : 0ULL) |
      (g_snap_reuse.TailChaining ? 2ULL : 0ULL) |
      (g_snap_reuse.Hoist ? 4ULL : 0ULL) |
      (g_snap_reuse.Elide ? 8ULL : 0ULL) |
      (g_snap_reuse.InlineTLB ? 16ULL : 0ULL) |
      (g_snap_reuse.AllowSyscall ? 32ULL : 0ULL) |
      (HasPage2 ? 64ULL : 0ULL) |
      (snapshot_branch_page_allowed() ? 128ULL : 0ULL) |
      (SinglePageShortTail ? 256ULL : 0ULL);
  Mix(Flags);
  if (HasPage2 || SinglePageShortTail) {
    Mix(EntryPC & 4095ULL);
  }
  return H;
}

static uint64_t SnapshotTemplateBucketKey(uint64_t ModeHash, bool HasPage2, uint64_t EntryPC,
                                          const uint8_t* Code, uint32_t PrefixLen) {
  uint64_t P8 = 0ULL;
  if (Code && PrefixLen > 0U) {
    std::memcpy(&P8, Code, PrefixLen <= 8U ? PrefixLen : 8U);
  }
  uint64_t H = ModeHash ^ (static_cast<uint64_t>(PrefixLen) * 0xD6E8FEB86659FD93ULL) ^
               (P8 * 0x9E3779B97F4A7C15ULL);
  if (HasPage2) H ^= (EntryPC & 4095ULL) * 0xBF58476D1CE4E5B9ULL;
  H ^= H >> 30;
  H *= 0x94D049BB133111EBULL;
  return H;
}

static void SnapshotTemplateLruUnlink(size_t Idx) {
  auto& E = g_snap_reuse.Templates[Idx];
  if (E.LruPrev != SnapshotReuseState::kTplNull) {
    g_snap_reuse.Templates[E.LruPrev].LruNext = E.LruNext;
  } else if (g_snap_reuse.TemplateLruHead == Idx) {
    g_snap_reuse.TemplateLruHead = E.LruNext;
  }
  if (E.LruNext != SnapshotReuseState::kTplNull) {
    g_snap_reuse.Templates[E.LruNext].LruPrev = E.LruPrev;
  } else if (g_snap_reuse.TemplateLruTail == Idx) {
    g_snap_reuse.TemplateLruTail = E.LruPrev;
  }
  E.LruPrev = SnapshotReuseState::kTplNull;
  E.LruNext = SnapshotReuseState::kTplNull;
}

static void SnapshotTemplateLruPushFront(size_t Idx) {
  auto& E = g_snap_reuse.Templates[Idx];
  E.LruPrev = SnapshotReuseState::kTplNull;
  E.LruNext = g_snap_reuse.TemplateLruHead;
  if (g_snap_reuse.TemplateLruHead != SnapshotReuseState::kTplNull) {
    g_snap_reuse.Templates[g_snap_reuse.TemplateLruHead].LruPrev = Idx;
  } else {
    g_snap_reuse.TemplateLruTail = Idx;
  }
  g_snap_reuse.TemplateLruHead = Idx;
}

static void SnapshotTemplateBucketInsert(size_t Idx, uint64_t BKey) {
  auto& Vec = g_snap_reuse.TemplatePrefixIdx[BKey];
  g_snap_reuse.Templates[Idx].BucketKey = BKey;
  g_snap_reuse.Templates[Idx].BucketPos = Vec.size();
  Vec.push_back(Idx);
}

static void SnapshotTemplateBucketErase(size_t Idx) {
  auto& E = g_snap_reuse.Templates[Idx];
  if (E.BucketPos == SnapshotReuseState::kTplNull) return;
  auto It = g_snap_reuse.TemplatePrefixIdx.find(E.BucketKey);
  if (It != g_snap_reuse.TemplatePrefixIdx.end()) {
    auto& Vec = It->second;
    const size_t Pos = E.BucketPos;
    if (Pos < Vec.size() && Vec[Pos] == Idx) {
      const size_t Last = Vec.back();
      Vec.pop_back();
      if (Pos < Vec.size()) {
        Vec[Pos] = Last;
        g_snap_reuse.Templates[Last].BucketPos = Pos;
      }
      if (Vec.empty()) {
        g_snap_reuse.TemplatePrefixIdx.erase(It);
      }
    }
  }
  E.BucketPos = SnapshotReuseState::kTplNull;
}

static void SnapshotTemplateNoteDecline(uint32_t Reason) {
  ++g_snap_reuse.TemplateDeclines;
  if (Reason < 8U) ++g_snap_reuse.TemplateDeclineReasons[Reason];
}

static void SnapshotTemplateClear() {
  g_snap_reuse.Templates.clear();
  g_snap_reuse.TemplatePrefixIdx.clear();
  g_snap_reuse.TemplateLruHead = SnapshotReuseState::kTplNull;
  g_snap_reuse.TemplateLruTail = SnapshotReuseState::kTplNull;
  g_snap_reuse.TemplateSieveHand = SnapshotReuseState::kTplNull;
  g_snap_reuse.TemplateFreeHead = SnapshotReuseState::kTplNull;
  g_snap_reuse.TemplateLiveCount = 0U;
  g_snap_reuse.TemplatePrefixLenMask = 0U;
  g_snap_reuse.TemplateBytes = 0U;
}

static bool SnapshotTemplateTryPatch(
    uint64_t EntryPC, const uint8_t* Code, size_t CodeSize,
    bool HasPage2, uint64_t P2Base, const uint8_t* P2Ptr, size_t P2Size,
    uint32_t MaxInsns, std::vector<uint8_t>& OutWasm,
    SnapshotReuseState::WasmTemplateEntry& OutMeta,
    uint64_t* OutP2HintTarget = nullptr) {
  if (OutP2HintTarget) *OutP2HintTarget = 0ULL;
  if (!g_snap_reuse.TemplateMode || !g_snap_reuse.Read || g_snap_reuse.TemplateLiveCount == 0U ||
      !Code || CodeSize == 0U) {
    return false;
  }
  const uint64_t MHash = SnapshotTemplateModeHash(MaxInsns, HasPage2, EntryPC, CodeSize);
  const uint64_t EntryPageOff = HasPage2 ? (EntryPC & 4095ULL) : 0ULL;
  const uint32_t MaxL = CodeSize < 8U ? static_cast<uint32_t>(CodeSize) : 8U;
  for (uint32_t L = MaxL; L >= 1U; --L) {
    if ((g_snap_reuse.TemplatePrefixLenMask & static_cast<uint16_t>(1U << L)) == 0U) continue;
    const uint64_t BKey = SnapshotTemplateBucketKey(MHash, HasPage2, EntryPC, Code, L);
    auto It = g_snap_reuse.TemplatePrefixIdx.find(BKey);
    if (It == g_snap_reuse.TemplatePrefixIdx.end()) continue;
    for (size_t Idx : It->second) {
      auto& E = g_snap_reuse.Templates[Idx];
      if (!E.Alive || E.ModeHash != MHash || E.HasPage2 != HasPage2) continue;
      // Fast reject on P1 size mismatch before touching P2 memcmp.
      if (E.P1Offset != 0U || E.P1Len != CodeSize) continue;
      if (HasPage2) {
        if (E.EntryPageOff != EntryPageOff) continue;
        if ((P2Base - EntryPC) != (E.P2Base - E.BasePC)) continue;
        // Desktop #51 soundness rule: match the COMPLETE P2 fetch window.
        if (E.P2Offset != 0U || E.P2Len != P2Size) continue;
        if (P2Size > 0U) {
          if (!P2Ptr || std::memcmp(P2Ptr, E.P2Data(), P2Size) != 0) continue;
        }
      }
      // Desktop #51 soundness rule: match the COMPLETE P1 fetch window
      // (consumed-only prefixes can alias across page-tail decode boundary changes).
      if (std::memcmp(Code, E.P1Data(), CodeSize) != 0) continue;
      // Exact byte proof on BOTH P1 & P2 passed: copy template and apply explicit relocs.
      OutWasm.assign(E.WasmData(), E.WasmData() + E.WLen);
      for (const auto& R : E.Relocs) {
        const uint64_t NewTarget = EntryPC + static_cast<uint64_t>(R.DeltaFromEntry);
        uint8_t Slot[10];
        CodeEmitter::CodeBuffer::EncodeSLEB128Fixed10(Slot, std::bit_cast<int64_t>(NewTarget));
        std::memcpy(OutWasm.data() + R.ModuleOffset, Slot, 10U);
      }
      OutMeta.DecodedInsns = E.DecodedInsns;
      OutMeta.DecodedBytes = E.DecodedBytes;
      OutMeta.PostBlockCount = E.PostBlockCount;
      OutMeta.PostTotalOps = E.PostTotalOps;
      OutMeta.SnapshotMarkerFlags = E.SnapshotMarkerFlags;
      OutMeta.VerP2Offset = E.VerP2Offset;
      OutMeta.VerP2Span = E.VerP2Span;
      OutMeta.HasCallSite = E.HasCallSite;
      OutMeta.CallSiteTargetDelta = E.CallSiteTargetDelta;
      OutMeta.MarkerCount = E.MarkerCount;
      OutMeta.MarkerOffsetsView = E.MarkerOffsets.empty() ? nullptr : E.MarkerOffsets.data();
      if (g_snap_reuse.TemplateVerify) {
        OutMeta.MarkerOffsets = E.MarkerOffsets;
      }
      std::memcpy(OutMeta.MarkerNormBits, E.MarkerNormBits, sizeof(OutMeta.MarkerNormBits));
      E.Ref = true; // SIEVE: O(1) hit mark without list mutation
      return true;
    }
  }
  // Z3 W502j: O(1) P2-peek hint for status 5 retries using the existing index
  // (zero extra map, zero wire change). Call 2 still runs full P1+P2 memcmp proof.
  if (OutP2HintTarget && !HasPage2 && snapshot_branch_page_allowed()) {
    const uint64_t P2MHash = SnapshotTemplateModeHash(MaxInsns, true, EntryPC, CodeSize);
    const uint64_t P2EntryPageOff = EntryPC & 4095ULL;
    const uint64_t P1PageBase = EntryPC & ~4095ULL;
    for (uint32_t L = MaxL; L >= 1U; --L) {
      if ((g_snap_reuse.TemplatePrefixLenMask & static_cast<uint16_t>(1U << L)) == 0U) continue;
      const uint64_t BKey = SnapshotTemplateBucketKey(P2MHash, true, EntryPC, Code, L);
      auto It = g_snap_reuse.TemplatePrefixIdx.find(BKey);
      if (It == g_snap_reuse.TemplatePrefixIdx.end()) continue;
      for (size_t Idx : It->second) {
        auto& E = g_snap_reuse.Templates[Idx];
        if (!E.Alive || !E.HasPage2 || E.ModeHash != P2MHash || E.EntryPageOff != P2EntryPageOff) continue;
        if (E.P1Offset != 0U || E.P1Len != CodeSize) continue;
        if (std::memcmp(Code, E.P1Data(), CodeSize) != 0) continue;
        const int64_t PageDelta =
            static_cast<int64_t>(E.P2Base) - static_cast<int64_t>(E.BasePC & ~4095ULL);
        const int64_t HintSigned = static_cast<int64_t>(P1PageBase) + PageDelta;
        if (HintSigned >= 0) {
          const uint64_t HintPC = static_cast<uint64_t>(HintSigned);
          if (HintPC < (1ULL << 47) && (HintPC & 4095ULL) == 0ULL && HintPC != P1PageBase) {
            E.Ref = true;
            *OutP2HintTarget = HintPC;
            return false;
          }
        }
      }
    }
  }
  return false;
}

static void SnapshotTemplateEvictOne() {
  // Scan-resistant SIEVE eviction on the existing intrusive doubly-linked list.
  size_t Hand = (g_snap_reuse.TemplateSieveHand != SnapshotReuseState::kTplNull)
      ? g_snap_reuse.TemplateSieveHand
      : g_snap_reuse.TemplateLruTail;
  if (Hand == SnapshotReuseState::kTplNull) return;
  size_t Victim = SnapshotReuseState::kTplNull;
  for (int Pass = 0; Pass < 2 && Victim == SnapshotReuseState::kTplNull; ++Pass) {
    while (Hand != SnapshotReuseState::kTplNull) {
      auto& C = g_snap_reuse.Templates[Hand];
      if (!C.Alive) { Hand = C.LruPrev; continue; }
      if (C.Ref) {
        C.Ref = false;
        Hand = C.LruPrev;
        continue;
      }
      Victim = Hand;
      break;
    }
    if (Victim == SnapshotReuseState::kTplNull) {
      Hand = g_snap_reuse.TemplateLruTail;
    }
  }
  if (Victim == SnapshotReuseState::kTplNull) {
    Victim = g_snap_reuse.TemplateLruTail;
  }
  if (Victim == SnapshotReuseState::kTplNull) return;
  g_snap_reuse.TemplateSieveHand = g_snap_reuse.Templates[Victim].LruPrev;
  SnapshotTemplateLruUnlink(Victim);
  SnapshotTemplateBucketErase(Victim);
  auto& V = g_snap_reuse.Templates[Victim];
  const size_t Freed = V.Blob.size();
  g_snap_reuse.TemplateBytes = (g_snap_reuse.TemplateBytes >= Freed) ? (g_snap_reuse.TemplateBytes - Freed) : 0U;
  V.Blob.clear();
  V.P1Len = 0U;
  V.P2Len = 0U;
  V.WLen = 0U;
  V.Relocs.clear();
  V.MarkerOffsets.clear();
  V.Alive = false;
  V.Ref = false;
  V.LruNext = g_snap_reuse.TemplateFreeHead;
  g_snap_reuse.TemplateFreeHead = Victim;
  if (g_snap_reuse.TemplateLiveCount > 0U) --g_snap_reuse.TemplateLiveCount;
  ++g_snap_reuse.TemplateEvictions;
}

static void SnapshotTemplateStore(
    const SnapshotReuseState::PendingTemplateCapture& Cap,
    const std::vector<uint8_t>& WasmBytes,
    size_t Func0BodyOffset,
    const fextl::vector<CodeEmitter::FunctionEmitter::WasmPcReloc>& PcRelocs,
    uint32_t DecodedInsns, uint32_t DecodedBytes,
    uint32_t PostBlockCount, uint32_t PostTotalOps,
    bool HasCallSite = false, int64_t CallSiteTargetDelta = 0) {
  if (!g_snap_reuse.TemplateMode || !g_snap_reuse.Write || !Cap.Active ||
      g_snap_reuse.TemplateCap == 0U) {
    SnapshotTemplateNoteDecline(7U);
    return;
  }
  if (Cap.P1Len == 0U || !Cap.P1Ptr || Func0BodyOffset == 0U ||
      WasmBytes.empty() || WasmBytes.size() > 256U * 1024U) {
    SnapshotTemplateNoteDecline(2U);
    return;
  }
  // Verify every compiler-recorded relocation points to a canonical i64.const (0x42)
  // 10-byte SLEB128 slot inside WasmBytes. Fail closed on ANY anomaly.
  std::vector<SnapshotReuseState::WasmTemplateReloc> ModRelocs;
  ModRelocs.reserve(PcRelocs.size());
  for (const auto& R : PcRelocs) {
    const size_t ModOff = Func0BodyOffset + static_cast<size_t>(R.ImmOffset);
    if (ModOff == 0U || ModOff < Func0BodyOffset || ModOff + 10U > WasmBytes.size() ||
        WasmBytes[ModOff - 1U] != 0x42U) {
      SnapshotTemplateNoteDecline(3U);
      return;
    }
    uint8_t ExpectedSlot[10];
    const uint64_t ExpectedTarget = Cap.BasePC + static_cast<uint64_t>(R.DeltaFromEntry);
    CodeEmitter::CodeBuffer::EncodeSLEB128Fixed10(ExpectedSlot, std::bit_cast<int64_t>(ExpectedTarget));
    if (std::memcmp(WasmBytes.data() + ModOff, ExpectedSlot, 10U) != 0) {
      SnapshotTemplateNoteDecline(4U);
      return;
    }
    ModRelocs.push_back({static_cast<uint32_t>(ModOff), R.DeltaFromEntry});
  }
  // Require P1Prefix of entryPC for indexing (matches SnapshotTemplateBucketKey).
  if (Cap.P1Offset > 0U) {
    SnapshotTemplateNoteDecline(5U);
    return;
  }
  const size_t NeedBytes = static_cast<size_t>(Cap.P1Len) + static_cast<size_t>(Cap.P2Len) + WasmBytes.size();
  if (NeedBytes > g_snap_reuse.TemplateMaxBytes) {
    SnapshotTemplateNoteDecline(6U);
    return;
  }
  while (g_snap_reuse.TemplateLiveCount > 0U &&
         (g_snap_reuse.TemplateBytes + NeedBytes > g_snap_reuse.TemplateMaxBytes ||
          g_snap_reuse.TemplateLiveCount >= g_snap_reuse.TemplateCap)) {
    SnapshotTemplateEvictOne();
  }
  size_t Slot = SnapshotReuseState::kTplNull;
  if (g_snap_reuse.TemplateFreeHead != SnapshotReuseState::kTplNull) {
    Slot = g_snap_reuse.TemplateFreeHead;
    g_snap_reuse.TemplateFreeHead = g_snap_reuse.Templates[Slot].LruNext;
  } else {
    Slot = g_snap_reuse.Templates.size();
    g_snap_reuse.Templates.emplace_back();
  }
  auto& E = g_snap_reuse.Templates[Slot];
  E.ModeHash = Cap.ModeHash;
  E.EntryPageOff = Cap.HasPage2 ? (Cap.EntryPC & 4095ULL) : 0ULL;
  E.BasePC = Cap.BasePC;
  E.P2Base = Cap.P2Base;
  E.BucketKey = 0ULL;
  E.BucketPos = SnapshotReuseState::kTplNull;
  E.LruPrev = SnapshotReuseState::kTplNull;
  E.LruNext = SnapshotReuseState::kTplNull;
  E.Alive = true;
  E.Ref = false;
  E.HasPage2 = Cap.HasPage2;
  E.HasCallSite = HasCallSite;
  E.CallSiteTargetDelta = CallSiteTargetDelta;
  E.P1Offset = Cap.P1Offset;
  E.P2Offset = Cap.P2Offset;
  E.P1Len = Cap.P1Len;
  E.P2Len = (Cap.HasPage2 && Cap.P2Len > 0U && Cap.P2Ptr) ? Cap.P2Len : 0U;
  E.WLen = static_cast<uint32_t>(WasmBytes.size());
  E.Blob.resize(static_cast<size_t>(E.P1Len) + static_cast<size_t>(E.P2Len) + static_cast<size_t>(E.WLen));
  std::memcpy(E.Blob.data(), Cap.P1Ptr, E.P1Len);
  if (E.P2Len > 0U) {
    std::memcpy(E.Blob.data() + E.P1Len, Cap.P2Ptr, E.P2Len);
  }
  std::memcpy(E.Blob.data() + E.P1Len + E.P2Len, WasmBytes.data(), E.WLen);
  E.Relocs = std::move(ModRelocs);
  E.DecodedInsns = DecodedInsns;
  E.DecodedBytes = DecodedBytes;
  E.PostBlockCount = PostBlockCount;
  E.PostTotalOps = PostTotalOps;
  E.SnapshotMarkerFlags = Cap.SnapshotMarkerFlags;
  E.VerP2Offset = Cap.VerP2Offset;
  E.VerP2Span = Cap.VerP2Len;
  uint32_t MOffs[256] {};
  uint32_t MCnt = 0U;
  snapshot_get_markers(MOffs, E.MarkerNormBits, &MCnt);
  E.MarkerCount = MCnt;
  if (MCnt > 0U) {
    E.MarkerOffsets.assign(MOffs, MOffs + MCnt);
  } else {
    E.MarkerOffsets.clear();
  }
  const uint32_t PLen = Cap.P1Len < 8U ? Cap.P1Len : 8U;
  g_snap_reuse.TemplatePrefixLenMask |= static_cast<uint16_t>(1U << PLen);
  const uint64_t BKey = SnapshotTemplateBucketKey(
      E.ModeHash, E.HasPage2, E.BasePC, E.P1Data(), PLen);
  SnapshotTemplateBucketInsert(Slot, BKey);
  SnapshotTemplateLruPushFront(Slot);
  ++g_snap_reuse.TemplateLiveCount;
  g_snap_reuse.TemplateBytes += E.Blob.size();
  ++g_snap_reuse.TemplateRecorded;
}

void snapshot_reuse_set_flags(bool Write, bool Verify, bool AllowSyscall, bool Read = true) {
  g_snap_reuse.Read = Read;
  g_snap_reuse.Write = Write;
  g_snap_reuse.Verify = Verify;
  g_snap_reuse.AllowSyscall = AllowSyscall;
  if (g_snap_reuse.Session) {
    g_snap_reuse.Session->SetEnablePieSyscallRebind(AllowSyscall);
  }
}

void snapshot_reuse_set_request(bool Active, uint32_t MemoryPages, bool Mem32,
                                bool TailChaining, bool Hoist, bool Elide, bool InlineTLB) {
  g_snap_reuse.ActiveForRequest = Active && g_snap_reuse.Enabled && g_snap_reuse.Session != nullptr;
  g_snap_reuse.LastHit = false;
  g_snap_reuse.MemoryPages = MemoryPages;
  g_snap_reuse.Mem32 = Mem32;
  g_snap_reuse.TailChaining = TailChaining;
  g_snap_reuse.Hoist = Hoist;
  g_snap_reuse.Elide = Elide;
  g_snap_reuse.InlineTLB = InlineTLB;
}

bool snapshot_reuse_last_hit() { return g_snap_reuse.LastHit; }

static uint64_t SnapshotTemplateFnv64(const uint8_t* Data, size_t Len) {
  uint64_t H = 0xCBF29CE484222325ULL;
  for (size_t I = 0U; I < Len; ++I) {
    H ^= static_cast<uint64_t>(Data[I]);
    H *= 0x100000001B3ULL;
  }
  return H;
}

template<typename T>
static void TplWriteLE(std::vector<uint8_t>& Out, T V) {
  const size_t Off = Out.size();
  Out.resize(Off + sizeof(T));
  std::memcpy(Out.data() + Off, &V, sizeof(T));
}

template<typename T>
static bool TplReadLE(const uint8_t* Data, size_t Len, size_t& Pos, T& Out) {
  if (Pos > Len || sizeof(T) > Len - Pos) return false;
  std::memcpy(&Out, Data + Pos, sizeof(T));
  Pos += sizeof(T);
  return true;
}

static bool TplReadBytes(const uint8_t* Data, size_t Len, size_t& Pos, size_t N, const uint8_t*& Out) {
  if (Pos > Len || N > Len - Pos) return false;
  Out = Data + Pos;
  Pos += N;
  return true;
}

uint64_t snapshot_template_export_wire() {
  g_snap_reuse.ExportWire.clear();
  if (!g_snap_reuse.Enabled || g_snap_reuse.TemplateLiveCount == 0U) return 0ULL;
  auto& W = g_snap_reuse.ExportWire;
  // Z3 W502m: Z3TPL001 v2 — deduplicated guest P1/P2 page pool with suffix sharing
  // (multiple functions on the same 4KiB page share trailing bytes; identical P2 pages
  // are stored once). Importer stays 100% backward-compatible with v1.
  struct SliceRef {
    size_t Slot {0};
    bool IsP2 {false};
    const uint8_t* Data {nullptr};
    uint32_t Len {0};
  };
  struct PoolEntry {
    const uint8_t* Data {nullptr};
    uint32_t Len {0};
  };
  struct PoolLoc {
    uint32_t Id {0};
    uint32_t Off {0};
  };
  std::vector<SliceRef> Refs;
  Refs.reserve(g_snap_reuse.TemplateLiveCount * 2U);
  for (size_t Slot = 0U; Slot < g_snap_reuse.Templates.size(); ++Slot) {
    const auto& E = g_snap_reuse.Templates[Slot];
    if (!E.Alive || E.WLen == 0U) continue;
    if (E.P1Len > 0U) Refs.push_back({Slot, false, E.P1Data(), E.P1Len});
    if (E.P2Len > 0U) Refs.push_back({Slot, true, E.P2Data(), E.P2Len});
  }
  std::sort(Refs.begin(), Refs.end(), [](const SliceRef& A, const SliceRef& B) {
    return A.Len > B.Len;
  });
  std::vector<PoolEntry> Pool;
  std::unordered_map<uint64_t, std::vector<uint32_t>> TailIdx;
  std::vector<PoolLoc> P1Loc(g_snap_reuse.Templates.size());
  std::vector<PoolLoc> P2Loc(g_snap_reuse.Templates.size());
  for (const auto& R : Refs) {
    const bool UseTail = R.Len >= 16U;
    const uint64_t Key = UseTail
        ? SnapshotTemplateFnv64(R.Data + (R.Len - 16U), 16U)
        : SnapshotTemplateFnv64(R.Data, R.Len);
    bool Found = false;
    PoolLoc Loc {};
    auto It = TailIdx.find(Key);
    if (It != TailIdx.end()) {
      for (uint32_t Pid : It->second) {
        const auto& PE = Pool[Pid];
        if (PE.Len >= R.Len) {
          const uint32_t Off = PE.Len - R.Len;
          if (std::memcmp(PE.Data + Off, R.Data, R.Len) == 0) {
            Loc = {Pid, Off};
            Found = true;
            break;
          }
        }
      }
    }
    if (!Found) {
      const uint32_t Pid = static_cast<uint32_t>(Pool.size());
      Pool.push_back({R.Data, R.Len});
      TailIdx[Key].push_back(Pid);
      Loc = {Pid, 0U};
    }
    if (R.IsP2) P2Loc[R.Slot] = Loc;
    else P1Loc[R.Slot] = Loc;
  }

  static constexpr uint8_t kMagic[8] = {'Z', '3', 'T', 'P', 'L', '0', '0', '1'};
  W.insert(W.end(), kMagic, kMagic + 8U);
  TplWriteLE<uint32_t>(W, 2U);
  TplWriteLE<uint32_t>(W, static_cast<uint32_t>(g_snap_reuse.TemplateLiveCount));
  TplWriteLE<uint64_t>(W, g_snap_reuse.EpochKey);
  TplWriteLE<uint64_t>(W, g_snap_reuse.SessionId);
  const size_t ChecksumOff = W.size();
  TplWriteLE<uint64_t>(W, 0ULL);
  TplWriteLE<uint32_t>(W, static_cast<uint32_t>(Pool.size()));
  for (const auto& PE : Pool) {
    TplWriteLE<uint32_t>(W, PE.Len);
    W.insert(W.end(), PE.Data, PE.Data + PE.Len);
  }
  uint32_t Written = 0U;
  for (size_t Slot = 0U; Slot < g_snap_reuse.Templates.size(); ++Slot) {
    const auto& E = g_snap_reuse.Templates[Slot];
    if (!E.Alive || E.WLen == 0U) continue;
    TplWriteLE<uint64_t>(W, E.ModeHash);
    TplWriteLE<uint64_t>(W, E.EntryPageOff);
    TplWriteLE<uint64_t>(W, E.BasePC);
    TplWriteLE<uint64_t>(W, E.P2Base);
    TplWriteLE<uint64_t>(W, std::bit_cast<uint64_t>(E.CallSiteTargetDelta));
    const uint32_t Flags = (E.HasPage2 ? 1U : 0U) | (E.HasCallSite ? 2U : 0U);
    TplWriteLE<uint32_t>(W, Flags);
    TplWriteLE<uint32_t>(W, E.DecodedInsns);
    TplWriteLE<uint32_t>(W, E.DecodedBytes);
    TplWriteLE<uint32_t>(W, E.PostBlockCount);
    TplWriteLE<uint32_t>(W, E.PostTotalOps);
    TplWriteLE<uint32_t>(W, E.SnapshotMarkerFlags);
    TplWriteLE<uint32_t>(W, E.VerP2Offset);
    TplWriteLE<uint32_t>(W, E.VerP2Span);
    TplWriteLE<uint32_t>(W, E.P1Len);
    TplWriteLE<uint32_t>(W, E.P2Len);
    TplWriteLE<uint32_t>(W, E.WLen);
    TplWriteLE<uint32_t>(W, static_cast<uint32_t>(E.Relocs.size()));
    TplWriteLE<uint32_t>(W, E.MarkerCount);
    W.insert(W.end(), E.MarkerNormBits, E.MarkerNormBits + 32U);
    TplWriteLE<uint32_t>(W, P1Loc[Slot].Id);
    TplWriteLE<uint32_t>(W, P1Loc[Slot].Off);
    if (E.P2Len > 0U) {
      TplWriteLE<uint32_t>(W, P2Loc[Slot].Id);
      TplWriteLE<uint32_t>(W, P2Loc[Slot].Off);
    }
    const uint8_t* WP = E.WasmData();
    W.insert(W.end(), WP, WP + E.WLen);
    for (const auto& R : E.Relocs) {
      TplWriteLE<uint32_t>(W, R.ModuleOffset);
      TplWriteLE<uint64_t>(W, std::bit_cast<uint64_t>(R.DeltaFromEntry));
    }
    if (E.MarkerCount > 0U) {
      const size_t MBytes = static_cast<size_t>(E.MarkerCount) * sizeof(uint32_t);
      const size_t Off = W.size();
      W.resize(Off + MBytes);
      std::memcpy(W.data() + Off, E.MarkerOffsets.data(), MBytes);
    }
    ++Written;
  }
  if (Written != g_snap_reuse.TemplateLiveCount) { W.clear(); return 0ULL; }
  const uint64_t Sum = SnapshotTemplateFnv64(W.data() + 40U, W.size() - 40U);
  std::memcpy(W.data() + ChecksumOff, &Sum, sizeof(uint64_t));
  return static_cast<uint64_t>(W.size());
}

uint64_t snapshot_template_export_ptr() {
  return g_snap_reuse.ExportWire.empty()
      ? 0ULL
      : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(g_snap_reuse.ExportWire.data()));
}

uint64_t snapshot_template_import_stage(uint32_t Len) {
  if (Len < 40U || Len > 64U * 1024U * 1024U) return 0ULL;
  g_snap_reuse.ImportStage.resize(Len);
  return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(g_snap_reuse.ImportStage.data()));
}

uint64_t snapshot_template_import_commit() {
  g_snap_reuse.LastTplImportReject = 0U;
  auto Fail = [&](uint32_t Code) -> uint64_t {
    g_snap_reuse.LastTplImportReject = Code;
    g_snap_reuse.ImportStage.clear();
    g_snap_reuse.ImportStage.shrink_to_fit();
    ++g_snap_reuse.ImportFailed;
    return 0ULL;
  };
  if (!g_snap_reuse.Enabled || g_snap_reuse.ImportStage.size() < 40U) return Fail(1U);
  const uint8_t* Data = g_snap_reuse.ImportStage.data();
  const size_t Len = g_snap_reuse.ImportStage.size();
  static constexpr uint8_t kMagic[8] = {'Z', '3', 'T', 'P', 'L', '0', '0', '1'};
  if (std::memcmp(Data, kMagic, 8U) != 0) return Fail(2U);
  size_t Pos = 8U;
  uint32_t Ver = 0U, Count = 0U;
  uint64_t Epoch = 0ULL, Sess = 0ULL, WantSum = 0ULL;
  if (!TplReadLE(Data, Len, Pos, Ver) || (Ver != 1U && Ver != 2U)) return Fail(3U);
  if (!TplReadLE(Data, Len, Pos, Count) || Count == 0U || Count > g_snap_reuse.TemplateCap) return Fail(4U);
  if (!TplReadLE(Data, Len, Pos, Epoch) || Epoch != g_snap_reuse.EpochKey) return Fail(5U);
  if (!TplReadLE(Data, Len, Pos, Sess) || Sess != g_snap_reuse.SessionId) return Fail(6U);
  if (!TplReadLE(Data, Len, Pos, WantSum)) return Fail(7U);
  if (SnapshotTemplateFnv64(Data + 40U, Len - 40U) != WantSum) return Fail(8U);
  struct PoolSpan { const uint8_t* Ptr {nullptr}; uint32_t Len {0}; };
  std::vector<PoolSpan> Pool;
  if (Ver == 2U) {
    uint32_t PoolCount = 0U;
    if (!TplReadLE(Data, Len, Pos, PoolCount) || PoolCount > 65536U) return Fail(24U);
    Pool.reserve(PoolCount);
    for (uint32_t P = 0U; P < PoolCount; ++P) {
      uint32_t PLen = 0U;
      const uint8_t* PPtr = nullptr;
      if (!TplReadLE(Data, Len, Pos, PLen) || PLen == 0U || PLen > 65536U ||
          !TplReadBytes(Data, Len, Pos, PLen, PPtr)) return Fail(24U);
      Pool.push_back({PPtr, PLen});
    }
  }
  std::vector<SnapshotReuseState::WasmTemplateEntry> Staged;
  Staged.reserve(Count);
  size_t TotalBytes = 0U;
  for (uint32_t I = 0U; I < Count; ++I) {
    SnapshotReuseState::WasmTemplateEntry E {};
    uint64_t CSDeltaU = 0ULL;
    uint32_t Flags = 0U, P1Len = 0U, P2Len = 0U, WLen = 0U, RCount = 0U, MCount = 0U;
    if (!TplReadLE(Data, Len, Pos, E.ModeHash) ||
        !TplReadLE(Data, Len, Pos, E.EntryPageOff) ||
        !TplReadLE(Data, Len, Pos, E.BasePC) ||
        !TplReadLE(Data, Len, Pos, E.P2Base) ||
        !TplReadLE(Data, Len, Pos, CSDeltaU) ||
        !TplReadLE(Data, Len, Pos, Flags) ||
        !TplReadLE(Data, Len, Pos, E.DecodedInsns) ||
        !TplReadLE(Data, Len, Pos, E.DecodedBytes) ||
        !TplReadLE(Data, Len, Pos, E.PostBlockCount) ||
        !TplReadLE(Data, Len, Pos, E.PostTotalOps) ||
        !TplReadLE(Data, Len, Pos, E.SnapshotMarkerFlags) ||
        !TplReadLE(Data, Len, Pos, E.VerP2Offset) ||
        !TplReadLE(Data, Len, Pos, E.VerP2Span) ||
        !TplReadLE(Data, Len, Pos, P1Len) ||
        !TplReadLE(Data, Len, Pos, P2Len) ||
        !TplReadLE(Data, Len, Pos, WLen) ||
        !TplReadLE(Data, Len, Pos, RCount) ||
        !TplReadLE(Data, Len, Pos, MCount)) return Fail(9U);
    if ((Flags & ~3U) != 0U ||
        (E.SnapshotMarkerFlags & ~(kSnapshotMarkerIsolatedRmw | kSnapshotMarkerIsolatedSplitStore)) != 0U ||
        E.DecodedInsns == 0U ||
        P1Len == 0U || P1Len > 65536U || P2Len > 65536U ||
        WLen < 8U || WLen > 256U * 1024U || RCount > 4096U || MCount > 256U) return Fail(10U);
    E.HasPage2 = (Flags & 1U) != 0U;
    E.HasCallSite = (Flags & 2U) != 0U;
    E.CallSiteTargetDelta = std::bit_cast<int64_t>(CSDeltaU);
    if (!E.HasCallSite && E.CallSiteTargetDelta != 0) return Fail(11U);
    if (!E.HasPage2) {
      if (P2Len != 0U || E.VerP2Offset != 0U || E.VerP2Span != 0U || E.EntryPageOff != 0ULL) {
        return Fail(12U);
      }
    } else {
      if ((E.P2Base & 4095ULL) != 0ULL || E.EntryPageOff != (E.BasePC & 4095ULL) ||
          E.VerP2Offset > P2Len || E.VerP2Span > P2Len - E.VerP2Offset) {
        return Fail(13U);
      }
    }
    const size_t EntryBytes = static_cast<size_t>(P1Len) + static_cast<size_t>(P2Len) + static_cast<size_t>(WLen);
    if (TotalBytes > g_snap_reuse.TemplateMaxBytes || EntryBytes > g_snap_reuse.TemplateMaxBytes - TotalBytes) {
      return Fail(14U);
    }
    const uint8_t* NormP = nullptr;
    const uint8_t* P1P = nullptr;
    const uint8_t* P2P = nullptr;
    const uint8_t* WP = nullptr;
    if (!TplReadBytes(Data, Len, Pos, 32U, NormP)) return Fail(15U);
    if (Ver == 2U) {
      uint32_t Pid = 0U, Poff = 0U;
      if (!TplReadLE(Data, Len, Pos, Pid) || !TplReadLE(Data, Len, Pos, Poff)) return Fail(25U);
      if (Pid >= Pool.size() || Poff > Pool[Pid].Len || P1Len > Pool[Pid].Len - Poff) return Fail(25U);
      P1P = Pool[Pid].Ptr + Poff;
      if (P2Len > 0U) {
        if (!TplReadLE(Data, Len, Pos, Pid) || !TplReadLE(Data, Len, Pos, Poff)) return Fail(25U);
        if (Pid >= Pool.size() || Poff > Pool[Pid].Len || P2Len > Pool[Pid].Len - Poff) return Fail(25U);
        P2P = Pool[Pid].Ptr + Poff;
      }
      if (!TplReadBytes(Data, Len, Pos, WLen, WP)) return Fail(15U);
    } else {
      if (!TplReadBytes(Data, Len, Pos, P1Len, P1P) ||
          !TplReadBytes(Data, Len, Pos, P2Len, P2P) ||
          !TplReadBytes(Data, Len, Pos, WLen, WP)) return Fail(15U);
    }
    static constexpr uint8_t kWasmHdr[8] = {0x00, 'a', 's', 'm', 0x01, 0x00, 0x00, 0x00};
    if (std::memcmp(WP, kWasmHdr, 8U) != 0) return Fail(16U);
    std::memcpy(E.MarkerNormBits, NormP, 32U);
    E.P1Offset = 0U;
    E.P2Offset = 0U;
    E.P1Len = P1Len;
    E.P2Len = P2Len;
    E.WLen = WLen;
    E.Blob.resize(EntryBytes);
    std::memcpy(E.Blob.data(), P1P, P1Len);
    if (P2Len > 0U) std::memcpy(E.Blob.data() + P1Len, P2P, P2Len);
    std::memcpy(E.Blob.data() + P1Len + P2Len, WP, WLen);
    E.Relocs.reserve(RCount);
    for (uint32_t R = 0U; R < RCount; ++R) {
      uint32_t ModOff = 0U;
      uint64_t DeltaU = 0ULL;
      if (!TplReadLE(Data, Len, Pos, ModOff) || !TplReadLE(Data, Len, Pos, DeltaU)) return Fail(17U);
      if (ModOff == 0U || ModOff + 10U > WLen || E.WasmData()[ModOff - 1U] != 0x42U) return Fail(18U);
      const int64_t Delta = std::bit_cast<int64_t>(DeltaU);
      uint8_t ExpectedSlot[10];
      CodeEmitter::CodeBuffer::EncodeSLEB128Fixed10(
          ExpectedSlot, std::bit_cast<int64_t>(E.BasePC + static_cast<uint64_t>(Delta)));
      if (std::memcmp(E.WasmData() + ModOff, ExpectedSlot, 10U) != 0) return Fail(19U);
      E.Relocs.push_back({ModOff, Delta});
    }
    const uint8_t* MP = nullptr;
    if (!TplReadBytes(Data, Len, Pos, static_cast<size_t>(MCount) * sizeof(uint32_t), MP)) return Fail(20U);
    E.MarkerCount = MCount;
    if (MCount > 0U) {
      E.MarkerOffsets.resize(MCount);
      std::memcpy(E.MarkerOffsets.data(), MP, static_cast<size_t>(MCount) * sizeof(uint32_t));
      if (!E.HasPage2) {
        if (E.MarkerOffsets[0] != 0U || E.MarkerOffsets[0] >= P1Len) return Fail(21U);
        for (uint32_t M = 1U; M < MCount; ++M) {
          if (E.MarkerOffsets[M] <= E.MarkerOffsets[M - 1U] || E.MarkerOffsets[M] >= P1Len) {
            return Fail(22U);
          }
        }
      }
    }
    TotalBytes += EntryBytes;
    E.Alive = true;
    E.Ref = false;
    E.BucketPos = SnapshotReuseState::kTplNull;
    E.LruPrev = SnapshotReuseState::kTplNull;
    E.LruNext = SnapshotReuseState::kTplNull;
    Staged.push_back(std::move(E));
  }
  if (Pos != Len) return Fail(23U);
  SnapshotTemplateClear();
  g_snap_reuse.Templates.swap(Staged);
  g_snap_reuse.TemplatePrefixIdx.reserve(g_snap_reuse.Templates.size());
  for (size_t Slot = 0U; Slot < g_snap_reuse.Templates.size(); ++Slot) {
    auto& E = g_snap_reuse.Templates[Slot];
    const uint32_t PLen = E.P1Len < 8U ? E.P1Len : 8U;
    g_snap_reuse.TemplatePrefixLenMask |= static_cast<uint16_t>(1U << PLen);
    const uint64_t BKey = SnapshotTemplateBucketKey(
        E.ModeHash, E.HasPage2, E.BasePC, E.P1Data(), PLen);
    SnapshotTemplateBucketInsert(Slot, BKey);
    SnapshotTemplateLruPushFront(Slot);
  }
  g_snap_reuse.TemplateLiveCount = g_snap_reuse.Templates.size();
  g_snap_reuse.TemplateBytes = TotalBytes;
  g_snap_reuse.Imported = static_cast<uint64_t>(Count);
  g_snap_reuse.ImportStage.clear();
  g_snap_reuse.ImportStage.shrink_to_fit();
  return 1ULL;
}

uint64_t snapshot_reuse_export_wire() {
  g_snap_reuse.ExportWire.clear();
  if (!g_snap_reuse.Session) return 0ULL;
  uint64_t Seq = 0ULL;
  if (!g_snap_reuse.Session->ExportDeltaBlobPoolLZ(0ULL, g_snap_reuse.ExportWire, &Seq)) {
    g_snap_reuse.ExportWire.clear();
    return 0ULL;
  }
  return static_cast<uint64_t>(g_snap_reuse.ExportWire.size());
}

uint64_t snapshot_reuse_export_ptr() {
  return g_snap_reuse.ExportWire.empty()
      ? 0ULL
      : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(g_snap_reuse.ExportWire.data()));
}

uint64_t snapshot_reuse_import_stage(uint32_t Len) {
  if (Len == 0U || Len > 32U * 1024U * 1024U) return 0ULL;
  g_snap_reuse.ImportStage.resize(Len);
  return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(g_snap_reuse.ImportStage.data()));
}

uint64_t snapshot_reuse_import_commit() {
  if (!g_snap_reuse.Session || g_snap_reuse.ImportStage.empty()) {
    ++g_snap_reuse.ImportFailed;
    return 0ULL;
  }
  size_t Imp = 0U;
  const bool Ok = g_snap_reuse.Session->ImportBatch(
      g_snap_reuse.ImportStage.data(), g_snap_reuse.ImportStage.size(), &Imp, g_snap_reuse.SessionId);
  g_snap_reuse.ImportStage.clear();
  g_snap_reuse.ImportStage.shrink_to_fit();
  if (!Ok) {
    ++g_snap_reuse.ImportFailed;
    return 0ULL;
  }
  g_snap_reuse.Imported = static_cast<uint64_t>(Imp);
  return 1ULL;
}

uint64_t snapshot_reuse_invalidate(uint64_t Base, uint32_t Size) {
  SnapshotTemplateClear();
  if (!g_snap_reuse.Session) return 0ULL;
  if (Size == 0U) {
    return static_cast<uint64_t>(g_snap_reuse.Session->InvalidateAll());
  }
  return static_cast<uint64_t>(g_snap_reuse.Session->InvalidateByPageRange(Base, Size));
}

uint64_t snapshot_reuse_stat(uint32_t Idx) {
  switch (Idx) {
  case 0U: return g_snap_reuse.Lookups;
  case 1U: return g_snap_reuse.Hits;
  case 2U: return g_snap_reuse.Misses;
  case 3U: return g_snap_reuse.Skipped;
  case 4U: return g_snap_reuse.Decodes;
  case 5U: return g_snap_reuse.Recorded;
  case 6U: return g_snap_reuse.RecordRejects;
  case 7U: return g_snap_reuse.Session ? static_cast<uint64_t>(g_snap_reuse.Session->Size()) : 0ULL;
  case 8U: return g_snap_reuse.Session ? g_snap_reuse.Session->CacheStats().Evictions : 0ULL;
  case 9U: return g_snap_reuse.VerifyExact;
  case 10U: return g_snap_reuse.VerifyMismatch;
  case 11U: return g_snap_reuse.Imported;
  case 12U: return g_snap_reuse.ImportFailed;
  case 13U: return static_cast<uint64_t>(g_snap_reuse.ExportWire.size());
  case 14U: return (g_snap_reuse.Session && g_snap_reuse.Session->VerifyInternalInvariants()) ? 1ULL : 0ULL;
  case 15U: return g_snap_reuse.P2Skips;
  case 16U: return g_snap_reuse.VerifyP2Aborts;
  case 17U: return g_snap_reuse.Status5Aborts;
  case 18U: return g_snap_reuse.P1Hits;
  case 19U: return g_snap_reuse.P2Hits;
  case 20U: return g_snap_reuse.P2Recorded;
  case 21U: return g_snap_reuse.P2PeekHits;
  case 22U: return g_snap_reuse.TemplateHits;
  case 23U: return g_snap_reuse.TemplateMisses;
  case 24U: return g_snap_reuse.TemplateRecorded;
  case 25U: return g_snap_reuse.TemplateDeclines;
  case 26U: return g_snap_reuse.CodegenCallsSaved;
  case 27U: return g_snap_reuse.TemplateVerifyExact;
  case 28U: return g_snap_reuse.TemplateVerifyMismatch;
  case 29U: return g_snap_reuse.TemplateEvictions;
  case 30U: return g_snap_reuse.LastTplImportReject;
  case 31U: return g_snap_reuse.TemplateP2Peeks;
  case 32U: return static_cast<uint64_t>(g_snap_reuse.TemplateBytes);
  case 33U: return static_cast<uint64_t>(g_snap_reuse.TemplateLiveCount);
  default: return 0ULL;
  }
}

uint64_t snapshot_reuse_rej_count(uint32_t Reason) {
  return Reason < 32U ? g_snap_reuse.DiagRejCounts[Reason] : 0ULL;
}
uint64_t snapshot_reuse_tpl_decline_count(uint32_t Reason) {
  return Reason < 8U ? g_snap_reuse.TemplateDeclineReasons[Reason] : 0ULL;
}
uint64_t snapshot_reuse_tpl_d0_sub_count(uint32_t Reason) {
  return Reason < 5U ? g_snap_reuse.TemplateD0Sub[Reason] : 0ULL;
}
} // namespace Wafex::GuestIR
#endif

namespace Wafex::GuestIR {

namespace {
class DummySignalDelegator final : public FEXCore::SignalDelegator {};

class DummySyscallHandler final : public FEXCore::HLE::SyscallHandler {
public:
  struct MappedRange {
    uint64_t Base {0};
    uint64_t Size {0};
  };
  std::vector<MappedRange> Ranges;

  void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState*, uint64_t Address) override {
    for (const auto& R : Ranges) {
      if (Address >= R.Base && Address - R.Base < R.Size) {
        return {R.Base, R.Size, false};
      }
    }
#if defined(WAFEX_SNAPSHOT_COMPILER)
    if (snapshot_branch_page_allowed()) {
      (void)snapshot_try_request_branch_page(Address);
    }
#endif
    return {0, 0, false};
  }
  std::optional<FEXCore::ExecutableFileSectionInfo>
  LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t) override {
    return std::nullopt;
  }
};

#if defined(WAFEX_SNAPSHOT_COMPILER)
// Locate a load/store pair in one guest instruction before reporting or
// lowering the block. FEX can discard a preceding flag producer if the
// arithmetic overwrites its flags. Regenerate the prefix to make it live.
uint32_t SnapshotLimit(const FEXCore::IR::IRListView& View, uint32_t Count, bool AllowAlignedFaultInMultiblock = false) {
  using namespace FEXCore::IR;
  uint32_t Position = 0;
  const IROp_WasmLoadMemTSO* Load = nullptr;
  Ref LoadBlock = nullptr;
  bool PlainLoad = false;
  uint32_t StoreMemCount = 0;
  OpSize FirstStoreSize = OpSize::i8Bit;
  OpSize SecondStoreSize = OpSize::i8Bit;
  bool HasStoreMemPair = false;
  bool HasCheckAlignment = false;
  bool SawRmwInInsn = false;
  bool SawOtherMemInInsn = false;
  set_isolated_split_store(false);
  for (auto [Block, Header] : View.GetBlocks()) {
    (void)Header;
    for (auto [Node, Op] : View.GetCode(Block)) {
      switch (Op->Op) {
      case OP_GUESTOPCODE:
        ++Position;
        Load = nullptr;
        LoadBlock = nullptr;
        PlainLoad = false;
        StoreMemCount = 0;
        FirstStoreSize = OpSize::i8Bit;
        SecondStoreSize = OpSize::i8Bit;
        HasStoreMemPair = false;
        HasCheckAlignment = false;
        SawRmwInInsn = false;
        SawOtherMemInInsn = false;
        break;
      case OP_PUSHTWO:
      case OP_POPTWO:
        // Post-RA pairing can move either access across an instruction
        // marker. Isolate to a single instruction boundary rather than
        // dropping the block when Count == 1.
        if (Count > 1) return Position <= 1 ? 1 : Position - 1;
        break;
      case OP_WASMLOADMEM:
        if (SawRmwInInsn && Count > 1) return Position <= 1 ? 1 : Position - 1;
        PlainLoad = true;
        break;
      case OP_LOADMEM:
      case OP_LOADMEMPAIR:
        if (SawRmwInInsn && Count > 1) return Position <= 1 ? 1 : Position - 1;
        SawOtherMemInInsn = true;
        break;
      case OP_WASMVLOADVECTORELEMENT:
        // FLDT splits an 80-bit load into WasmLoadMem (8B) + element load (2B).
        // Keep the instruction isolated so a faulting second page cannot commit
        // partial prefix state.
        if ((PlainLoad || SawRmwInInsn) && Count > 1) return Position <= 1 ? 1 : Position - 1;
        break;
      case OP_LOADNAMEDVECTORCONSTANT: {
        // Synthesized inline via SystemImports.NamedVectorConstants so
        // standalone ExternalMM frames need no runtime constant-pool pointer.
        const auto Constant = View.GetOp<IROp_LoadNamedVectorConstant>(Node)->Constant;
        if (Constant != NamedVectorConstant::NAMED_VECTOR_ZERO &&
            static_cast<uint32_t>(Constant) >= static_cast<uint32_t>(NamedVectorConstant::NAMED_VECTOR_CONST_POOL_MAX))
          return 0;
        break;
      }
      case OP_STOREMEM:
        ++StoreMemCount;
        if (StoreMemCount == 1) FirstStoreSize = Op->Size;
        else if (StoreMemCount == 2) SecondStoreSize = Op->Size;
        // FSTPT splits an 80-bit store into two StoreMem ops (8B + 2B), and
        // MOVS pairs a load with a store. Isolate so prefix state stays exact
        // and the first store can pre-probe the full 10-byte write span.
        if ((PlainLoad || StoreMemCount > 1 || SawRmwInInsn) && Count > 1) return Position <= 1 ? 1 : Position - 1;
        break;
      case OP_STOREMEMPAIR:
        if (SawRmwInInsn && Count > 1) return Position <= 1 ? 1 : Position - 1;
        HasStoreMemPair = true;
        break;
      case OP_PUSH:
        // Indirect memory CALL reads its target before pushing the return
        // address. Neither fault may commit a new RSP.
        if ((Load || SawRmwInInsn) && Count > 1) return Position <= 1 ? 1 : Position - 1;
        SawOtherMemInInsn = true;
        break;
      case OP_MEMSET:
      case OP_MEMCPY:
        // C1-w144: Allow REP MOVS/STOS continuation inside multiblocks (ExternalMM
        // handles Count>=4 atomically per page via WafexMemoryBulkCopy/BulkSet with
        // exact partial RCX/RSI/RDI/DF progress via EmitRepMovsProgress/EmitRepStosProgress
        // and SnapshotCompleted/SnapshotRip via EmitBulkSnapshotLocation/EmitSnapshotFault).
        if (AllowAlignedFaultInMultiblock && Count > 1 && !SawRmwInInsn) break;
        if (Count > 1) return Position <= 1 ? 1 : Position - 1;
        break;
      case OP_WASMCHECKALIGNMENT:
        HasCheckAlignment = true;
        if (AllowAlignedFaultInMultiblock && !SawRmwInInsn) break;
        [[fallthrough]];
      case OP_DIV:
      case OP_UDIV:
      case OP_BREAK:
      case OP_WASMX87WAIT:
      case OP_WASMCHECKX87PENDINGINVALID:
        // Synchronous faults do not retire the faulting instruction. Keep
        // preceding state live and committed even if the op would kill flags.
        if (Count > 1) return Position <= 1 ? 1 : Position - 1;
        break;
      case OP_WASMLOADMEMTSO:
        if ((Load || SawRmwInInsn) && Count > 1) return Position <= 1 ? 1 : Position - 1;
        Load = View.GetOp<IROp_WasmLoadMemTSO>(Node);
        LoadBlock = Block;
        break;
      case OP_STOREMEMTSO: {
        if (SawRmwInInsn && Count > 1) return Position <= 1 ? 1 : Position - 1;
        if (!Load || !Position) break;
        const auto* Store = View.GetOp<IROp_StoreMemTSO>(Node);
        const bool IsScalarGprRmw =
          Load->Class == RegClass::GPR && Store->Class == RegClass::GPR &&
          Load->Header.Size == Op->Size &&
          (Op->Size == OpSize::i8Bit || Op->Size == OpSize::i16Bit ||
           Op->Size == OpSize::i32Bit || Op->Size == OpSize::i64Bit);
        if (AllowAlignedFaultInMultiblock && Count > 1 && Position >= 1 && IsScalarGprRmw &&
            LoadBlock == Block && !PlainLoad && StoreMemCount == 0 &&
            !HasStoreMemPair && !HasCheckAlignment && !SawOtherMemInInsn) {
          // C1-w143: Lift H1-w296 Position==1 guard now that both
          // DeadFlagCalculationElimination (RedundantFlagCalculationElimination.cpp)
          // and NormalizeWasmDeadFlagALU (BranchFoldingPass.cpp) preserve all
          // prefix flags live across paired OP_WASMLOADMEMTSO + OP_STOREMEMTSO.
          // IRCompiler validates write permission on LoadMemTSO (WriteMru/ProbeWriteSpan
          // fast path, ReadForWrite cold fallback with err_code|=2) before any
          // register/flag mutation, and StoreMemTSO triggers SharedSmcColdExit on
          // any self-modifying code page.
          Load = nullptr;
          LoadBlock = nullptr;
          SawRmwInInsn = true;
          break;
        }
        if (Count > 1) return Position == 1 ? 1 : Position - 1;
        if (!IsScalarGprRmw) return 0;
        set_isolated_rmw(true);
        break;
      }
      default: break;
      }
    }
  }
  // Only enable FSTPT split-store 64-bit base+8 preservation when the entire
  // isolated instruction is exactly an 8B + 2B StoreMem pair (never FXSAVE,
  // whose leading FCW/FSW/FTW/FOP 2B stores would read uninitialized
  // SnapshotRmwAddress + 8 == 0x8).
  if (Count == 1 && !PlainLoad && StoreMemCount == 2 &&
      FirstStoreSize == OpSize::i64Bit && SecondStoreSize == OpSize::i16Bit &&
      !HasStoreMemPair && !HasCheckAlignment) {
    set_isolated_split_store(true);
  }
  return Count;
}
#endif

#if defined(WAFEX_SNAPSHOT_COMPILER)
// FEX can emit a trailing OP_GUESTOPCODE right before exiting on an
// unimplemented instruction (e.g. AVX-512 / xtest) without incrementing
// Generated.TotalInstructions. Prove that no guest semantic op follows it
// before suppressing the dangling exit marker.
bool IsDanglingExitMarker(const FEXCore::IR::IRListView& IR,
                          FEXCore::IR::Ref StartBlock,
                          FEXCore::IR::Ref MarkerNode) {
  using namespace FEXCore::IR;
  bool PassedMarker = false;
  for (auto [BlockNode, BlockHeader] : IR.GetBlocks()) {
    (void)BlockHeader;
    if (!PassedMarker && BlockNode != StartBlock) continue;
    for (auto [CodeNode, Op] : IR.GetCode(BlockNode)) {
      if (!PassedMarker) {
        if (CodeNode == MarkerNode) PassedMarker = true;
        continue;
      }
      switch (Op->Op) {
      case OP_INLINEENTRYPOINTOFFSET:
      case OP_ENTRYPOINTOFFSET:
      case OP_CARRYINVERT:
      case OP_STORECONTEXT:
      case OP_STORECONTEXTPAIR:
      case OP_INLINECONSTANT:
      case OP_CONSTANT:
      case OP_INVALIDATEFLAGS:
      case OP_EXITFUNCTION:
      case OP_ENDBLOCK:
        break;
      default:
        return false;
      }
    }
  }
  return PassedMarker;
}
#endif

void CollectIRTelemetry(const FEXCore::IR::IRListView& IR, IRPassTelemetry& Out, bool IsPost,
                        uint32_t ExpectedDecoded = 0, bool EmitSnapshotMarkers = false) {
  uint32_t SubNZCV = 0;
  uint32_t AddWithFlags = 0;
  uint32_t NZCVSelect = 0;
  uint32_t LoadContext = 0;
  uint32_t WasmBitSelect = 0;
  uint32_t WasmExtendALU = 0;
  uint32_t WasmMinMax = 0;
  uint32_t WasmAbs = 0;
  uint32_t WasmThreeWayCmp = 0;
  uint32_t WasmXorMul = 0;
  uint32_t WasmMaskALU = 0;
  uint32_t TotalOps = 0;
#if defined(WAFEX_SNAPSHOT_COMPILER)
  const bool PostDispatchSnapshot = IsPost && dispatch_snapshot();
  const bool EmitPostSnapshotMarkers = EmitSnapshotMarkers && PostDispatchSnapshot && memory_snapshot();
  const bool RecordPostSnapshotOperations = PostDispatchSnapshot && report_snapshot_operations();
  // Track only the flag writers admitted by the straight-line memory
  // profile. FEX normalizes carry at ordinary exits, after a possible miss.
  bool NormalizeCarry = false;
  uint32_t EmittedMarkers = 0;
#endif

  for (auto [BlockNode, BlockHeader] : IR.GetBlocks()) {
    (void)BlockHeader;
    for (auto [CodeNode, Op] : IR.GetCode(BlockNode)) {
      (void)CodeNode;
      ++TotalOps;
#if defined(WAFEX_SNAPSHOT_COMPILER)
      if (EmitPostSnapshotMarkers) {
        switch (Op->Op) {
        case FEXCore::IR::OP_ANDWITHFLAGS:
        case FEXCore::IR::OP_TESTNZ:
        case FEXCore::IR::OP_ADDWITHFLAGS: NormalizeCarry = true; break;
        case FEXCore::IR::OP_SUBWITHFLAGS: NormalizeCarry = false; break;
        case FEXCore::IR::OP_CARRYINVERT: NormalizeCarry = !NormalizeCarry; break;
        case FEXCore::IR::OP_RMIFNZCV:
          if ((IR.GetOp<FEXCore::IR::IROp_RmifNZCV>(CodeNode)->Mask & 0x2u) != 0) {
            NormalizeCarry = false;
          }
          break;
        case FEXCore::IR::OP_GUESTOPCODE:
          if (ExpectedDecoded != 0 && EmittedMarkers == ExpectedDecoded &&
              IsDanglingExitMarker(IR, BlockNode, CodeNode)) {
            break;
          }
          record_snapshot_marker(IR.GetOp<FEXCore::IR::IROp_GuestOpcode>(CodeNode)->GuestEntryOffset, NormalizeCarry);
          ++EmittedMarkers;
          break;
        default: break;
        }
      }
      if (RecordPostSnapshotOperations) {
        const auto Name = FEXCore::IR::GetName(Op->Op);
        record_snapshot_op(Name.data(), Name.size());
      }
#endif
      switch (Op->Op) {
      case FEXCore::IR::IROps::OP_SUBNZCV: ++SubNZCV; break;
      case FEXCore::IR::IROps::OP_ADDWITHFLAGS: ++AddWithFlags; break;
      case FEXCore::IR::IROps::OP_NZCVSELECT: ++NZCVSelect; break;
      case FEXCore::IR::IROps::OP_LOADCONTEXT: ++LoadContext; break;
      case FEXCore::IR::IROps::OP_WASMBITSELECT: ++WasmBitSelect; break;
      case FEXCore::IR::IROps::OP_WASMEXTENDALU: ++WasmExtendALU; break;
      case FEXCore::IR::IROps::OP_WASMMINMAX: ++WasmMinMax; break;
      case FEXCore::IR::IROps::OP_WASMABS: ++WasmAbs; break;
      case FEXCore::IR::IROps::OP_WASMTHREEWAYCMP: ++WasmThreeWayCmp; break;
      case FEXCore::IR::IROps::OP_WASMXORMUL: ++WasmXorMul; break;
      case FEXCore::IR::IROps::OP_WASMMASKALU: ++WasmMaskALU; break;
      default: break;
      }
    }
  }

  if (!IsPost) {
    Out.PreBlockCount = IR.GetHeader()->BlockCount;
    Out.PreSubNZCVCount = SubNZCV;
    Out.PreAddWithFlagsCount = AddWithFlags;
    Out.PreNZCVSelectCount = NZCVSelect;
    Out.PreLoadContextCount = LoadContext;
    Out.PreTotalOps = TotalOps;
  } else {
    Out.PostBlockCount = IR.GetHeader()->BlockCount;
    Out.PostSubNZCVCount = SubNZCV;
    Out.PostAddWithFlagsCount = AddWithFlags;
    Out.PostNZCVSelectCount = NZCVSelect;
    Out.PostLoadContextCount = LoadContext;
    Out.PostTotalOps = TotalOps;
    Out.PostWasmBitSelectCount = WasmBitSelect;
    Out.PostWasmExtendALUCount = WasmExtendALU;
    Out.PostWasmMinMaxCount = WasmMinMax;
    Out.PostWasmAbsCount = WasmAbs;
    Out.PostWasmThreeWayCmpCount = WasmThreeWayCmp;
    Out.PostWasmXorMulCount = WasmXorMul;
    Out.PostWasmMaskALUCount = WasmMaskALU;
    Out.PostRA = IR.PostRA();
  }
}
} // namespace

struct GuestIRCompiler::Impl {
  struct HostMapping {
    uint64_t BasePC {0};
    size_t CodeSize {0};
    void* MapAddr {nullptr};
    size_t MapLen {0};
  };

  DummySignalDelegator SignalDelegator;
  DummySyscallHandler SyscallHandler;
  fextl::unique_ptr<FEXCore::Context::Context> Context;
  FEXCore::Context::ContextImpl* CtxImpl {nullptr};
  FEXCore::Core::InternalThreadState* Thread {nullptr};
  std::vector<HostMapping> HostMappings;
  FEXCore::Core::CPUState::gdt_segment GDT[32] {};
  bool X86GdtInitialized {false};

#if defined(WAFEX_FRONTEND_REUSE_HOOK)
  // Z3 W497: opt-in cross-process frontend reuse, enabled ONLY when
  // WAFEX_FRONTEND_REUSE_DIR is set (one getenv per compiler, zero work when
  // unset). For eligible x86-64 regions it skips FEX decode + IR passes + RA
  // when the exact guest bytes, compile options and build/epoch provenance
  // match an entry recorded by an earlier process, rebinding PCs to this
  // process's load base. Wasm emission always runs locally against the live
  // imports; no host pointers, grants or instance state are persisted.
  struct FrontendReuseState {
    bool Initialized {false};
    bool Enabled {false};
    bool Write {false};
    bool Verify {false};
    bool QueryArmed {false};
    bool TailChaining {false};
    bool Hoist {false};
    bool Elide {false};
    bool InlineTLB {false};
    bool Mem32 {false};
    uint64_t MemoryPages {0};
    uint64_t EpochKey {0};
    std::string WirePath;
    std::string StatsPath;
    std::unique_ptr<ColdProbeFallbackReuseSession> Session;
    CapturedIRListSnapshot Scratch;
    uint64_t Lookups {0}, Hits {0}, Misses {0}, Skipped {0}, Decodes {0};
    uint64_t Recorded {0}, RecordRejects {0}, Imported {0}, ImportFailed {0};
    uint64_t VerifyExact {0}, VerifyMismatch {0};
    uint64_t DiagMaskNonZero {0};
    uint32_t DiagRejCounts[32] {};
    std::string DiagFirstRej;
    double ImportMs {0.0}, LookupMs {0.0}, FrontendMs {0.0}, ExportMs {0.0};
    size_t WireBytes {0};
  } Reuse;
  static constexpr uint64_t kReuseSessionId = 0x5A33F00DULL;

  static double ReuseMsSince(std::chrono::steady_clock::time_point T0) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - T0).count() / 1e6;
  }

  void InitFrontendReuse() {
    if (Reuse.Initialized) return;
    Reuse.Initialized = true;
    const char* Dir = std::getenv("WAFEX_FRONTEND_REUSE_DIR");
    if (!Dir || !*Dir) return;
    Reuse.WirePath = std::string(Dir) + "/frontend-reuse.wire";
    const char* W = std::getenv("WAFEX_FRONTEND_REUSE_WRITE");
    Reuse.Write = W && W[0] == '1';
    const char* V = std::getenv("WAFEX_FRONTEND_REUSE_VERIFY");
    Reuse.Verify = V && V[0] == '1';
    uint64_t Epoch = 1ULL;
    if (const char* E = std::getenv("WAFEX_FRONTEND_REUSE_EPOCH"); E && *E) Epoch = std::strtoull(E, nullptr, 0);
    size_t Cap = 4096U;
    if (const char* C = std::getenv("WAFEX_FRONTEND_REUSE_CAP"); C && *C) {
      Cap = static_cast<size_t>(std::strtoull(C, nullptr, 0));
      if (Cap == 0U) Cap = 4096U;
    }
    if (const char* S = std::getenv("WAFEX_FRONTEND_REUSE_STATS"); S && *S) Reuse.StatsPath = S;
    // Provenance: bind entries to this exact build and the opt-in epoch. Any
    // other build or epoch fails the CodePageEpoch match and simply misses.
    uint64_t H = 0xCBF29CE484222325ULL;
    const char* const Parts[] = {__DATE__, __TIME__, "z3-w497-frontend-reuse-v1"};
    for (const char* P : Parts) {
      for (; *P; ++P) {
        H ^= static_cast<uint8_t>(*P);
        H *= 0x100000001B3ULL;
      }
    }
    H ^= Epoch;
    H *= 0x100000001B3ULL;
    Reuse.EpochKey = H | 1ULL;
    Reuse.Session = std::make_unique<ColdProbeFallbackReuseSession>(Cap, 64ULL * 1024ULL * 1024ULL);
    Reuse.Session->SetExportWireMode(ColdProbeFallbackReuseSession::ExportWireMode::RawFast);
    if (const char* MB = std::getenv("WAFEX_GUEST_ELF_MULTIBLOCK"); MB && MB[0] == '1') {
      Reuse.Session->SetEnablePieSyscallRebind(true);
    }
    Reuse.Enabled = true;
    if (FILE* F = std::fopen(Reuse.WirePath.c_str(), "rb")) {
      std::vector<uint8_t> Wire;
      if (std::fseek(F, 0, SEEK_END) == 0) {
        const long Len = std::ftell(F);
        if (Len > 0 && std::fseek(F, 0, SEEK_SET) == 0) {
          Wire.resize(static_cast<size_t>(Len));
          if (std::fread(Wire.data(), 1U, Wire.size(), F) != Wire.size()) Wire.clear();
        }
      }
      std::fclose(F);
      if (!Wire.empty()) {
        const auto T0 = std::chrono::steady_clock::now();
        size_t Imp = 0U;
        // Atomic and fail-closed: a corrupt/tampered wire leaves the session empty.
        if (Reuse.Session->ImportBatch(Wire.data(), Wire.size(), &Imp, kReuseSessionId)) {
          Reuse.Imported = Imp;
        } else {
          ++Reuse.ImportFailed;
        }
        Reuse.ImportMs = ReuseMsSince(T0);
      }
    }
  }

  void FinishFrontendReuse() {
    if (!Reuse.Enabled || !Reuse.Session) return;
    if (Reuse.Write && Reuse.Recorded > 0U) {
      const auto T0 = std::chrono::steady_clock::now();
      std::vector<uint8_t> Wire;
      uint64_t Seq = 0ULL;
      if (Reuse.Session->ExportDeltaBlobPoolLZ(0ULL, Wire, &Seq) && !Wire.empty()) {
        const std::string Tmp = Reuse.WirePath + ".tmp." + std::to_string(static_cast<long>(::getpid()));
        if (FILE* F = std::fopen(Tmp.c_str(), "wb")) {
          const bool WriteOk = std::fwrite(Wire.data(), 1U, Wire.size(), F) == Wire.size();
          const bool CloseOk = std::fclose(F) == 0;
          if (WriteOk && CloseOk && std::rename(Tmp.c_str(), Reuse.WirePath.c_str()) == 0) {
            Reuse.WireBytes = Wire.size();
          } else {
            std::remove(Tmp.c_str());
          }
        }
      }
      Reuse.ExportMs = ReuseMsSince(T0);
    }
    if (!Reuse.StatsPath.empty()) {
      const auto Aud = Reuse.Session->GetDiffPCCollisionAudit();
      const auto Sum = Reuse.Session->GetReuseVsInstallSummary();
      std::string RejHist;
      for (uint32_t R = 0U; R < 32U; ++R) {
        if (Reuse.DiagRejCounts[R] > 0U) {
          if (!RejHist.empty()) { RejHist += ","; }
          RejHist += "r" + std::to_string(R) + ":" + std::to_string(Reuse.DiagRejCounts[R]);
        }
      }
      if (FILE* F = std::fopen(Reuse.StatsPath.c_str(), "a")) {
        std::fprintf(F,
                     "WAFEX_FRONTEND_REUSE pid=%ld lookups=%llu hits=%llu misses=%llu skipped=%llu decodes=%llu "
                     "recorded=%llu record_rejects=%llu imported=%llu import_failed=%llu import_ms=%.3f lookup_ms=%.3f "
                     "frontend_ms=%.3f export_ms=%.3f wire_bytes=%zu size=%zu cap=%zu evictions=%llu "
                     "verify_exact=%llu verify_mismatch=%llu inv_ok=%d "
                     "prefix_idx=%zu t0=%zu t1=%zu t2=%zu t3=%zu probes=%llu page_cross=%llu rebind_decl=%llu "
                     "sum_lk=%llu sum_same=%llu sum_diff=%llu sum_miss=%llu sum_decl=%llu "
                     "diag_mask_nz=%llu diag_rej_hist=%s diag_first_rej=%s\n",
                     static_cast<long>(::getpid()),
                     static_cast<unsigned long long>(Reuse.Lookups), static_cast<unsigned long long>(Reuse.Hits),
                     static_cast<unsigned long long>(Reuse.Misses), static_cast<unsigned long long>(Reuse.Skipped),
                     static_cast<unsigned long long>(Reuse.Decodes), static_cast<unsigned long long>(Reuse.Recorded),
                     static_cast<unsigned long long>(Reuse.RecordRejects), static_cast<unsigned long long>(Reuse.Imported),
                     static_cast<unsigned long long>(Reuse.ImportFailed), Reuse.ImportMs, Reuse.LookupMs,
                     Reuse.FrontendMs, Reuse.ExportMs, Reuse.WireBytes, Reuse.Session->Size(),
                     Reuse.Session->Capacity(),
                     static_cast<unsigned long long>(Reuse.Session->CacheStats().Evictions),
                     static_cast<unsigned long long>(Reuse.VerifyExact),
                     static_cast<unsigned long long>(Reuse.VerifyMismatch),
                     Reuse.Session->VerifyInternalInvariants() ? 1 : 0,
                     Aud.PrefixIndexSize, Aud.TierCounts[0], Aud.TierCounts[1], Aud.TierCounts[2], Aud.TierCounts[3],
                     static_cast<unsigned long long>(Aud.DiffPCProbes),
                     static_cast<unsigned long long>(Aud.PageCrossRejects),
                     static_cast<unsigned long long>(Aud.RebindDeclines),
                     static_cast<unsigned long long>(Sum.LookupAttempts),
                     static_cast<unsigned long long>(Sum.SamePCHits),
                     static_cast<unsigned long long>(Sum.DiffPCHits),
                     static_cast<unsigned long long>(Sum.ContentOrOptionMisses),
                     static_cast<unsigned long long>(Sum.RebindDeclines),
                     static_cast<unsigned long long>(Reuse.DiagMaskNonZero),
                     RejHist.empty() ? "none" : RejHist.c_str(),
                     Reuse.DiagFirstRej.empty() ? "none" : Reuse.DiagFirstRej.c_str());
        std::fclose(F);
      }
    }
  }

  // Eligible only when every unkeyed frontend input is in its default state.
  // Guest bytes come from this process's own mapping at the live guest PC.
  bool BuildFrontendReuseKey(const GuestRegionSpec& Region, bool EnableMultiblock, bool Compat32,
                             ColdFrontendReuseKeyView& KQ, bool& HasP2, uint64_t& P1) const {
    if (Compat32 || Region.IsThumb || !Region.LiveSpecGPRs.empty() || !Region.AllowedIndirectTargets.empty() ||
        !Region.AllowedReturnTargets.empty() || !Region.Code || Region.CodeSize == 0U ||
        Region.EntryPC < Region.BasePC || Region.EntryPC - Region.BasePC >= Region.CodeSize ||
        Region.CodeSize > UINT64_MAX - 8192ULL - Region.BasePC) {
      return false;
    }
    const uint64_t MapEnd = (Region.BasePC + Region.CodeSize + 4095ULL) & ~4095ULL;
    P1 = Region.EntryPC & ~4095ULL;
    HasP2 = (P1 + 8192ULL <= MapEnd);
    KQ = ColdFrontendReuseKeyView {};
    KQ.GuestArch = static_cast<uint8_t>(FEXCore::GuestArch::X86_64);
    KQ.EntryPC = Region.EntryPC;
    KQ.BasePC = P1;
    KQ.RegionCodeSize = 4096U;
    KQ.DecodedBytes = 4096U;
    KQ.GuestBytesPtr = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(P1));
    KQ.GuestBytesSize = 4096U;
    if (HasP2) {
      KQ.HasPage2 = true;
      KQ.Page2Base = P1 + 4096ULL;
      KQ.Page2Size = 4096U;
      KQ.Page2BytesPtr = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(P1 + 4096ULL));
      KQ.Page2BytesSize = 4096U;
    }
    KQ.MaxInstructions = Region.MaxInstructions;
    KQ.BudgetContextSafe = true;
    KQ.BudgetMemoryPages = Reuse.MemoryPages;
    KQ.AddressMode = Reuse.Mem32 ? 1U : 0U;
    KQ.EnableMultiblock = EnableMultiblock;
    KQ.EnableTailChaining = Reuse.TailChaining;
    KQ.HoistFastMemHelpers = Reuse.Hoist;
    KQ.ElideStraightlineBudgetCheck = Reuse.Elide;
    KQ.InlineExternalTLB = Reuse.InlineTLB;
    KQ.RegionKind = EnableMultiblock ? FrontendRegionKind::MultiBlockJIT : FrontendRegionKind::SingleBlockJIT;
    KQ.CodePageEpoch = Reuse.EpochKey;
    KQ.PageAuthFlags = 0x5ULL;
    KQ.SessionId = kReuseSessionId;
    return true;
  }
#endif

  bool EnsureMappedX86Region(uint64_t BasePC, const uint8_t* Code, size_t CodeSize, std::string& OutError) {
#if defined(WAFEX_SNAPSHOT_COMPILER)
    if (!bind_snapshot(BasePC, Code, CodeSize)) {
      OutError = "Invalid x86 instruction snapshot";
      return false;
    }
    SyscallHandler.Ranges.clear();
    SyscallHandler.Ranges.push_back({BasePC, CodeSize});
    uint64_t Page2Base = 0;
    size_t Page2Size = 0;
    if (!g_inline_leaf_omit_epoch && snapshot_branch_page_allowed() && snapshot_get_page2(&Page2Base, &Page2Size)) {
      SyscallHandler.Ranges.push_back({Page2Base, Page2Size});
    }
    Thread->FrontendDecoder->ResetExecutableRangeCache();
    return true;
#else
    // Reuse the allocation, not the preceding region's instruction bytes.
    // HostMappings and the decoder's executable ranges are appended together.
    for (size_t I = 0; I < HostMappings.size(); ++I) {
      auto& M = HostMappings[I];
      if (M.BasePC != BasePC) continue;
      const size_t Offset = static_cast<size_t>(BasePC & 4095ULL);
      if (Offset > M.MapLen || CodeSize > M.MapLen - Offset) {
        OutError = "Replacement x86 region exceeds its host mapping";
        return false;
      }
      auto* Dest = static_cast<uint8_t*>(M.MapAddr) + Offset;
      std::memmove(Dest, Code, CodeSize);
      if (CodeSize < M.CodeSize) {
        std::memset(Dest + CodeSize, 0, M.CodeSize - CodeSize);
      }
      M.CodeSize = CodeSize;
      SyscallHandler.Ranges[I].Size = CodeSize;
      Thread->FrontendDecoder->ResetExecutableRangeCache();
      return true;
    }
    if (CodeSize > UINT64_MAX - BasePC || BasePC + CodeSize > UINT64_MAX - 4095ULL) {
      OutError = "Invalid x86 region extent";
      return false;
    }
    const uint64_t PageBase = BasePC & ~4095ULL;
    const uint64_t PageEnd = (BasePC + CodeSize + 4095ULL) & ~4095ULL;
    const size_t MapLen = static_cast<size_t>(PageEnd - PageBase);
    void* Mapped = mmap(reinterpret_cast<void*>(PageBase), MapLen, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (Mapped == MAP_FAILED || reinterpret_cast<uintptr_t>(Mapped) != PageBase) {
      if (Mapped != MAP_FAILED) munmap(Mapped, MapLen);
      OutError = "mmap(MAP_FIXED_NOREPLACE) failed for x86_64 guest region";
      return false;
    }
    std::memcpy(reinterpret_cast<void*>(BasePC), Code, CodeSize);
    HostMappings.push_back({BasePC, CodeSize, Mapped, MapLen});
    SyscallHandler.Ranges.push_back({BasePC, CodeSize});
    return true;
#endif
  }

  void EnsureX86Gdt() {
    if (X86GdtInitialized || !Thread || !Thread->CurrentFrame) return;
    auto* Frame = Thread->CurrentFrame;
    Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = GDT;
    Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = GDT;
    Frame->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
    auto* CodeSegment = FEXCore::Core::CPUState::GetSegmentFromIndex(Frame->State, Frame->State.cs_idx);
    FEXCore::Core::CPUState::SetGDTBase(CodeSegment, 0);
    FEXCore::Core::CPUState::SetGDTLimit(CodeSegment, 0xfffff);
    Frame->State.cs_cached = FEXCore::Core::CPUState::CalculateGDTBase(*CodeSegment);
    CodeSegment->L = 1;
    CodeSegment->D = 0;
    X86GdtInitialized = true;
  }

  Impl() {
    FEXCore::Config::Initialize();
    FEXCore::Config::Load();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_SMCCHECKS, "0");
#if defined(WAFEX_FRONTEND_REUSE_HOOK)
    // Z3 W498/W499: opt-in MultiBlockJIT toggle on native GuestIRCompiler (default unset unchanged).
    if (const char* MB = std::getenv("WAFEX_GUEST_ELF_MULTIBLOCK"); MB && MB[0] == '1') {
      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    } else if (MB && MB[0] == '0') {
      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    }
#endif
#if defined(WAFEX_SNAPSHOT_COMPILER)
    // The external scheduler currently charges one decoded basic block at a time.
    if (dispatch_snapshot()) FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
#endif
    FEXCore::HostFeatures HostFeatures = FEX::FetchHostFeatures();
#if !defined(ARCHITECTURE_wasm64)
    FEX::ApplyWasmHostFeatures(HostFeatures);
#endif
    HostFeatures.SupportsCodeByteValidation = false;
    Context = FEXCore::Context::Context::CreateNewContext(HostFeatures);
    Context->SetSignalDelegator(&SignalDelegator);
    Context->SetSyscallHandler(&SyscallHandler);
    if (Context->InitCore()) {
      CtxImpl = static_cast<FEXCore::Context::ContextImpl*>(Context.get());
      Thread = Context->CreateThread();
#if defined(WAFEX_SOFTWARE_PROBE)
      BindSoftwareProbeThread(Thread);
#endif
#if !defined(ARCHITECTURE_wasm64)
      // On ARCHITECTURE_wasm64, CreateThread() constructs Wasm64JITCore (JIT.cpp:136),
      // which already calls ConfigureWasmPasses(*Thread->PassManager). Calling it again
      // here inserts a duplicate unnamed ContextAccessNormalization pass before "RA".
      if (Thread && Thread->PassManager) {
        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thread->PassManager);
      }
#endif
    }
  }

  ~Impl() {
#if defined(WAFEX_FRONTEND_REUSE_HOOK)
    FinishFrontendReuse();
#endif
    for (const auto& M : HostMappings) {
      if (M.MapAddr && M.MapAddr != MAP_FAILED) {
        munmap(M.MapAddr, M.MapLen);
      }
    }
    if (Context && Thread) {
      Context->DestroyThread(Thread);
      Thread = nullptr;
    }
    Context.reset();
    FEXCore::Config::Shutdown();
  }

  struct DirectCallSite {
    uint32_t Instructions {};
    uint32_t Bytes {};
    uint64_t Target {};
  };

#if defined(WAFEX_SNAPSHOT_COMPILER)
  // A trailing E8 byte alone is ambiguous: it can be part of a displacement
  // or immediate. Require a post-RA instruction boundary at exactly end - 5.
  void FindDirectCall(const GuestRegionSpec& Region, const FEXCore::IR::IRListView& View,
                      DirectCallSite& Site) {
    const auto& Blocks = Thread->FrontendDecoder->GetDecodedBlockInfo()->Blocks;
    if (Blocks.empty()) return;
    const auto& B = Blocks.front();
    if (B.Entry != Region.EntryPC || B.NumInstructions == 0 || B.NumInstructions >= 50 ||
        B.Size < 5 || B.Size > Region.CodeSize || B.Entry < Region.BasePC ||
        B.Entry - Region.BasePC > Region.CodeSize - B.Size) return;
    const auto Offset = B.Size - 5;
    const auto* Call = Region.Code + (B.Entry - Region.BasePC) + Offset;
    if (*Call != 0xe8) return;
    for (auto [Block, Header] : View.GetBlocks()) {
      (void)Header;
      for (auto [Node, Op] : View.GetCode(Block)) {
        if (Op->Op != FEXCore::IR::OP_GUESTOPCODE ||
            View.GetOp<FEXCore::IR::IROp_GuestOpcode>(Node)->GuestEntryOffset != Offset) continue;
        int32_t Disp {};
        std::memcpy(&Disp, Call + 1, sizeof(Disp));
        const auto Target = B.Entry + B.Size + static_cast<uint64_t>(static_cast<int64_t>(Disp));
        if (Target >= (1ULL << 47)) return;
        Site = {static_cast<uint32_t>(B.NumInstructions), static_cast<uint32_t>(B.Size), Target};
        return;
      }
    }
  }
#endif

  bool CompileSingleRegionIR(
      FEXCore::GuestArch Arch,
      const GuestRegionSpec& Region,
      const FEXCore::CPU::WasmSystemImports& Imports,
      uint32_t& OutDecodedInsns,
      IRPassTelemetry* OutTelemetry,
      FEXCore::CPU::Wasm64IRCompileResult& OutCompilation,
      std::string& OutError,
      bool EnableMultiblock = false,
      uint32_t* OutDecodedBytes = nullptr,
      bool Compat32 = false,
      [[maybe_unused]] DirectCallSite* CallSite = nullptr) {
    if (OutDecodedBytes) {
      *OutDecodedBytes = 0u;
    }
    if (!Region.Code || Region.CodeSize == 0) {
      OutError = "Empty guest code buffer";
      return false;
    }
    if (Arch == FEXCore::GuestArch::Unknown || Arch == FEXCore::GuestArch::X86_32) {
      OutError = "Unsupported guest architecture in GuestIRCompiler";
      return false;
    }

    if (Arch == FEXCore::GuestArch::X86_64) {
      if (!EnsureMappedX86Region(Region.BasePC, Region.Code, Region.CodeSize, OutError)) {
        return false;
      }
      EnsureX86Gdt();
      struct MultiblockGuard {
        FEXCore::Context::ContextImpl* Ctx {nullptr};
        bool Prev {false};
        MultiblockGuard(FEXCore::Context::ContextImpl* C, bool Enable) : Ctx(C) {
#if defined(ARCHITECTURE_wasm64)
          if (Ctx && Enable) {
            Prev = Ctx->Config.Multiblock();
            Ctx->Config.Multiblock.Set(true);
          } else {
            Ctx = nullptr;
          }
#else
          (void)Enable;
          Ctx = nullptr;
#endif
        }
        ~MultiblockGuard() {
#if defined(ARCHITECTURE_wasm64)
          if (Ctx) {
            Ctx->Config.Multiblock.Set(Prev);
          }
#endif
        }
      } MBGuard(CtxImpl, EnableMultiblock);
      // FEX decodes from CS.L, then checks the decoded mode against the
      // context in BeginFunction. Keep both in sync, including prefix retries.
      struct DecodeModeGuard {
        FEXCore::Context::ContextImpl* Ctx;
        FEXCore::Core::CPUState::gdt_segment& Code;
        bool PreviousMode;
        FEXCore::Core::CPUState::gdt_segment PreviousCode;

        DecodeModeGuard(FEXCore::Context::ContextImpl* C, FEXCore::Core::CPUState::gdt_segment& Segment, bool Compat)
          : Ctx(C), Code(Segment), PreviousMode(C->Config.Is64BitMode()), PreviousCode(Segment) {
#if defined(ARCHITECTURE_wasm64)
          Ctx->Config.Is64BitMode.Set(!Compat);
          Code.L = !Compat;
          Code.D = Compat;
#else
          (void)Compat;
#endif
        }

        ~DecodeModeGuard() {
#if defined(ARCHITECTURE_wasm64)
          Code = PreviousCode;
          Ctx->Config.Is64BitMode.Set(PreviousMode);
#endif
        }
      } ModeGuard(CtxImpl, GDT[FEXCore::Core::CPUState::DEFAULT_USER_CS], Compat32);
#if defined(WAFEX_FRONTEND_REUSE_HOOK)
      // Z3 W497: opt-in cross-process frontend reuse lookup (no-op unless armed).
      ColdFrontendReuseKeyView ReuseKQ {};
      bool ReuseEligible = false;
      bool ReuseHasP2 = false;
      bool ReuseVerifyPending = false;
      uint64_t ReuseP1 = 0ULL;
      decltype(OutCompilation.FunctionBody) ReuseVerifyBody {};
      if (Reuse.QueryArmed && Reuse.Session) {
        ReuseEligible = BuildFrontendReuseKey(Region, EnableMultiblock, Compat32, ReuseKQ, ReuseHasP2, ReuseP1);
        if (!ReuseEligible) ++Reuse.Skipped;
      }
      if (ReuseEligible) {
        ++Reuse.Lookups;
        ColdFrontendSnapshotMeta ReuseMeta {};
        ReuseRejectReason ReuseReason = ReuseRejectReason::CacheMiss;
        const FrontendPCRebindPolicy ReusePolicy {true, EnableMultiblock, EnableMultiblock};
        const auto TL0 = std::chrono::steady_clock::now();
        const bool Hit = Reuse.Session->TryReuseByContentBlindDifferentPCView(
            ReuseKQ, Reuse.Scratch, ReuseMeta, ReuseReason, &ReusePolicy);
        Reuse.LookupMs += ReuseMsSince(TL0);
        if (Hit) {
          ++Reuse.Hits;
          const auto ReusedView = Reuse.Scratch.RestoreIRListView();
          OutDecodedInsns = ReuseMeta.DecodedInstructions;
          if (OutDecodedBytes) {
            *OutDecodedBytes = 0u; // Exact span is not re-derived on reuse.
          }
          if (OutTelemetry) {
            CollectIRTelemetry(ReusedView, *OutTelemetry, true, OutDecodedInsns, true);
          }
          OutCompilation = FEXCore::CPU::CompileWasm64IR(
              ReusedView, Region.EntryPC, false, std::nullopt, Imports, FEXCore::IR::OpSize::i64Bit);
          if (!Reuse.Verify) {
            return true;
          }
          // Verification mode: also decode fresh and compare the emitted Wasm bytes.
          ReuseVerifyBody = OutCompilation.FunctionBody;
          ReuseVerifyPending = true;
        } else {
          ++Reuse.Misses;
        }
      }
      const auto ReuseFe0 = std::chrono::steady_clock::now();
#endif
#if defined(WAFEX_SNAPSHOT_COMPILER_FRONTEND_REUSE)
      ColdFrontendReuseKeyView SnapReuseKQ {};
      bool SnapReuseEligible = false;
      bool SnapHasP2 = false;
      uint64_t SnapP2Base = 0ULL;
      size_t SnapP2Size = 0U;
      const uint8_t* SnapP2Ptr = nullptr;
      bool SnapReuseVerifyPending = false;
      decltype(OutCompilation.FunctionBody) SnapReuseVerifyBody {};
      if (g_snap_reuse.ActiveForRequest && g_snap_reuse.Session &&
          !Compat32 && EnableMultiblock && memory_snapshot() &&
          !Region.IsThumb && Region.LiveSpecGPRs.empty() &&
          Region.AllowedIndirectTargets.empty() && Region.AllowedReturnTargets.empty() &&
          Region.Code && Region.CodeSize > 0U && Region.EntryPC == Region.BasePC) {
        SnapHasP2 = snapshot_has_page2() && snapshot_get_page2(&SnapP2Base, &SnapP2Size);
        SnapP2Ptr = SnapHasP2 ? snapshot_get_page2_ptr() : nullptr;
        if (SnapHasP2 && (!SnapP2Ptr || SnapP2Size == 0U)) {
          ++g_snap_reuse.P2Skips;
          ++g_snap_reuse.Skipped;
        } else {
          SnapReuseKQ = ColdFrontendReuseKeyView {};
          SnapReuseKQ.GuestArch = static_cast<uint8_t>(FEXCore::GuestArch::X86_64);
          SnapReuseKQ.EntryPC = Region.EntryPC;
          SnapReuseKQ.BasePC = Region.BasePC;
          SnapReuseKQ.RegionCodeSize = static_cast<uint32_t>(Region.CodeSize);
          SnapReuseKQ.DecodedBytes = static_cast<uint32_t>(Region.CodeSize);
          SnapReuseKQ.GuestBytesPtr = Region.Code;
          SnapReuseKQ.GuestBytesSize = Region.CodeSize;
          if (SnapHasP2) {
            SnapReuseKQ.HasPage2 = true;
            SnapReuseKQ.Page2Base = SnapP2Base;
            SnapReuseKQ.Page2Size = static_cast<uint32_t>(SnapP2Size);
            SnapReuseKQ.Page2BytesPtr = SnapP2Ptr;
            SnapReuseKQ.Page2BytesSize = SnapP2Size;
          }
          SnapReuseKQ.MaxInstructions = Region.MaxInstructions;
          SnapReuseKQ.BudgetContextSafe = true;
          SnapReuseKQ.BudgetMemoryPages = g_snap_reuse.MemoryPages;
          SnapReuseKQ.AddressMode = g_snap_reuse.Mem32 ? 1U : 0U;
          SnapReuseKQ.EnableMultiblock = EnableMultiblock;
          SnapReuseKQ.EnableTailChaining = g_snap_reuse.TailChaining;
          SnapReuseKQ.HoistFastMemHelpers = g_snap_reuse.Hoist;
          SnapReuseKQ.ElideStraightlineBudgetCheck = g_snap_reuse.Elide;
          SnapReuseKQ.InlineExternalTLB = g_snap_reuse.InlineTLB;
          SnapReuseKQ.RegionKind = FrontendRegionKind::MultiBlockJIT;
          SnapReuseKQ.CodePageEpoch = g_snap_reuse.EpochKey;
          SnapReuseKQ.PageAuthFlags = 0x5ULL;
          SnapReuseKQ.SessionId = g_snap_reuse.SessionId;
          SnapReuseEligible = true;
        }
      } else if (g_snap_reuse.ActiveForRequest) {
        ++g_snap_reuse.Skipped;
      }
      if (SnapReuseEligible && g_snap_reuse.Read && !g_snap_reuse.TemplateVerifyActive &&
          !(g_snap_reuse.TemplateMode && g_snap_reuse.TemplateOnly)) {
        ++g_snap_reuse.Lookups;
        ColdFrontendSnapshotMeta SnapMeta {};
        ReuseRejectReason SnapReason = ReuseRejectReason::CacheMiss;
        const FrontendPCRebindPolicy SnapPol {true, true, g_snap_reuse.AllowSyscall, true};
        if (g_snap_reuse.Session->TryReuseByContentBlindDifferentPCView(
                SnapReuseKQ, g_snap_reuse.Scratch, SnapMeta, SnapReason, &SnapPol)) {
          // Restore DirectCallSite metadata and defer to caller's branch-page
          // request if an unstaged cross-page target is needed (matches Desktop 518c0e6c).
          if (CallSite && SnapMeta.CallSiteInsns != 0U) {
            *CallSite = {SnapMeta.CallSiteInsns, SnapMeta.CallSiteBytes, SnapMeta.CallSiteTarget};
            if (!g_snap_reuse.Verify && snapshot_branch_page_allowed() &&
                snapshot_try_request_branch_page(CallSite->Target)) {
              ++g_snap_reuse.Status5Aborts;
              return false;
            }
          }
          ++g_snap_reuse.Hits;
          if (SnapHasP2) {
            ++g_snap_reuse.P2Hits;
            if (SnapMeta.VerifiedPage2SpanBytes > 0U) {
              snapshot_record_used_page2(
                  SnapP2Base, SnapMeta.VerifiedPage2Offset, SnapMeta.VerifiedPage2SpanBytes);
            }
          } else {
            ++g_snap_reuse.P1Hits;
          }
          const auto ReusedView = g_snap_reuse.Scratch.RestoreIRListView();
          OutDecodedInsns = SnapMeta.DecodedInstructions;
          uint32_t ReusedSpan = 0U;
          if (SnapMeta.ExactExceptionBoundaryPC > Region.EntryPC) {
            const uint64_t Diff = SnapMeta.ExactExceptionBoundaryPC - Region.EntryPC;
            if (Diff <= Region.CodeSize && Diff <= 0xffffULL) {
              ReusedSpan = static_cast<uint32_t>(Diff);
            }
          }
          if (OutDecodedBytes) {
            *OutDecodedBytes = ReusedSpan;
            set_snapshot_decoded_end(ReusedSpan);
          }
          // Z3 W502: restore SnapshotLimit isolation flags on replay hit, and
          // suppress host marker/operation callbacks during verify replay so
          // only the fresh reference compilation reports telemetry (64 not 128).
          set_isolated_rmw((SnapMeta.SnapshotMarkerFlags & kSnapshotMarkerIsolatedRmw) != 0U);
          set_isolated_split_store((SnapMeta.SnapshotMarkerFlags & kSnapshotMarkerIsolatedSplitStore) != 0U);
          struct VerifyCandidateGuard {
            bool Active {false};
            explicit VerifyCandidateGuard(bool On) : Active(On) {
              if (Active) snapshot_verify_candidate(true);
            }
            ~VerifyCandidateGuard() {
              if (Active) snapshot_verify_candidate(false);
            }
          } VerifyGuard(g_snap_reuse.Verify);
          if (OutTelemetry) {
            CollectIRTelemetry(ReusedView, *OutTelemetry, true, OutDecodedInsns, true);
          }
          auto HitImports = Imports;
          if (memory_snapshot() && Thread && Thread->CurrentFrame) {
            HitImports.NamedVectorConstants = Thread->CurrentFrame->Pointers.NamedVectorConstants;
          }
          OutCompilation = FEXCore::CPU::CompileWasm64IR(
              ReusedView, Region.EntryPC, false, std::nullopt, HitImports, FEXCore::IR::OpSize::i64Bit);
          if (!g_snap_reuse.Verify) {
            g_snap_reuse.LastHit = true;
            return true;
          }
          SnapReuseVerifyBody = OutCompilation.FunctionBody;
          SnapReuseVerifyPending = true;
          reset_snapshot_markers();
        } else {
          ++g_snap_reuse.Misses;
          // Z3 W501: speculative Page2 prefetch hint ONLY (never returns IR;
          // the Page2-staged retry still enforces exact memcmp on BOTH P1 & P2).
          if (!SnapHasP2 && snapshot_branch_page_allowed()) {
            uint64_t PeekP2 = 0ULL;
            if (g_snap_reuse.Session->PeekRequiredBranchPagePC(SnapReuseKQ, PeekP2, &SnapPol) &&
                snapshot_try_request_branch_page(PeekP2)) {
              ++g_snap_reuse.P2PeekHits;
              ++g_snap_reuse.Status5Aborts;
              return false;
            }
          }
        }
      }
#endif
      Thread->CurrentFrame->State.rip = Region.EntryPC;
      Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, Region.EntryPC, Region.MaxInstructions);
      auto Generated = CtxImpl->GenerateIR(Thread, Region.EntryPC, false, Region.MaxInstructions);
#if defined(WAFEX_SNAPSHOT_COMPILER)
      if (snapshot_has_branch_page_request()) {
#if defined(WAFEX_SNAPSHOT_COMPILER_FRONTEND_REUSE)
        if (SnapReuseEligible) {
          if (SnapReuseVerifyPending) ++g_snap_reuse.VerifyP2Aborts;
          else ++g_snap_reuse.Status5Aborts;
        }
#endif
        return false;
      }
      if (dispatch_snapshot()) {
        // The FEX decoder counts its trailing partial instruction. Execute
        // the complete prefix first, even when the missing byte is NX.
        using Status = FEXCore::Frontend::Decoder::DecodedBlockStatus;
        const auto& Blocks = Thread->FrontendDecoder->GetDecodedBlockInfo()->Blocks;
        if (Blocks.size() == 1 && Blocks[0].Entry == Region.EntryPC &&
            (Blocks[0].BlockStatus == Status::NOEXEC_INST || Blocks[0].BlockStatus == Status::PARTIAL_DECODE_INST)) {
          const auto Count = Blocks[0].NumInstructions;
          if (Count > 1 && Count <= Region.MaxInstructions) {
            auto Prefix = Region;
            Prefix.MaxInstructions = Count - 1;
            return CompileSingleRegionIR(Arch, Prefix, Imports, OutDecodedInsns, OutTelemetry, OutCompilation, OutError, EnableMultiblock, OutDecodedBytes, Compat32, CallSite);
          }
          if (Count == 1 && Region.CodeSize < 15 && Region.CodeSize == 4096 - (Region.EntryPC & 4095)) {
            request_snapshot_page();
            return false;
          }
        }
      }
#endif
      if (!Generated.IRView || !Generated.IRView->PostRA()) {
        OutError = "X86_64 GenerateIR did not produce postRA IR view";
        return false;
      }
      OutDecodedInsns = static_cast<uint32_t>(Generated.TotalInstructions);
#if defined(WAFEX_FRONTEND_REUSE_HOOK)
      if (ReuseEligible && !ReuseVerifyPending) {
        ++Reuse.Decodes;
        Reuse.FrontendMs += ReuseMsSince(ReuseFe0);
        if (Reuse.Write && Thread->FrontendDecoder) {
          const FrontendPCRebindPolicy DPol {true, EnableMultiblock, EnableMultiblock};
          const auto DRep = AnalyzeFrontendPCRebindabilityWithPolicy(*Generated.IRView, Region.EntryPC, DPol);
          if (DRep.Rebindable) {
            ++Reuse.DiagMaskNonZero;
          }
          if (!Reuse.StatsPath.empty()) {
            // Compact reason histogram: r<Reason>:<Count> + first rejected CallExit detail (Z3 W499).
            const uint32_t RCode = static_cast<uint32_t>(DRep.RejectReason);
            if (RCode < 32U) {
              ++Reuse.DiagRejCounts[RCode];
            }
            if (!DRep.Rebindable && Reuse.DiagFirstRej.empty()) {
              Reuse.DiagFirstRej = "r" + std::to_string(RCode) +
                                   ":c" + std::to_string(DRep.NumCallExits) +
                                   ":ret" + std::to_string(DRep.NumReturnExits) +
                                   ":ind" + std::to_string(DRep.NumIndirectExits) +
                                   ":dir" + std::to_string(DRep.NumDirectExitTargets) +
                                   ":eo" + std::to_string(DRep.NumEntrypointOffsets) +
                                   ":rip" + std::to_string(DRep.NumRipRelDataRefs) +
                                   ":ieo" + std::to_string(DRep.NumInlineEntrypointOffsets);
            }
          }
          // Z3 W498: do not persist unrebindable entries into a cross-ASLR wire file
          // (avoids exporting/importing dead bytes that can never match at another base).
          if (!DRep.Rebindable) {
            ++Reuse.RecordRejects;
          } else {
            const auto Sp = ComputeExactDecodedPageSpans(
                Thread->FrontendDecoder.get(), ReuseP1, 4096U, ReuseHasP2,
                ReuseHasP2 ? (ReuseP1 + 4096ULL) : 0ULL, ReuseHasP2 ? 4096U : 0U, false);
            bool Stored = false;
            if (Sp.Sound) {
              ReuseKQ.ProvenPage1Offset = Sp.Page1Offset;
              ReuseKQ.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
              if (ReuseHasP2) {
                ReuseKQ.ProvenPage2Offset = Sp.Page2Offset;
                ReuseKQ.ProvenPage2SpanBytes = Sp.Page2SpanBytes;
              }
              ColdFrontendSnapshotMeta MS {};
              MS.DecodedInstructions = OutDecodedInsns;
              MS.DecodedBytes = ReuseKQ.DecodedBytes;
              MS.ExactExceptionBoundaryPC = Region.EntryPC + Sp.Page1SpanBytes;
              MS.PageAuthFlags = ReuseKQ.PageAuthFlags;
              MS.CodePageEpoch = ReuseKQ.CodePageEpoch;
              MS.SessionId = ReuseKQ.SessionId;
              Stored = Reuse.Session->RecordExactFrontendView(ReuseKQ, *Generated.IRView, MS);
            }
            if (Stored) {
              ++Reuse.Recorded;
            } else {
              ++Reuse.RecordRejects;
            }
          }
        }
      }
#endif
      if (OutDecodedBytes) {
        uint32_t ProvenSpan = 0u;
        if (Thread->FrontendDecoder &&
            Region.CodeSize <= UINT64_MAX - Region.BasePC &&
            Region.EntryPC >= Region.BasePC) {
          const uint64_t RegionEnd = Region.BasePC + Region.CodeSize;
          uint64_t Page2Base = 0;
          size_t Page2Size = 0;
          const bool HasPage2 =
#if defined(WAFEX_SNAPSHOT_COMPILER)
              snapshot_branch_page_allowed() && snapshot_get_page2(&Page2Base, &Page2Size);
#else
              false;
#endif
          const uint64_t Page2End = HasPage2 ? (Page2Base + Page2Size) : 0;
          if (Region.EntryPC <= RegionEnd) {
            const auto& DecodedBlocks =
                Thread->FrontendDecoder->GetDecodedBlockInfo()->Blocks;
            if (!DecodedBlocks.empty()) {
              uint64_t MinStart = UINT64_MAX;
              uint64_t MaxEnd = Region.EntryPC;
              uint64_t P2MinStart = UINT64_MAX;
              uint64_t P2MaxEnd = 0;
              bool Sound = true;
              for (const auto& Block : DecodedBlocks) {
                if (Block.Size == 0u || Block.Size > UINT64_MAX - Block.Entry) {
                  Sound = false;
                  break;
                }
                const uint64_t End = Block.Entry + Block.Size;
                if (Block.Entry >= Region.EntryPC && End <= RegionEnd) {
                  if (Block.Entry < MinStart) MinStart = Block.Entry;
                  if (End > MaxEnd) MaxEnd = End;
                } else if (HasPage2 && Block.Entry >= Page2Base && End <= Page2End) {
                  if (Block.Entry < P2MinStart) P2MinStart = Block.Entry;
                  if (End > P2MaxEnd) P2MaxEnd = End;
                } else {
                  Sound = false;
                  break;
                }
              }
              if (Sound && MinStart >= Region.EntryPC && MaxEnd > Region.EntryPC) {
                const uint64_t Span = MaxEnd - Region.EntryPC;
                if (Span <= 0xffffu) {
                  ProvenSpan = static_cast<uint32_t>(Span);
                }
#if defined(WAFEX_SNAPSHOT_COMPILER)
                if (HasPage2 && P2MaxEnd > P2MinStart) {
                  snapshot_record_used_page2(
                      Page2Base,
                      static_cast<uint32_t>(P2MinStart - Page2Base),
                      static_cast<uint32_t>(P2MaxEnd - P2MinStart));
                }
#endif
              }
            }
          }
        }
        *OutDecodedBytes = ProvenSpan;
      }
#if defined(WAFEX_SNAPSHOT_COMPILER)
      if (OutDecodedBytes) {
        set_snapshot_decoded_end(*OutDecodedBytes);
      }
      if (memory_snapshot()) {
        const uint32_t Limit = SnapshotLimit(*Generated.IRView, OutDecodedInsns,
                                             EnableMultiblock && Arch == FEXCore::GuestArch::X86_64);
        if (!Limit || OutDecodedInsns > Region.MaxInstructions) {
          OutError = "Unsupported snapshot operand or instruction boundary";
          return false;
        }
        if (Limit < OutDecodedInsns) {
          auto Prefix = Region;
          Prefix.MaxInstructions = Limit;
          return CompileSingleRegionIR(Arch, Prefix, Imports, OutDecodedInsns, OutTelemetry, OutCompilation, OutError, EnableMultiblock, OutDecodedBytes, Compat32, CallSite);
        }
      }
#endif
      if (OutTelemetry) {
        CollectIRTelemetry(*Generated.IRView, *OutTelemetry, true, OutDecodedInsns,
                           Arch == FEXCore::GuestArch::X86_64);
      }
#if defined(WAFEX_SNAPSHOT_COMPILER_FRONTEND_REUSE)
      // Record ONLY after FindDirectCall has verified no unstaged cross-page
      // branch target triggers status 5 (need_branch_page) — Z3 W500 soundness fix.
#endif
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
      // Export while the post-allocation IR is alive. On rejection the very
      // same IR continues to the Wasm emitter, without a second decode.
      if (auto* Dest = snapshot_cold_destination();
          Dest && OutDecodedBytes && *OutDecodedBytes && *OutDecodedBytes <= Region.CodeSize &&
          !Compat32 && !EnableMultiblock && Region.EntryPC == Region.BasePC &&
          *OutDecodedBytes <= 256 && Region.CodeSize <= 4096 - (Region.EntryPC & 4095)) {
        Wafex::ColdIR::ColdIR2BExportInput Input {};
        Input.EntryRIP = Region.EntryPC;
        Input.GuestCodeBytes = *OutDecodedBytes;
        Input.ExpectedGuestInsns = OutDecodedInsns;
        Input.SkipCyclic = true;
        Input.ReadOnlyMemory = snapshot_cold_read_only();
        // Match the JIT path below. The exporter embeds the constant values,
        // never a compiler-frame address, into the immutable CIR payload.
        if (memory_snapshot() && Thread && Thread->CurrentFrame) {
          Input.NamedVectorConstants = Thread->CurrentFrame->Pointers.NamedVectorConstants;
        }
        auto Cold = Wafex::ColdIR::ExportPostRAToCIR2B(*Generated.IRView, Input);
        if (Cold.Success && Cold.GuestInsns == OutDecodedInsns &&
            Cold.Cir3Bytes.size() >= Wafex::ColdIR::kCir3HeaderBytes &&
            !std::memcmp(Cold.Cir3Bytes.data(), Wafex::ColdIR::kCir3Magic, 4)) {
          *Dest = std::move(Cold.Cir3Bytes);
          return true;
        }
        if (snapshot_cold_probe_active()) {
          snapshot_mark_cold_declined(
              Cold.Success ? "cir_result_mismatch" : Cold.RejectReason.c_str(),
              Cold.Success ? "" : Cold.RejectOpName.c_str());
          return false;
        }
      }
      // Probe callers only need to learn whether this PostRA block is
      // exportable. Do not build a non-linked one-block Wasm module that they
      // must immediately discard. Ordinary cold trials still fall through to
      // the same IR and emit Wasm as before.
      if (snapshot_cold_probe_active()) {
        snapshot_mark_cold_declined("probe_precondition", "");
        return false;
      }
#endif
      auto BlockImports = Imports;
#if defined(WAFEX_SNAPSHOT_COMPILER)
      if (memory_snapshot() && Thread && Thread->CurrentFrame) {
        BlockImports.NamedVectorConstants = Thread->CurrentFrame->Pointers.NamedVectorConstants;
      }
#endif
#if defined(WAFEX_SNAPSHOT_COMPILER)
      if (CallSite && !Compat32 && EnableMultiblock && memory_snapshot() && snapshot_branch_page_allowed()) {
        FindDirectCall(Region, *Generated.IRView, *CallSite);
        if (CallSite->Instructions) {
          // An unstaged cross-page target needs Linux permission. Avoid
          // lowering a caller module that would be discarded on status 5.
          if (snapshot_try_request_branch_page(CallSite->Target)) {
#if defined(WAFEX_SNAPSHOT_COMPILER_FRONTEND_REUSE)
            if (SnapReuseEligible) {
              if (SnapReuseVerifyPending) ++g_snap_reuse.VerifyP2Aborts;
              else ++g_snap_reuse.Status5Aborts;
            }
#endif
            return false;
          }
        }
      }
#endif
#if defined(WAFEX_SNAPSHOT_COMPILER_FRONTEND_REUSE)
      if (SnapReuseEligible && !SnapReuseVerifyPending) {
        ++g_snap_reuse.Decodes;
        if (g_snap_reuse.TemplateMode && g_snap_reuse.TemplateOnly) {
          if (g_snap_reuse.Write && Thread->FrontendDecoder) {
            const auto Sp = ComputeExactDecodedPageSpans(
                Thread->FrontendDecoder.get(), Region.BasePC, Region.CodeSize,
                SnapHasP2, SnapP2Base, static_cast<uint32_t>(SnapP2Size), false);
            // In standalone memory_snapshot() mode, Wasm64ReadGuestInstructionBytes
            // physically cannot read outside P1/P2 (main.cpp:394-409). When every
            // decoded block passed SUCCESS inside P1/P2 (s1=s2=s3=0) and only
            // Info->CodePages carried an extra page hint (s4), template capture is
            // still 100% sound under complete P1+P2 fetch-window memcmp.
            const bool TplSpanOk = Sp.Sound || (Sp.FailReason == 4U && memory_snapshot());
            if (TplSpanOk && Region.CodeSize <= UINT32_MAX && (!SnapHasP2 || SnapP2Size <= UINT32_MAX)) {
              auto& PT = g_snap_reuse.PendingTpl;
              PT.Active = true;
              PT.HasPage2 = SnapHasP2;
              PT.EntryPC = Region.EntryPC;
              PT.BasePC = Region.BasePC;
              PT.ModeHash = SnapshotTemplateModeHash(
                  g_snap_reuse.RequestedMaxInsns ? g_snap_reuse.RequestedMaxInsns : Region.MaxInstructions,
                  SnapHasP2, Region.EntryPC, Region.CodeSize);
              PT.P2Base = SnapP2Base;
              PT.P1Offset = 0U;
              PT.P1Len = static_cast<uint32_t>(Region.CodeSize);
              PT.P2Offset = 0U;
              PT.P2Len = SnapHasP2 ? static_cast<uint32_t>(SnapP2Size) : 0U;
              PT.VerP2Offset = Sp.Page2Offset;
              PT.VerP2Len = Sp.Page2SpanBytes;
              PT.P1Ptr = Region.Code;
              PT.P2Ptr = SnapHasP2 ? SnapP2Ptr : nullptr;
              PT.SnapshotMarkerFlags =
                  (isolated_rmw() ? kSnapshotMarkerIsolatedRmw : kSnapshotMarkerNone) |
                  (isolated_split_store() ? kSnapshotMarkerIsolatedSplitStore : kSnapshotMarkerNone);
            } else {
              if (Sp.FailReason < 5U) ++g_snap_reuse.TemplateD0Sub[Sp.FailReason];
              SnapshotTemplateNoteDecline(0U);
            }
          }
        } else if (g_snap_reuse.Write && Thread->FrontendDecoder) {
          const FrontendPCRebindPolicy DPol {true, true, g_snap_reuse.AllowSyscall, true};
          const auto DRep = AnalyzeFrontendPCRebindabilityWithPolicy(*Generated.IRView, Region.EntryPC, DPol);
          const uint32_t RCode = static_cast<uint32_t>(DRep.RejectReason);
          if (RCode < 32U) ++g_snap_reuse.DiagRejCounts[RCode];
          if (!DRep.Rebindable) {
            ++g_snap_reuse.RecordRejects;
          } else {
            const auto Sp = ComputeExactDecodedPageSpans(
                Thread->FrontendDecoder.get(), Region.BasePC, Region.CodeSize,
                SnapHasP2, SnapP2Base, static_cast<uint32_t>(SnapP2Size), false);
            bool Stored = false;
            if (Sp.Sound) {
              SnapReuseKQ.ProvenPage1Offset = Sp.Page1Offset;
              SnapReuseKQ.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
              if (SnapHasP2 && Sp.Page2SpanBytes > 0U) {
                SnapReuseKQ.ProvenPage2Offset = Sp.Page2Offset;
                SnapReuseKQ.ProvenPage2SpanBytes = Sp.Page2SpanBytes;
              }
              ColdFrontendSnapshotMeta MS {};
              MS.DecodedInstructions = OutDecodedInsns;
              MS.DecodedBytes = SnapReuseKQ.DecodedBytes;
              MS.ExactExceptionBoundaryPC = Region.EntryPC + Sp.Page1Offset + Sp.Page1SpanBytes;
              MS.PageAuthFlags = SnapReuseKQ.PageAuthFlags;
              MS.CodePageEpoch = SnapReuseKQ.CodePageEpoch;
              MS.SessionId = SnapReuseKQ.SessionId;
              MS.SnapshotMarkerFlags =
                  (isolated_rmw() ? kSnapshotMarkerIsolatedRmw : kSnapshotMarkerNone) |
                  (isolated_split_store() ? kSnapshotMarkerIsolatedSplitStore : kSnapshotMarkerNone);
              if (CallSite && CallSite->Instructions != 0U && CallSite->Bytes > 0U &&
                  CallSite->Bytes <= UINT64_MAX - CallSite->Target) {
                const uint64_t Tgt = CallSite->Target;
                const uint64_t End = Tgt + static_cast<uint64_t>(CallSite->Bytes);
                const bool InP1 =
                    Tgt >= Region.BasePC + Sp.Page1Offset &&
                    End <= Region.BasePC + Sp.Page1Offset + Sp.Page1SpanBytes;
                const bool InP2 =
                    SnapHasP2 && Sp.Page2SpanBytes > 0U &&
                    Tgt >= SnapP2Base + Sp.Page2Offset &&
                    End <= SnapP2Base + Sp.Page2Offset + Sp.Page2SpanBytes;
                if (InP1 || InP2) {
                  MS.CallSiteInsns = CallSite->Instructions;
                  MS.CallSiteBytes = CallSite->Bytes;
                  MS.CallSiteTarget = CallSite->Target;
                }
              }
              if (g_snap_reuse.TemplateMode && Region.CodeSize <= UINT32_MAX &&
                  (!SnapHasP2 || SnapP2Size <= UINT32_MAX)) {
                auto& PT = g_snap_reuse.PendingTpl;
                PT.Active = true;
                PT.HasPage2 = SnapHasP2;
                PT.EntryPC = Region.EntryPC;
                PT.BasePC = Region.BasePC;
                PT.ModeHash = SnapshotTemplateModeHash(
                  g_snap_reuse.RequestedMaxInsns ? g_snap_reuse.RequestedMaxInsns : Region.MaxInstructions,
                  SnapHasP2, Region.EntryPC, Region.CodeSize);
                PT.P2Base = SnapP2Base;
                PT.P1Offset = 0U;
                PT.P1Len = static_cast<uint32_t>(Region.CodeSize);
                PT.P2Offset = 0U;
                PT.P2Len = SnapHasP2 ? static_cast<uint32_t>(SnapP2Size) : 0U;
                PT.VerP2Offset = Sp.Page2Offset;
                PT.VerP2Len = Sp.Page2SpanBytes;
                PT.P1Ptr = Region.Code;
                PT.P2Ptr = SnapHasP2 ? SnapP2Ptr : nullptr;
                PT.SnapshotMarkerFlags = MS.SnapshotMarkerFlags;
              }
              Stored = g_snap_reuse.Session->RecordExactFrontendView(SnapReuseKQ, *Generated.IRView, MS);
            }
            if (Stored) {
              ++g_snap_reuse.Recorded;
              if (SnapHasP2) ++g_snap_reuse.P2Recorded;
            } else {
              ++g_snap_reuse.RecordRejects;
            }
          }
        }
      }
#endif
      OutCompilation = FEXCore::CPU::CompileWasm64IR(
          *Generated.IRView, Region.EntryPC, false, std::nullopt, BlockImports, FEXCore::IR::OpSize::i64Bit);
#if defined(WAFEX_FRONTEND_REUSE_HOOK)
      if (ReuseVerifyPending) {
        if (ReuseVerifyBody.size() == OutCompilation.FunctionBody.size() &&
            (ReuseVerifyBody.empty() ||
             std::memcmp(ReuseVerifyBody.data(), OutCompilation.FunctionBody.data(), ReuseVerifyBody.size()) == 0)) {
          ++Reuse.VerifyExact;
        } else {
          ++Reuse.VerifyMismatch;
        }
      }
#endif
#if defined(WAFEX_SNAPSHOT_COMPILER_FRONTEND_REUSE)
      if (SnapReuseVerifyPending) {
        if (SnapReuseVerifyBody.size() == OutCompilation.FunctionBody.size() &&
            (SnapReuseVerifyBody.empty() ||
             std::memcmp(SnapReuseVerifyBody.data(), OutCompilation.FunctionBody.data(), SnapReuseVerifyBody.size()) == 0)) {
          ++g_snap_reuse.VerifyExact;
        } else {
          ++g_snap_reuse.VerifyMismatch;
        }
        g_snap_reuse.LastHit = true;
      }
#endif
      return true;
    }

    FEXCore::IR::OpDispatchBuilder Emitter {CtxImpl, Thread};
    Emitter.ResetWorkingList();

    OutDecodedInsns = 0;
    FEXCore::Frontend::Arm64SpeculativeCalleeHook Arm64SpecHook {};
    const FEXCore::Frontend::Arm64SpeculativeCalleeHook* Arm64SpecHookPtr = nullptr;
    struct Arm64SpecHookCtx {
      const uint8_t* Code {nullptr};
      size_t CodeSize {0};
      uint64_t BasePC {0};
      uint64_t SpecLeafTarget {0};
      const std::vector<std::pair<uint32_t, uint64_t>>* LiveSpecGPRs {nullptr};
    } SpecCtx {Region.Code, Region.CodeSize, Region.BasePC, 0, &Region.LiveSpecGPRs};

    if (Arch == FEXCore::GuestArch::Arm64) {
      auto ReadU32 = [&](uint64_t Addr, uint32_t& Out) -> bool {
        if (Addr < Region.BasePC || Addr + 4 > Region.BasePC + Region.CodeSize) {
          return false;
        }
        std::memcpy(&Out, Region.Code + (Addr - Region.BasePC), 4);
        return true;
      };
      for (uint64_t Cand : Region.AllowedIndirectTargets) {
        if (Cand == 0 || Cand == Region.EntryPC || (Cand & 3ULL) != 0 ||
            Cand < Region.BasePC || Cand + 4 > Region.BasePC + Region.CodeSize) {
          continue;
        }
        bool HasBody = false;
        bool IsPureLeaf = false;
        for (uint32_t I = 0; I < 16; ++I) {
          uint32_t Insn = 0;
          if (!ReadU32(Cand + static_cast<uint64_t>(I) * 4ULL, Insn)) break;
          if (Insn == 0xD65F03C0u) { // RET x30
            IsPureLeaf = HasBody;
            break;
          }
          // Reject branches/calls/svc and X30-clobbering insns inside pure leaf candidate
          const bool IsBranchOrSys =
              (Insn & 0xFC000000u) == 0x94000000u || (Insn & 0xFC000000u) == 0x14000000u ||
              (Insn & 0xFF000010u) == 0x54000000u || (Insn & 0x7E000000u) == 0x34000000u ||
              (Insn & 0x7E000000u) == 0x36000000u || (Insn & 0xFFFFFC1Fu) == 0xD61F0000u ||
              (Insn & 0xFFFFFC1Fu) == 0xD63F0000u || (Insn & 0xFFFFFC1Fu) == 0xD65F0000u ||
              (Insn & 0xFFE0001Fu) == 0xD4000001u;
          const bool ClobbersX30 =
              (Insn & 31u) == 30u ||
              (((Insn >> 27) & 7u) == 5u && ((Insn >> 22) & 1u) == 1u && ((Insn >> 10) & 31u) == 30u);
          if (IsBranchOrSys || ClobbersX30) {
            break;
          }
          HasBody = true;
        }
        if (IsPureLeaf) {
          SpecCtx.SpecLeafTarget = Cand;
          break;
        }
      }
      Arm64SpecHook.UserData = &SpecCtx;
      Arm64SpecHook.ReadGuestCode = [](void* UserData, uint64_t GuestAddr, uint8_t* Dst, size_t Size) -> bool {
        const auto* Ctx = static_cast<const Arm64SpecHookCtx*>(UserData);
        if (!Ctx || !Ctx->Code || GuestAddr < Ctx->BasePC || GuestAddr + Size > Ctx->BasePC + Ctx->CodeSize) {
          return false;
        }
        std::memcpy(Dst, Ctx->Code + (GuestAddr - Ctx->BasePC), Size);
        return true;
      };
      if (SpecCtx.SpecLeafTarget != 0 || !Region.LiveSpecGPRs.empty()) {
        Arm64SpecHook.ReadGuestGPR = [](void* UserData, uint32_t RegIdx) -> uint64_t {
          const auto* Ctx = static_cast<const Arm64SpecHookCtx*>(UserData);
          if (!Ctx || RegIdx >= 30) return 0ULL;
          if (Ctx->LiveSpecGPRs) {
            for (const auto& [Idx, Val] : *Ctx->LiveSpecGPRs) {
              if (Idx == RegIdx) return Val;
            }
          }
          return Ctx->SpecLeafTarget;
        };
      }
      Arm64SpecHookPtr = &Arm64SpecHook;
    } else if (Arch == FEXCore::GuestArch::RiscV64 || Arch == FEXCore::GuestArch::RiscV32) {
      auto ReadU16RV = [&](uint64_t Addr, uint16_t& Out) -> bool {
        if (Addr < Region.BasePC || Addr + 2 > Region.BasePC + Region.CodeSize) {
          return false;
        }
        std::memcpy(&Out, Region.Code + (Addr - Region.BasePC), 2);
        return true;
      };
      auto ReadU32RV = [&](uint64_t Addr, uint32_t& Out) -> bool {
        if (Addr < Region.BasePC || Addr + 4 > Region.BasePC + Region.CodeSize) {
          return false;
        }
        std::memcpy(&Out, Region.Code + (Addr - Region.BasePC), 4);
        return true;
      };
      for (uint64_t Cand : Region.AllowedIndirectTargets) {
        if (Cand == 0 || Cand == Region.EntryPC || (Cand & 1ULL) != 0 ||
            Cand < Region.BasePC || Cand + 2 > Region.BasePC + Region.CodeSize) {
          continue;
        }
        bool HasBody = false;
        bool IsPureLeaf = false;
        uint64_t ScanPC = Cand;
        for (uint32_t I = 0; I < 16; ++I) {
          uint16_t Low = 0;
          if (!ReadU16RV(ScanPC, Low)) break;
          if ((Low & 3u) != 3u) {
            const uint32_t Q = Low & 3u;
            const uint32_t Funct3 = (Low >> 13) & 7u;
            if (Q == 2u && Funct3 == 4u && ((Low >> 2) & 0x1Fu) == 0u) {
              IsPureLeaf = HasBody && (Low == 0x8082u);
              break;
            }
            if ((Q == 1u && (Funct3 == 1u || Funct3 == 5u || Funct3 == 6u || Funct3 == 7u)) ||
                ((Q == 1u || Q == 2u) && ((Low >> 7) & 0x1Fu) == 1u)) {
              break;
            }
            HasBody = true;
            ScanPC += 2;
          } else {
            uint32_t W = 0;
            if (!ReadU32RV(ScanPC, W)) break;
            const uint32_t Op = W & 0x7Fu;
            if (Op == 0x67u || Op == 0x73u) {
              IsPureLeaf = HasBody && (W == 0x00008067u);
              break;
            }
            if (Op == 0x6Fu || Op == 0x63u ||
                (Op != 0x23u && Op != 0x27u && Op != 0x0Fu && ((W >> 7) & 0x1Fu) == 1u)) {
              break;
            }
            HasBody = true;
            ScanPC += 4;
          }
        }
        if (IsPureLeaf) {
          SpecCtx.SpecLeafTarget = Cand;
          break;
        }
      }
      Arm64SpecHook.UserData = &SpecCtx;
      Arm64SpecHook.ReadGuestCode = [](void* UserData, uint64_t GuestAddr, uint8_t* Dst, size_t Size) -> bool {
        const auto* Ctx = static_cast<const Arm64SpecHookCtx*>(UserData);
        if (!Ctx || !Ctx->Code || GuestAddr < Ctx->BasePC || GuestAddr + Size > Ctx->BasePC + Ctx->CodeSize) {
          return false;
        }
        std::memcpy(Dst, Ctx->Code + (GuestAddr - Ctx->BasePC), Size);
        return true;
      };
      if (SpecCtx.SpecLeafTarget != 0 || !Region.LiveSpecGPRs.empty()) {
        Arm64SpecHook.ReadGuestGPR = [](void* UserData, uint32_t RegIdx) -> uint64_t {
          const auto* Ctx = static_cast<const Arm64SpecHookCtx*>(UserData);
          if (!Ctx || RegIdx == 0 || RegIdx >= 32) return 0ULL;
          if (Ctx->LiveSpecGPRs) {
            for (const auto& [Idx, Val] : *Ctx->LiveSpecGPRs) {
              if (Idx == RegIdx) return Val;
            }
          }
          return Ctx->SpecLeafTarget;
        };
      }
      Arm64SpecHookPtr = &Arm64SpecHook;
    }

    if (!FEXCore::Frontend::DecodeGuestRegion(
            Arch, Emitter, Region.Code, Region.CodeSize, Region.BasePC, Region.EntryPC,
            Region.MaxInstructions, Region.IsThumb, OutDecodedInsns, Arm64SpecHookPtr)) {
      OutError = "Frontend IR emission failed";
      return false;
    }

    if (OutTelemetry) {
      CollectIRTelemetry(Emitter.ViewIR(), *OutTelemetry, false);
    }

    // Run FEXCore PassManager (ConfigureWasmPasses + RA) with non-x86 pruning.
    Thread->PassManager->Run(&Emitter, /*IsX86Guest=*/false);

    const FEXCore::IR::IRListView PostIR = Emitter.ViewIR();
    if (OutTelemetry) {
      CollectIRTelemetry(PostIR, *OutTelemetry, true);
    }
    if (!PostIR.PostRA()) {
      OutError = "PassManager did not produce PostRA IR";
      return false;
    }

    const FEXCore::IR::OpSize AddrSize =
        (Arch == FEXCore::GuestArch::Arm64 || Arch == FEXCore::GuestArch::RiscV64)
            ? FEXCore::IR::OpSize::i64Bit
            : FEXCore::IR::OpSize::i32Bit;

    OutCompilation = FEXCore::CPU::CompileWasm64IR(
        PostIR, Region.EntryPC, false, std::nullopt, Imports, AddrSize);
    return true;
  }
};

GuestIRCompiler::GuestIRCompiler() : Impl_(std::make_unique<Impl>()) {}
GuestIRCompiler::~GuestIRCompiler() = default;

namespace {

struct BatchCaptureState {
  std::vector<uint8_t> ModuleBytes;
  uint64_t NextSlot {1};
  size_t ExpectedCount {0};

  static bool Commit(void* UserData, uint32_t, const uint8_t* ModuleBytes, size_t Size,
                     uint64_t* TableSlots, size_t FunctionCount) {
    auto* Self = static_cast<BatchCaptureState*>(UserData);
    if (!Self || !ModuleBytes || Size == 0 || FunctionCount != Self->ExpectedCount) {
      return false;
    }
    Self->ModuleBytes.assign(ModuleBytes, ModuleBytes + Size);
    for (size_t i = 0; i < FunctionCount; ++i) {
      TableSlots[i] = Self->NextSlot++;
    }
    return true;
  }
};
} // namespace

GuestIRCompileResult GuestIRCompiler::CompileRegion(
    FEXCore::GuestArch Arch,
    const uint8_t* Code,
    size_t CodeSize,
    uint64_t BasePC,
    uint64_t EntryPC,
    uint32_t MaxInstructions,
    bool IsThumb,
    uint64_t MemoryPages,
    bool EnableTailChaining,
    std::span<const std::pair<uint32_t, uint64_t>> LiveSpecGPRs,
    WasmAddressMode AddressMode,
    bool HoistFastMemHelpers,
    bool ElideStraightlineBudgetCheck,
    bool EnableMultiblock,
    bool InlineExternalTLB,
    bool Compat32) {
  GuestIRCompileResult Result;
  Result.Arch = Arch;
  Result.EntryPC = EntryPC;

  if (!Impl_ || !Impl_->CtxImpl || !Impl_->Thread || !Impl_->Thread->PassManager) {
    Result.Error = "FEXCore context initialization failed";
    return Result;
  }

  static const bool UseRelaxedFma = []() {
    const char* DisableFma = std::getenv("WAFEX_DISABLE_RELAXED_FMA");
    return !(DisableFma && DisableFma[0] == '1');
  }();

  // Optional cross-execve persistent block cache (enabled via WAFEX_PERSISTENT_BLOCK_CACHE_DIR).
  // Key covers every input determining the emitted self-contained Wasm64 bytes.
  auto& BlockCache = FEXCore::CPU::PersistentBlockCache::Default();
  const bool CacheActive = BlockCache.Enabled() && Code != nullptr && CodeSize > 0;
  uint64_t CacheKeyHi = 0;
  uint64_t CacheKeyLo = 0;
  if (CacheActive) {
    auto MixU64 = [](uint64_t H, uint64_t V) noexcept {
      for (int I = 0; I < 8; ++I) {
        H ^= (V >> (I * 8)) & 0xFFULL;
        H *= 0x100000001B3ULL;
      }
      return H;
    };
    constexpr auto HashCString = [](const char* S, uint64_t Seed) noexcept -> uint64_t {
      uint64_t H = Seed;
      for (; *S != '\0'; ++S) {
        H ^= static_cast<uint8_t>(*S);
        H *= 0x100000001B3ULL;
      }
      return H;
    };
    constexpr uint64_t WafexCodegenAbiVersion = 1ULL;
    constexpr uint64_t WafexCodegenFingerprint =
        HashCString(__TIME__, HashCString(__DATE__, 0xCBF29CE484222325ULL ^ WafexCodegenAbiVersion));
    const uint64_t CodeSpanHashHi = FEXCore::CPU::PersistentBlockCache::HashBytes64(
        std::span<const uint8_t>{Code, CodeSize}, 0xCBF29CE484222325ULL);
    const uint64_t CodeSpanHashLo = FEXCore::CPU::PersistentBlockCache::HashBytes64(
        std::span<const uint8_t>{Code, CodeSize}, 0x84222325CBF29CE4ULL);
    const bool UseMem32ForKey = (AddressMode == WasmAddressMode::Mem32Table32);
    const uint64_t OptionFlags =
        (IsThumb ? 1ULL : 0ULL) |
        (EnableTailChaining ? 2ULL : 0ULL) |
        (UseRelaxedFma ? 4ULL : 0ULL) |
        (1ULL << 3) | // DirectFlatGuestMemory | NativeFloatMath fingerprint
        (UseMem32ForKey ? (1ULL << 4) : 0ULL) |
        (HoistFastMemHelpers ? (1ULL << 5) : 0ULL) |
        (ElideStraightlineBudgetCheck ? (1ULL << 6) : 0ULL) |
        (InlineExternalTLB ? (1ULL << 7) : 0ULL) |
        (Compat32 ? (1ULL << 8) : 0ULL);
    CacheKeyHi = MixU64(MixU64(MixU64(MixU64(CodeSpanHashHi, WafexCodegenFingerprint), BasePC), EntryPC),
                        static_cast<uint64_t>(CodeSize));
    CacheKeyLo = MixU64(MixU64(MixU64(MixU64(CodeSpanHashLo, WafexCodegenAbiVersion), MemoryPages), MaxInstructions ^ (EnableMultiblock ? 0x1000u : 0u)),
                        OptionFlags);
    // Mix speculative LiveSpecGPRs (sorted deterministically) and any AllowedIndirectTargets.
    // CompileRegion does not populate AllowedIndirectTargets today, but hashing Spec keeps the
    // key sound if callers extend CompileRegion later.
    if (!LiveSpecGPRs.empty()) {
      std::vector<std::pair<uint32_t, uint64_t>> SortedSpec(LiveSpecGPRs.begin(), LiveSpecGPRs.end());
      std::sort(SortedSpec.begin(), SortedSpec.end());
      CacheKeyHi = MixU64(CacheKeyHi, static_cast<uint64_t>(SortedSpec.size()));
      for (const auto& [Reg, Val] : SortedSpec) {
        CacheKeyHi = MixU64(CacheKeyHi, Reg);
        CacheKeyLo = MixU64(CacheKeyLo, Val);
      }
    }
    const uint64_t SpecLeafCount = 0; // CompileRegion never sets SpecCtx.SpecLeafTarget outside AllowedIndirectTargets
    CacheKeyLo = MixU64(CacheKeyLo, SpecLeafCount);
    if (BlockCache.Lookup(CacheKeyHi, CacheKeyLo, static_cast<uint32_t>(Arch), Result.WasmModuleBytes)) {
      Result.Success = true;
      return Result;
    }
  }

  const bool UseMem32 = (AddressMode == WasmAddressMode::Mem32Table32);
  CodeEmitter::ModuleConfig Cfg {
      UseMem32 ? CodeEmitter::TableIndexWidth::I32 : CodeEmitter::TableIndexWidth::I64,
      UseMem32 ? CodeEmitter::MemoryAddressWidth::I32 : CodeEmitter::MemoryAddressWidth::I64};
  CodeEmitter::ModuleBuilder Builder {Cfg};
  uint64_t MinimumPages = MemoryPages;
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (memory_snapshot()) MinimumPages = 1;
#endif
  if (UseMem32) {
    // WebAssembly 32-bit shared memory caps maximum pages at 65536 (4 GiB).
    // Treat 0 (unspecified/wasm64 default) or > 65536 as the 65536-page ceiling.
    const uint64_t MaxMem32Pages = (MemoryPages == 0 || MemoryPages > 65536u) ? 65536u : MemoryPages;
    const uint64_t MinMem32Pages = MinimumPages > MaxMem32Pages ? MaxMem32Pages : MinimumPages;
    if (!Builder.ImportSharedMemory32("env", "memory", static_cast<uint32_t>(MinMem32Pages),
                                      static_cast<uint32_t>(MaxMem32Pages))) {
      Result.Error = "Failed to define shared memory32 import";
      return Result;
    }
  } else {
    if (!Builder.ImportSharedMemory64("env", "memory", MinimumPages, MemoryPages)) {
      Result.Error = "Failed to define shared memory64 import";
      return Result;
    }
  }
  const uint32_t BlockTypeIdx = Builder.GetOrAddType(CodeEmitter::BlockABIType());

  FEXCore::CPU::WasmSystemImports Imports {};
  Imports.DirectFlatGuestMemory = true;
  Imports.UseMem32Table32 = UseMem32;
  Imports.ElideStraightlineBudgetCheck = ElideStraightlineBudgetCheck && !EnableTailChaining;
  Imports.EnableMultiblock = EnableMultiblock;
#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (dispatch_snapshot()) Imports.DirectFlatGuestMemory = false;
  struct CachedSnapshotRuntime {
    FEXCore::CPU::BatchModuleCodeManager::Config Runtime {};
    FEXCore::CPU::WasmSystemImports TemplateImports {};
    bool Valid = false;
  };
  static const CachedSnapshotRuntime CachedRuntime = []() {
    CachedSnapshotRuntime C {};
    FEXCore::CPU::AddWasmRuntimeImports(C.Runtime);
    auto& T = C.TemplateImports;
    for (uint32_t i = 0; i < C.Runtime.FunctionImports.size(); ++i) {
      const auto& Import = C.Runtime.FunctionImports[i];
      const std::string_view Name {Import.Field.Buf, Import.Field.Len};
      if (Name == "WafexMemoryLoad") T.MemoryLoad = i;
      else if (Name == "WafexMemoryStore") T.MemoryStore = i;
      else if (Name == "WafexMemoryAtomic") T.MemoryAtomic = i;
      else if (Name == "WafexMemoryLoadVector") T.MemoryLoadVector = i;
      else if (Name == "WafexMemoryStoreVector") T.MemoryStoreVector = i;
      else if (Name == "WafexMemoryCAS128") T.MemoryCAS128 = i;
      else if (Name == "WafexMemoryBulkSet") T.MemoryBulkSet = i;
      else if (Name == "WafexMemoryBulkCopy") T.MemoryBulkCopy = i;
      else if (Name == "WafexSSEFloat32") T.SSEFloat32 = i;
      else if (Name == "WafexSSEFloat64") T.SSEFloat64 = i;
      else if (Name == "WafexSSEHalfConvert") T.SSEHalfConvert = i;
      else if (Name == "WafexSSEFMA32") T.SSEFMA32 = i;
      else if (Name == "WafexSSEFMA64") T.SSEFMA64 = i;
      else if (Name == "WafexCPUID") T.CPUID = i;
      else if (Name == "WafexXGetBV") T.XGetBV = i;
      else if (Name == "WafexCycleCounter") T.CycleCounter = i;
      else if (Name == "WafexProcessorID") T.ProcessorID = i;
      else if (Name == "WafexRandom") T.Random = i;
      else if (Name == "WafexSoftFloatBinary") T.SoftFloatBinary = i;
      else if (Name == "WafexSoftFloatConvert") T.SoftFloatConvert = i;
      else if (Name == "WafexSoftFloatFromInteger") T.SoftFloatFromInteger = i;
      else if (Name == "WafexSoftFloatToInteger") T.SoftFloatToInteger = i;
      else if (Name == "WafexSoftFloatUnary") T.SoftFloatUnary = i;
      else if (Name == "WafexSoftFloatCompare") T.SoftFloatCompare = i;
      else if (Name == "WafexLoadSegmentDescriptor") T.SegmentDescriptor = i;
    }
    C.Valid = T.MemoryLoad && T.MemoryStore && T.MemoryAtomic &&
              T.MemoryLoadVector && T.MemoryStoreVector &&
              T.SoftFloatBinary && T.SoftFloatConvert &&
              T.SoftFloatFromInteger && T.SoftFloatToInteger &&
              T.SoftFloatUnary && T.SoftFloatCompare;
    return C;
  }();
  const auto& Runtime = CachedRuntime.Runtime;
  if (memory_snapshot()) {
    if (!CachedRuntime.Valid) {
      Result.Error = "Missing memory or soft-float runtime imports";
      return Result;
    }
    if (HoistFastMemHelpers) {
      Imports.HoistFastMemHelpers = true;
      Imports.InlineExternalTLB = InlineExternalTLB;
      // Disjoint sentinel range strictly above Runtime.FunctionImports and
      // ResolveTailTarget sentinel (Runtime.FunctionImports.size()).
      Imports.HoistFastMemImportBase = static_cast<uint32_t>(Runtime.FunctionImports.size()) + 1u;
    }
    const auto& T = CachedRuntime.TemplateImports;
    Imports.MemoryLoad = T.MemoryLoad;
    Imports.MemoryStore = T.MemoryStore;
    Imports.MemoryAtomic = T.MemoryAtomic;
    Imports.MemoryLoadVector = T.MemoryLoadVector;
    Imports.MemoryStoreVector = T.MemoryStoreVector;
    Imports.MemoryCAS128 = T.MemoryCAS128;
    Imports.MemoryBulkSet = T.MemoryBulkSet;
    Imports.MemoryBulkCopy = T.MemoryBulkCopy;
    Imports.SSEFloat32 = T.SSEFloat32;
    Imports.SSEFloat64 = T.SSEFloat64;
    Imports.SSEHalfConvert = T.SSEHalfConvert;
    Imports.SSEFMA32 = T.SSEFMA32;
    Imports.SSEFMA64 = T.SSEFMA64;
    Imports.CPUID = T.CPUID;
    Imports.XGetBV = T.XGetBV;
    Imports.CycleCounter = T.CycleCounter;
    Imports.ProcessorID = T.ProcessorID;
    Imports.Random = T.Random;
    Imports.SoftFloatBinary = T.SoftFloatBinary;
    Imports.SoftFloatConvert = T.SoftFloatConvert;
    Imports.SoftFloatFromInteger = T.SoftFloatFromInteger;
    Imports.SoftFloatToInteger = T.SoftFloatToInteger;
    Imports.SoftFloatUnary = T.SoftFloatUnary;
    Imports.SoftFloatCompare = T.SoftFloatCompare;
    Imports.SegmentDescriptor = T.SegmentDescriptor;
  }
#endif
#if defined(WAFEX_SNAPSHOT_COMPILER)
  // Honor guest MXCSR rounding/DAZ/FTZ on x86-64 ExternalMM snapshots instead
  // of bypassing checks via NativeFloatMath (which silently breaks ROUND* /
  // DAZTest / CVT* whenever MXCSR != 0x1f80).
  Imports.NativeFloatMath = !(Arch == FEXCore::GuestArch::X86_64 && memory_snapshot());
#else
  Imports.NativeFloatMath = true;
#endif
  Imports.IsArm64Guest = (Arch == FEXCore::GuestArch::Arm64);
  Imports.IsX86Guest = (Arch == FEXCore::GuestArch::X86_64 || Arch == FEXCore::GuestArch::X86_32);
  Imports.UseRelaxedFma = UseRelaxedFma;
  if (EnableTailChaining) {
    if (!Builder.TryImportTable("env", "__indirect_function_table", 0)) {
      Result.Error = "Failed to import shared table64";
      return Result;
    }
    Imports.TailBlockType = BlockTypeIdx;
    Imports.EnablePrivateGlobalMIC = true;
    Imports.PrivateGlobalBase = 0;
#if defined(WAFEX_SNAPSHOT_COMPILER)
    if (memory_snapshot()) {
      // In memory_snapshot() mode, Builder imports only Compilation.UsedImports
      // in compact order. Use a disjoint sentinel id and keep DirectFunctionBaseIndex
      // unset so ImportTracker assigns compact indices matching Builder 1:1.
      Imports.ResolveTailTarget = static_cast<uint32_t>(Runtime.FunctionImports.size());
    } else
#endif
    {
      const auto ResolveIdx = Builder.TryImportFunction("env", "WafexResolveTailTarget", BlockTypeIdx);
      if (!ResolveIdx) {
        Result.Error = "Failed to import WafexResolveTailTarget";
        return Result;
      }
      Imports.ResolveTailTarget = *ResolveIdx;
      Imports.DirectFunctionBaseIndex = *ResolveIdx + 1;
    }
#if defined(WAFEX_SNAPSHOT_COMPILER)
    // Standalone ExternalMM routes syscalls through the kernel trap boundary;
    // never emit inline ThreadDispatchRemoveCodeEntry getpid shortcuts.
    if (!memory_snapshot())
#endif
    if (Arch == FEXCore::GuestArch::Arm64 || Arch == FEXCore::GuestArch::RiscV64 ||
        Arch == FEXCore::GuestArch::X86_64) {
      Imports.InlineArm64GetpidOffset =
          offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadDispatchRemoveCodeEntry);
      Imports.InlineGetpidResultReg = (Arch == FEXCore::GuestArch::RiscV64) ? 10u : 0u;
      if (Arch == FEXCore::GuestArch::X86_64) {
        Imports.InlineGetpidNrOffset =
            offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RAX]);
        Imports.InlineGetpidNr = 39;
        Imports.InlineGetpidRipAdvance = 2;
      }
    }
  }

  GuestRegionSpec Spec {Code, CodeSize, BasePC, EntryPC, MaxInstructions, IsThumb};
  Spec.LiveSpecGPRs.assign(LiveSpecGPRs.begin(), LiveSpecGPRs.end());
  FEXCore::CPU::Wasm64IRCompileResult Compilation;
  Impl::DirectCallSite CallSite {};
#if defined(WAFEX_SNAPSHOT_COMPILER_FRONTEND_REUSE)
  g_snap_reuse.PendingTpl.Active = false;
  g_snap_reuse.RequestedMaxInsns = MaxInstructions;
  bool TplVerifyPending = false;
  std::vector<uint8_t> TplVerifyBytes;
  SnapshotReuseState::WasmTemplateEntry TplMeta {};
  if (g_snap_reuse.TemplateMode && g_snap_reuse.ActiveForRequest &&
      Arch == FEXCore::GuestArch::X86_64 && memory_snapshot() && !Compat32 &&
      EnableMultiblock && !IsThumb && LiveSpecGPRs.empty() &&
      Code && CodeSize > 0U && EntryPC == BasePC) {
    Imports.EnablePcRelocCapture = true;
    uint64_t TplP2Base = 0ULL;
    size_t TplP2Size = 0U;
    const bool TplHasP2 = snapshot_has_page2() && snapshot_get_page2(&TplP2Base, &TplP2Size);
    const uint8_t* TplP2Ptr = TplHasP2 ? snapshot_get_page2_ptr() : nullptr;
    uint64_t P2HintTarget = 0ULL;
    if (SnapshotTemplateTryPatch(
            EntryPC, Code, CodeSize, TplHasP2, TplP2Base, TplP2Ptr, TplP2Size,
            MaxInstructions, TplVerifyBytes, TplMeta, &P2HintTarget)) {
      if (TplMeta.HasCallSite && !TplHasP2 && snapshot_branch_page_allowed() &&
          snapshot_try_request_branch_page(
              EntryPC + static_cast<uint64_t>(TplMeta.CallSiteTargetDelta))) {
        ++g_snap_reuse.Status5Aborts;
        Result.Success = false;
        return Result;
      }
      ++g_snap_reuse.TemplateHits;
      if (!g_snap_reuse.TemplateVerify) {
        ++g_snap_reuse.CodegenCallsSaved;
        set_isolated_rmw((TplMeta.SnapshotMarkerFlags & kSnapshotMarkerIsolatedRmw) != 0U);
        set_isolated_split_store((TplMeta.SnapshotMarkerFlags & kSnapshotMarkerIsolatedSplitStore) != 0U);
        set_snapshot_decoded_end(TplMeta.DecodedBytes);
        if (TplHasP2 && TplMeta.VerP2Span > 0U) {
          snapshot_record_used_page2(TplP2Base, TplMeta.VerP2Offset, TplMeta.VerP2Span);
        }
        snapshot_replay_markers(
            TplMeta.MarkerOffsetsView,
            TplMeta.MarkerNormBits, TplMeta.MarkerCount,
            (TplMeta.SnapshotMarkerFlags & kSnapshotMarkerIsolatedRmw) != 0U);
        Result.DecodedInstructions = TplMeta.DecodedInsns;
        Result.DecodedBytes = TplMeta.DecodedBytes;
        Result.Telemetry.PostRA = true;
        Result.Telemetry.PostBlockCount = TplMeta.PostBlockCount;
        Result.Telemetry.PostTotalOps = TplMeta.PostTotalOps;
        Result.WasmModuleBytes = std::move(TplVerifyBytes);
        Result.Success = true;
        g_snap_reuse.LastHit = true;
        return Result;
      }
      TplVerifyPending = true;
    } else if (P2HintTarget != 0ULL && snapshot_try_request_branch_page(P2HintTarget)) {
      ++g_snap_reuse.TemplateP2Peeks;
      ++g_snap_reuse.Status5Aborts;
      Result.Success = false;
      return Result;
    } else {
      ++g_snap_reuse.TemplateMisses;
    }
  }
  struct TplVerifyGuard {
    bool Active {false};
    explicit TplVerifyGuard(bool On) : Active(On) {
      if (Active) {
        g_snap_reuse.TemplateVerifyActive = true;
        snapshot_verify_candidate(true);
      }
    }
    ~TplVerifyGuard() {
      if (Active) {
        g_snap_reuse.TemplateVerifyActive = false;
        snapshot_verify_candidate(false);
      }
    }
  } TplVGuard(TplVerifyPending);
#endif
#if defined(WAFEX_FRONTEND_REUSE_HOOK)
  // Z3 W497: arm the opt-in frontend reuse query for this single CompileRegion.
  Impl_->InitFrontendReuse();
  if (Impl_->Reuse.Enabled && Arch == FEXCore::GuestArch::X86_64) {
    Impl_->Reuse.QueryArmed = true;
    Impl_->Reuse.TailChaining = EnableTailChaining;
    Impl_->Reuse.Hoist = HoistFastMemHelpers;
    Impl_->Reuse.Elide = ElideStraightlineBudgetCheck;
    Impl_->Reuse.InlineTLB = InlineExternalTLB;
    Impl_->Reuse.Mem32 = UseMem32;
    Impl_->Reuse.MemoryPages = MemoryPages;
  }
  const bool SingleRegionOk = Impl_->CompileSingleRegionIR(
          Arch, Spec, Imports,
          Result.DecodedInstructions, &Result.Telemetry, Compilation, Result.Error,
          EnableMultiblock && Arch == FEXCore::GuestArch::X86_64, &Result.DecodedBytes, Compat32,
          EnableTailChaining ? &CallSite : nullptr);
  Impl_->Reuse.QueryArmed = false;
  if (!SingleRegionOk) {
    return Result;
  }
#else
  if (!Impl_->CompileSingleRegionIR(
          Arch, Spec, Imports,
          Result.DecodedInstructions, &Result.Telemetry, Compilation, Result.Error,
          EnableMultiblock && Arch == FEXCore::GuestArch::X86_64, &Result.DecodedBytes, Compat32,
          EnableTailChaining ? &CallSite : nullptr)) {
    return Result;
  }
#endif
#if defined(WAFEX_EXPERIMENTAL_CIR_EXPORT)
  if (const auto* Dest = snapshot_cold_destination(); Dest && !Dest->empty()) {
    Result.Success = true;
    return Result;
  }
#endif

#if defined(WAFEX_SNAPSHOT_COMPILER)
  // H1-w306 (v1.9.40): Direct `call rel32` leaf inlining (same-page or 2-page via H1-w303).
  // Reuses CompileBatchRegionsExternalMM([Caller, Leaf, Cont]) with direct intra-module
  // return_call $Leaf and return_call $Cont while preserving literal `push fallthroughPC`
  // so any #PF inside the leaf sees exact RSP = RSP0 - 8 and [RSP] == fallthroughPC.
  if (memory_snapshot() && !Compat32 && EnableMultiblock && EnableTailChaining &&
      Arch == FEXCore::GuestArch::X86_64 && snapshot_branch_page_allowed() &&
      !snapshot_has_branch_page_request() &&
      Impl_->Thread && Impl_->Thread->FrontendDecoder) {
    if (CallSite.Instructions) {
      const uint32_t CallerInsns = CallSite.Instructions;
      const uint32_t CallerBytes = CallSite.Bytes;
      const uint64_t FallthroughPC = EntryPC + CallerBytes;
      const uint64_t TargetPC = CallSite.Target;
      {
        const uint64_t P1Base = EntryPC & ~4095ULL;
        const uint64_t TargetPage = TargetPC & ~4095ULL;
        const int64_t DeltaPages =
            static_cast<int64_t>(TargetPage >> 12) - static_cast<int64_t>(P1Base >> 12);
        const bool SamePage = (TargetPage == P1Base);
        const bool DeltaOk = SamePage || (DeltaPages >= -0x7fffffLL && DeltaPages <= 0x7fffffLL && DeltaPages != 0);
        if (DeltaOk) {
          uint64_t P2Base = 0;
          size_t P2Size = 0;
          const bool HasP2 = snapshot_get_page2(&P2Base, &P2Size);
          const uint8_t* P2Ptr = HasP2 ? snapshot_get_page2_ptr() : nullptr;
          if (SamePage || HasP2) {
            const uint8_t* LeafBuf = SamePage ? Code : P2Ptr;
            const uint64_t LeafBufBase = SamePage ? BasePC : P2Base;
            const size_t LeafBufSize = SamePage ? CodeSize : P2Size;
            const bool LeafInBuf =
                LeafBuf != nullptr && TargetPC >= LeafBufBase && TargetPC - LeafBufBase < LeafBufSize;
            if (LeafInBuf && (SamePage || TargetPage == P2Base)) {
              const size_t LeafStart = static_cast<size_t>(TargetPC - LeafBufBase);
              const size_t ScanLimit = std::min<size_t>(LeafBufSize - LeafStart, 48u);
              size_t RetEndOff = 0;
              for (size_t k = 0; k < ScanLimit; ++k) {
                const uint8_t b = LeafBuf[LeafStart + k];
                if (b == 0xE8u || b == 0x9Au || b == 0xCCu || b == 0xF4u || b == 0xFFu) break;
                if (b == 0x0Fu && k + 1u < ScanLimit &&
                    (LeafBuf[LeafStart + k + 1u] == 0x05u || LeafBuf[LeafStart + k + 1u] == 0x0Bu)) break;
                if (((b >= 0x70u && b <= 0x7Fu) || b == 0xEBu || (b >= 0xE0u && b <= 0xE3u)) &&
                    k + 1u < ScanLimit && static_cast<int8_t>(LeafBuf[LeafStart + k + 1u]) < 0) break;
                if (b == 0xC3u) { RetEndOff = k + 1u; break; }
              }
              const bool ContInP1 =
                  FallthroughPC >= BasePC && FallthroughPC - BasePC < CodeSize;
              if (RetEndOff > 0 && ContInP1) {
                const uint32_t ContMax = (CallerInsns + 12u < 64u) ? (64u - CallerInsns - 12u) : 0u;
                if (ContMax >= 1u) {
                  GuestRegionSpec LeafRegions[3] {};
                  LeafRegions[0] = {Code, CodeSize, BasePC, EntryPC, CallerInsns, false, false};
                  LeafRegions[1] = {LeafBuf + LeafStart, RetEndOff, TargetPC, TargetPC, 12u, false, false};
                  LeafRegions[1].AllowedReturnTargets.push_back(FallthroughPC);
                  LeafRegions[2] = {Code, CodeSize, BasePC, FallthroughPC, ContMax, false, true};
                  const bool PrevOmit = g_inline_leaf_omit_epoch;
                  g_inline_leaf_omit_epoch = true;
                  snapshot_begin_leaf_batch();
                  const auto LeafMod = CompileBatchRegionsExternalMM(
                      Arch, std::span<const GuestRegionSpec>(LeafRegions, 3), MemoryPages,
                      /*EnableTailChaining=*/true, /*EnableDirectModuleCalls=*/true,
                      AddressMode, HoistFastMemHelpers, /*ElideStraightlineBudgetCheck=*/false,
                      /*EnableMultiblock=*/true, InlineExternalTLB, Compat32,
                      snapshot_reset_batch_region);
                  snapshot_end_leaf_batch();
                  g_inline_leaf_omit_epoch = PrevOmit;
                  if (LeafMod.Success && LeafMod.RegionCount == 3u &&
                      LeafMod.DecodedInstructions.size() == 3u &&
                      LeafMod.DecodedInstructions[1] > 0u && LeafMod.DecodedInstructions[1] <= 12u &&
                      LeafMod.WasmModuleBytes.size() <= 50000u &&
                      LeafMod.DecodedBytes.size() == 3u &&
                      CallerInsns + LeafMod.DecodedInstructions[1] + LeafMod.DecodedInstructions[2] <= 64u) {
                    auto Bytes = LeafMod.WasmModuleBytes;
                    size_t pos = 8;
                    auto ReadUleb = [&](size_t& p) -> uint32_t {
                      uint32_t v = 0, sh = 0;
                      while (p < Bytes.size()) {
                        uint8_t x = Bytes[p++];
                        v |= uint32_t{x & 0x7fu} << sh;
                        if (!(x & 0x80u)) break;
                        sh += 7u;
                      }
                      return v;
                    };
                    bool Renamed = false;
                    while (pos < Bytes.size()) {
                      const uint8_t sid = Bytes[pos++];
                      const size_t szPos = pos;
                      const uint32_t ssz = ReadUleb(pos);
                      const size_t bStart = pos;
                      const size_t bEnd = bStart + ssz;
                      if (sid == 7u && bEnd <= Bytes.size()) {
                        // Rewrite Export section to strictly 1 export ("run" -> b0 / FirstRegionFuncIndex)
                        // so snapshot-block.mjs's single-entry ABI contract accepts the module unchanged.
                        std::vector<uint8_t> NewSec;
                        NewSec.push_back(1u); // export count = 1
                        NewSec.push_back(3u); // name len = 3
                        NewSec.push_back('r');
                        NewSec.push_back('u');
                        NewSec.push_back('n');
                        NewSec.push_back(0u); // func export kind
                        uint32_t fnIdx = LeafMod.FirstRegionFuncIndex;
                        do {
                          uint8_t x = static_cast<uint8_t>(fnIdx & 0x7fu);
                          fnIdx >>= 7u;
                          if (fnIdx) x |= 0x80u;
                          NewSec.push_back(x);
                        } while (fnIdx);
                        std::vector<uint8_t> SecLen;
                        uint32_t newSz = static_cast<uint32_t>(NewSec.size());
                        do {
                          uint8_t x = static_cast<uint8_t>(newSz & 0x7fu);
                          newSz >>= 7u;
                          if (newSz) x |= 0x80u;
                          SecLen.push_back(x);
                        } while (newSz);
                        Bytes.erase(Bytes.begin() + static_cast<ptrdiff_t>(szPos),
                                    Bytes.begin() + static_cast<ptrdiff_t>(bEnd));
                        Bytes.insert(Bytes.begin() + static_cast<ptrdiff_t>(szPos),
                                     SecLen.begin(), SecLen.end());
                        Bytes.insert(Bytes.begin() + static_cast<ptrdiff_t>(szPos + SecLen.size()),
                                     NewSec.begin(), NewSec.end());
                        Renamed = true;
                        break;
                      }
                      pos = bEnd;
                    }
                    if (Renamed) {
                      if (!SamePage) {
                        snapshot_record_used_page2(
                            P2Base, static_cast<uint32_t>(TargetPC - P2Base),
                            static_cast<uint32_t>(RetEndOff));
                      }
                      Result.Success = true;
                      Result.Error.clear();
                      Result.WasmModuleBytes = std::move(Bytes);
                      Result.DecodedInstructions =
                          CallerInsns + LeafMod.DecodedInstructions[1] + LeafMod.DecodedInstructions[2];
                      Result.DecodedBytes = CallerBytes + LeafMod.DecodedBytes[2];
                      return Result;
                    }
                  }
                }
              }
            }
          }
        }
      }
    }
  }
#endif

#if defined(WAFEX_SNAPSHOT_COMPILER)
  if (memory_snapshot()) {
    static constexpr const char* kHoistableFastMemNames[12] = {
      "WafexFastMemLoad8",
      "WafexFastMemLoad16",
      "WafexFastMemLoad32",
      "WafexFastMemLoad64",
      "WafexFastMemLoad128",
      "WafexFastMemStore8",
      "WafexFastMemStore16",
      "WafexFastMemStore32",
      "WafexFastMemStore64",
      "WafexFastMemStore128",
      "WafexFastMemProbeReadSpan",
      "WafexFastMemProbeWriteSpan",
    };
    auto MakeHoistableFastMemType = [](uint32_t Slot) -> CodeEmitter::FunctionType {
      using VT = CodeEmitter::ValType;
      if (Slot <= 3u) {
        return {{VT::I64, VT::I64, VT::I64, VT::I64}, {VT::I64, VT::I32}};
      }
      if (Slot == 4u) {
        return {{VT::I64, VT::I64, VT::I64, VT::I64}, {VT::V128, VT::I32}};
      }
      if (Slot <= 8u) {
        return {{VT::I64, VT::I64, VT::I64, VT::I64, VT::I64}, {VT::I32}};
      }
      if (Slot == 9u) {
        return {{VT::I64, VT::V128, VT::I64, VT::I64, VT::I64}, {VT::I32}};
      }
      return {{VT::I64, VT::I64, VT::I64, VT::I64}, {VT::I64}};
    };
    for (uint32_t i : Compilation.UsedImports) {
      if (EnableTailChaining && Imports.ResolveTailTarget && i == *Imports.ResolveTailTarget) {
        if (!Builder.TryImportFunction("env", "WafexResolveTailTarget", BlockTypeIdx)) {
          Result.Error = "Failed to import WafexResolveTailTarget";
          return Result;
        }
        continue;
      }
      if (Imports.HoistFastMemHelpers && Imports.HoistFastMemImportBase &&
          i >= *Imports.HoistFastMemImportBase &&
          i < *Imports.HoistFastMemImportBase + 12u) {
        const uint32_t Slot = i - *Imports.HoistFastMemImportBase;
        const uint32_t TypeIdx = Builder.GetOrAddType(MakeHoistableFastMemType(Slot));
        if (!Builder.TryImportFunction("env", kHoistableFastMemNames[Slot], TypeIdx)) {
          Result.Error = "Failed to import hoisted FastMem helper";
          return Result;
        }
        continue;
      }
      if (i != Imports.MemoryLoad && i != Imports.MemoryStore && i != Imports.MemoryAtomic &&
          i != Imports.MemoryLoadVector && i != Imports.MemoryStoreVector &&
          i != Imports.MemoryCAS128 && i != Imports.MemoryBulkSet && i != Imports.MemoryBulkCopy &&
          i != Imports.SSEFloat32 && i != Imports.SSEFloat64 && i != Imports.SSEHalfConvert &&
          i != Imports.SSEFMA32 && i != Imports.SSEFMA64 &&
          i != Imports.CPUID && i != Imports.XGetBV && i != Imports.CycleCounter &&
          i != Imports.ProcessorID && i != Imports.Random &&
          i != Imports.SoftFloatBinary && i != Imports.SoftFloatConvert &&
          i != Imports.SoftFloatFromInteger && i != Imports.SoftFloatToInteger &&
          i != Imports.SoftFloatUnary && i != Imports.SoftFloatCompare &&
          i != Imports.SegmentDescriptor) {
        Result.Error = "Unexpected snapshot runtime import";
        return Result;
      }
      const auto& Import = Runtime.FunctionImports[i];
      if (!Builder.TryImportFunction(Import.Module.Buf, Import.Field.Buf, Builder.GetOrAddType(Import.Type))) {
        Result.Error = "Cannot import memory runtime helper";
        return Result;
      }
    }
  }
#endif
  const uint32_t FuncIdx = Builder.AddFunction(BlockTypeIdx);
  if (!Builder.ExportFunction(FuncIdx, CodeEmitter::WasmName {"run"})) {
    Result.Error = "Failed to export run function";
    return Result;
  }
  const CodeEmitter::WasmFunctionBody Body {
      Compilation.FunctionBody.data(), Compilation.FunctionBody.size()};
  if (!Builder.SetCodeBody(FuncIdx, Body)) {
    Result.Error = "Failed to set compiled Wasm64 body";
    return Result;
  }
  for (const auto& Helper : Compilation.InternalHelpers) {
    const uint32_t HelperTypeIdx = Builder.GetOrAddType(Helper.Type);
    const uint32_t HelperIdx = Builder.AddFunction(HelperTypeIdx);
    const CodeEmitter::WasmFunctionBody HelperBody {Helper.Body.data(), Helper.Body.size()};
    if (!Builder.SetCodeBody(HelperIdx, HelperBody)) {
      Result.Error = "Failed to set compiled Wasm64 internal helper body";
      return Result;
    }
  }

  // C3-w114: Init private MIC globals to UINT64_C(0x100000000) (low-32 == 0),
  // a sentinel forbidden by SnapshotDispatch.c:307, ExternalCodeCacheFreestanding.c:293,
  // and TailCache.h, so hot MIC hit paths can drop the redundant `i64.eqz; br_if` epoch check.
  std::vector<CodeEmitter::ModuleBuilder::GlobalDef> PrivateGlobals(
      Compilation.PrivateGlobalCount, {CodeEmitter::ValType::I64, UINT64_C(0x100000000)});
#if defined(WAFEX_SNAPSHOT_COMPILER_FRONTEND_REUSE)
  size_t Func0BodyOffset = 0U;
  const auto ModuleVec = Builder.FinalizeWithGlobals(PrivateGlobals, &Func0BodyOffset);
  Result.WasmModuleBytes.assign(ModuleVec.begin(), ModuleVec.end());
  if (g_snap_reuse.TemplateMode && g_snap_reuse.ActiveForRequest) {
    if (TplVerifyPending) {
      if (TplVerifyBytes.size() == Result.WasmModuleBytes.size() &&
          (TplVerifyBytes.empty() ||
           std::memcmp(TplVerifyBytes.data(), Result.WasmModuleBytes.data(), TplVerifyBytes.size()) == 0)) {
        ++g_snap_reuse.TemplateVerifyExact;
      } else {
        ++g_snap_reuse.TemplateVerifyMismatch;
      }
      TplVGuard.Active = false;
      g_snap_reuse.TemplateVerifyActive = false;
      snapshot_verify_candidate(false);
      snapshot_replay_markers(
          TplMeta.MarkerOffsets.empty() ? nullptr : TplMeta.MarkerOffsets.data(),
          TplMeta.MarkerNormBits, TplMeta.MarkerCount,
          (TplMeta.SnapshotMarkerFlags & kSnapshotMarkerIsolatedRmw) != 0U);
      g_snap_reuse.LastHit = true;
    } else if (g_snap_reuse.PendingTpl.Active && !g_snap_reuse.TemplateVerifyActive) {
      if (Compilation.PcRelocDecline == FEXCore::CPU::WasmPcRelocDecline::None) {
        const bool HasCS = (CallSite.Instructions != 0U);
        const int64_t CSDelta = HasCS ? static_cast<int64_t>(CallSite.Target - EntryPC) : 0;
        SnapshotTemplateStore(
            g_snap_reuse.PendingTpl, Result.WasmModuleBytes, Func0BodyOffset,
            Compilation.PcRelocs, Result.DecodedInstructions, Result.DecodedBytes,
            Result.Telemetry.PostBlockCount, Result.Telemetry.PostTotalOps,
            HasCS, CSDelta);
      } else {
        SnapshotTemplateNoteDecline(1U);
      }
    }
    g_snap_reuse.PendingTpl.Active = false;
    g_snap_reuse.RequestedMaxInsns = 0U;
  }
#else
  const auto ModuleVec = PrivateGlobals.empty()
      ? Builder.Finalize()
      : Builder.FinalizeWithGlobals(PrivateGlobals);
  Result.WasmModuleBytes.assign(ModuleVec.begin(), ModuleVec.end());
#endif
  if (CacheActive) {
    (void)BlockCache.Store(CacheKeyHi, CacheKeyLo, static_cast<uint32_t>(Arch), Result.WasmModuleBytes);
  }
  Result.Success = true;
  return Result;
}

GuestBatchCompileResult GuestIRCompiler::CompileBatchRegions(
    FEXCore::GuestArch Arch,
    std::span<const GuestRegionSpec> Regions,
    uint64_t MemoryPages,
    bool EnableTailChaining,
    bool EnableDirectModuleCalls,
    bool StaticAOT,
    bool AllowSkipFailed) {
  GuestBatchCompileResult Result;
  Result.Arch = Arch;
  Result.RegionCount = static_cast<uint32_t>(Regions.size());

  if (!Impl_ || !Impl_->CtxImpl || !Impl_->Thread || !Impl_->Thread->PassManager) {
    Result.Error = "FEXCore context initialization failed";
    return Result;
  }
  if (Regions.empty()) {
    Result.Error = "Empty batch region list";
    return Result;
  }

  BatchCaptureState Capture;

  FEXCore::CPU::BatchModuleCodeManager::Config MgrCfg;
  MgrCfg.BlocksPerGeneration = static_cast<uint32_t>(Regions.size());
  MgrCfg.MaximumMemoryPages = MemoryPages;
  MgrCfg.Commit = BatchCaptureState::Commit;
  MgrCfg.UserData = &Capture;
  if (EnableTailChaining) {
    FEXCore::CPU::BatchModuleCodeManager::FunctionImport TailImport;
    TailImport.Module = CodeEmitter::WasmName{"env"};
    TailImport.Field = CodeEmitter::WasmName{"WafexResolveTailTarget"};
    TailImport.Type = CodeEmitter::BlockABIType();
    MgrCfg.FunctionImports.push_back(TailImport);
  }

  FEXCore::CPU::WasmSystemImports BaseImports {};
  BaseImports.DirectFlatGuestMemory = true;
  BaseImports.NativeFloatMath = true;
  {
    static const bool UseRelaxedFma = []() {
      const char* DisableFma = std::getenv("WAFEX_DISABLE_RELAXED_FMA");
      return !(DisableFma && DisableFma[0] == '1');
    }();
    BaseImports.UseRelaxedFma = UseRelaxedFma;
  }
  BaseImports.OmitDirectModuleEpochCheck = EnableTailChaining && EnableDirectModuleCalls && StaticAOT;

  uint32_t InitialDefinedIdx = 0;
  {
    FEXCore::CPU::BatchModuleCodeManager ProbeMgr{MgrCfg};
    InitialDefinedIdx = ProbeMgr.NextDefinedFunctionIndex().value_or(0);
    if (EnableTailChaining) {
      BaseImports.ResolveTailTarget = ProbeMgr.FindFunctionImport("env", "WafexResolveTailTarget");
      BaseImports.TailBlockType = ProbeMgr.TailBlockTypeIndex();
      if (Arch == FEXCore::GuestArch::Arm64 || Arch == FEXCore::GuestArch::RiscV64 ||
          Arch == FEXCore::GuestArch::X86_64) {
        BaseImports.InlineArm64GetpidOffset =
            offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadDispatchRemoveCodeEntry);
        BaseImports.InlineGetpidResultReg = (Arch == FEXCore::GuestArch::RiscV64) ? 10u : 0u;
        if (Arch == FEXCore::GuestArch::X86_64) {
          BaseImports.InlineGetpidNrOffset =
              offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RAX]);
          BaseImports.InlineGetpidNr = 39;
          BaseImports.InlineGetpidRipAdvance = 2;
        }
      }
    }
  }

  std::vector<GuestRegionSpec> ActiveRegions;
  std::vector<uint32_t> ActiveIndices;
  std::vector<FEXCore::CPU::WasmDirectModuleTarget> DirectTargets;
  std::vector<FEXCore::CPU::WasmDirectModuleTarget> DirectReturnTargets;
  std::vector<size_t> ExpectedHelperCounts;
  if (AllowSkipFailed || (EnableDirectModuleCalls && Regions.size() > 1)) {
    ActiveRegions.reserve(Regions.size());
    ActiveIndices.reserve(Regions.size());
    DirectTargets.reserve(Regions.size());
    ExpectedHelperCounts.reserve(Regions.size());
    uint32_t NextIdx = InitialDefinedIdx;
    for (uint32_t idx = 0; idx < Regions.size(); ++idx) {
      const auto& Region = Regions[idx];
      FEXCore::CPU::WasmSystemImports Pass1Imports = BaseImports;
      Pass1Imports.DirectFunctionBaseIndex = NextIdx;
      uint32_t Decoded = 0;
      FEXCore::CPU::Wasm64IRCompileResult Pass1Comp;
      std::string RegionErr;
      if (!Impl_->CompileSingleRegionIR(
              Arch, Region, Pass1Imports,
              Decoded, nullptr, Pass1Comp, RegionErr) ||
          Pass1Comp.FunctionBody.empty()) {
        if (AllowSkipFailed) {
          ++Result.SkippedRegions;
          continue;
        }
        Result.Error = RegionErr.empty() ? "Batch region compilation failed" : std::move(RegionErr);
        return Result;
      }
      ActiveRegions.push_back(Region);
      ActiveIndices.push_back(idx);
      if (EnableDirectModuleCalls) {
        DirectTargets.push_back({Region.EntryPC, NextIdx});
        if (Region.IsReturnTarget) {
          DirectReturnTargets.push_back({Region.EntryPC, NextIdx});
        }
      }
      ExpectedHelperCounts.push_back(Pass1Comp.InternalHelpers.size());
      NextIdx += 1u + static_cast<uint32_t>(Pass1Comp.InternalHelpers.size());
    }
    if (ActiveRegions.empty()) {
      Result.Error = "All regions failed compilation";
      return Result;
    }
    if (EnableDirectModuleCalls && ActiveRegions.size() > 1) {
      std::sort(DirectReturnTargets.begin(), DirectReturnTargets.end(),
                [](const auto& A, const auto& B) { return A.GuestRIP < B.GuestRIP; });
      BaseImports.DirectModuleTargets = DirectTargets;
      BaseImports.DirectModuleReturnTargets = DirectReturnTargets;
    } else {
      DirectTargets.clear();
      DirectReturnTargets.clear();
    }
  } else {
    ActiveRegions.assign(Regions.begin(), Regions.end());
    ActiveIndices.resize(Regions.size());
    for (uint32_t idx = 0; idx < Regions.size(); ++idx) {
      ActiveIndices[idx] = idx;
    }
  }

  Result.RegionCount = static_cast<uint32_t>(ActiveRegions.size());
  Capture.ExpectedCount = ActiveRegions.size();
  MgrCfg.BlocksPerGeneration = static_cast<uint32_t>(ActiveRegions.size());
  FEXCore::CPU::BatchModuleCodeManager Manager{MgrCfg};
  const CodeEmitter::FunctionType BlockType = CodeEmitter::BlockABIType();

  Result.DecodedInstructions.reserve(ActiveRegions.size());
  for (size_t i = 0; i < ActiveRegions.size(); ++i) {
    const auto& Region = ActiveRegions[i];
    FEXCore::CPU::WasmSystemImports RegionImports = BaseImports;
    RegionImports.DirectFunctionBaseIndex = Manager.NextDefinedFunctionIndex();
    std::vector<FEXCore::CPU::WasmDirectModuleTarget> FilteredReturnTargets;
    if (!Region.AllowedReturnTargets.empty() && !DirectReturnTargets.empty()) {
      for (const auto& T : DirectReturnTargets) {
        if (std::find(Region.AllowedReturnTargets.begin(), Region.AllowedReturnTargets.end(), T.GuestRIP) !=
            Region.AllowedReturnTargets.end()) {
          FilteredReturnTargets.push_back(T);
        }
      }
      RegionImports.DirectModuleReturnTargets = FilteredReturnTargets;
    }
    std::vector<FEXCore::CPU::WasmDirectModuleTarget> FilteredIndirectTargets;
    if (!Region.AllowedIndirectTargets.empty() && !DirectTargets.empty()) {
      for (const auto& T : DirectTargets) {
        if (std::find(Region.AllowedIndirectTargets.begin(), Region.AllowedIndirectTargets.end(), T.GuestRIP) !=
            Region.AllowedIndirectTargets.end()) {
          FilteredIndirectTargets.push_back(T);
          if (FilteredIndirectTargets.size() >= 4) break;
        }
      }
      std::sort(FilteredIndirectTargets.begin(), FilteredIndirectTargets.end(),
                [](const auto& A, const auto& B) { return A.GuestRIP < B.GuestRIP; });
      RegionImports.DirectModuleIndirectTargets = FilteredIndirectTargets;
    }

    uint32_t Decoded = 0;
    FEXCore::CPU::Wasm64IRCompileResult Compilation;
    if (!Impl_->CompileSingleRegionIR(
            Arch, Region, RegionImports,
            Decoded, nullptr, Compilation, Result.Error)) {
      return Result;
    }
    if (!ExpectedHelperCounts.empty() && Compilation.InternalHelpers.size() != ExpectedHelperCounts[i]) {
      Result.Error = "Internal helper count changed between batch pass 1 and pass 2";
      return Result;
    }
    Result.DecodedInstructions.push_back(Decoded);

    std::vector<FEXCore::CPU::WasmInternalHelper> Helpers;
    Helpers.reserve(Compilation.InternalHelpers.size());
    for (const auto& Helper : Compilation.InternalHelpers) {
      Helpers.push_back({
          Helper.Type,
          {Helper.Body.data(), Helper.Body.size()},
          std::span<const CodeEmitter::BranchHint>{Helper.BranchHints},
      });
    }

    const CodeEmitter::WasmFunctionBody Body {
        Compilation.FunctionBody.data(), Compilation.FunctionBody.size()};
    const auto Handle = Manager.CreateFunction(
        Body, BlockType, nullptr, std::span<const uint32_t>{Compilation.UsedImports},
        std::span<const FEXCore::CPU::WasmInternalHelper>{Helpers},
        std::span<const CodeEmitter::BranchHint>{Compilation.BranchHints});
    if (!Handle.Valid()) {
      Result.Error = "BatchModuleCodeManager::CreateFunction failed";
      return Result;
    }
  }

  if (Capture.ModuleBytes.empty()) {
    Result.Error = "BatchModuleCodeManager did not commit module bytes";
    return Result;
  }

  Result.CompiledRegionIndices = std::move(ActiveIndices);
  Result.WasmModuleBytes = std::move(Capture.ModuleBytes);
  Result.Success = true;
  return Result;
}

GuestBatchCompileResult GuestIRCompiler::CompileBatchRegionsExternalMM(
    FEXCore::GuestArch Arch,
    std::span<const GuestRegionSpec> Regions,
    uint64_t MemoryPages,
    bool EnableTailChaining,
    bool EnableDirectModuleCalls,
    WasmAddressMode AddressMode,
    bool HoistFastMemHelpers,
    bool ElideStraightlineBudgetCheck,
    bool EnableMultiblock,
    bool InlineExternalTLB,
    bool Compat32,
    void (*BeforeRegion)(uint64_t EntryPC)) {
  GuestBatchCompileResult Result;
  Result.Arch = Arch;
  Result.RegionCount = static_cast<uint32_t>(Regions.size());

#if !defined(WAFEX_SNAPSHOT_COMPILER)
  (void)MemoryPages; (void)EnableTailChaining; (void)EnableDirectModuleCalls;
  (void)AddressMode; (void)HoistFastMemHelpers; (void)ElideStraightlineBudgetCheck;
  (void)EnableMultiblock; (void)InlineExternalTLB; (void)Compat32; (void)BeforeRegion;
  Result.Error = "CompileBatchRegionsExternalMM requires WAFEX_SNAPSHOT_COMPILER";
  return Result;
#else
  if (!Impl_ || !Impl_->CtxImpl || !Impl_->Thread || !Impl_->Thread->PassManager) {
    Result.Error = "FEXCore context initialization failed";
    return Result;
  }
  if (Regions.empty() || Regions.size() > 8) {
    Result.Error = "Batch ExternalMM region count must be 1..8";
    return Result;
  }
  if (!memory_snapshot()) {
    Result.Error = "CompileBatchRegionsExternalMM requires memory_snapshot() mode";
    return Result;
  }

  static const bool UseRelaxedFma = []() {
    const char* DisableFma = std::getenv("WAFEX_DISABLE_RELAXED_FMA");
    return !(DisableFma && DisableFma[0] == '1');
  }();

  FEXCore::CPU::BatchModuleCodeManager::Config Runtime {};
  FEXCore::CPU::AddWasmRuntimeImports(Runtime);
  FEXCore::CPU::WasmSystemImports TemplateImports {};
  for (uint32_t i = 0; i < Runtime.FunctionImports.size(); ++i) {
    const auto& Import = Runtime.FunctionImports[i];
    const std::string_view Name {Import.Field.Buf, Import.Field.Len};
    if (Name == "WafexMemoryLoad") TemplateImports.MemoryLoad = i;
    else if (Name == "WafexMemoryStore") TemplateImports.MemoryStore = i;
    else if (Name == "WafexMemoryAtomic") TemplateImports.MemoryAtomic = i;
    else if (Name == "WafexMemoryLoadVector") TemplateImports.MemoryLoadVector = i;
    else if (Name == "WafexMemoryStoreVector") TemplateImports.MemoryStoreVector = i;
    else if (Name == "WafexMemoryCAS128") TemplateImports.MemoryCAS128 = i;
    else if (Name == "WafexMemoryBulkSet") TemplateImports.MemoryBulkSet = i;
    else if (Name == "WafexMemoryBulkCopy") TemplateImports.MemoryBulkCopy = i;
    else if (Name == "WafexSSEFloat32") TemplateImports.SSEFloat32 = i;
    else if (Name == "WafexSSEFloat64") TemplateImports.SSEFloat64 = i;
    else if (Name == "WafexSSEHalfConvert") TemplateImports.SSEHalfConvert = i;
    else if (Name == "WafexSSEFMA32") TemplateImports.SSEFMA32 = i;
    else if (Name == "WafexSSEFMA64") TemplateImports.SSEFMA64 = i;
    else if (Name == "WafexCPUID") TemplateImports.CPUID = i;
    else if (Name == "WafexXGetBV") TemplateImports.XGetBV = i;
    else if (Name == "WafexCycleCounter") TemplateImports.CycleCounter = i;
    else if (Name == "WafexProcessorID") TemplateImports.ProcessorID = i;
    else if (Name == "WafexRandom") TemplateImports.Random = i;
    else if (Name == "WafexSoftFloatBinary") TemplateImports.SoftFloatBinary = i;
    else if (Name == "WafexSoftFloatConvert") TemplateImports.SoftFloatConvert = i;
    else if (Name == "WafexSoftFloatFromInteger") TemplateImports.SoftFloatFromInteger = i;
    else if (Name == "WafexSoftFloatToInteger") TemplateImports.SoftFloatToInteger = i;
    else if (Name == "WafexSoftFloatUnary") TemplateImports.SoftFloatUnary = i;
    else if (Name == "WafexSoftFloatCompare") TemplateImports.SoftFloatCompare = i;
    else if (Name == "WafexLoadSegmentDescriptor") TemplateImports.SegmentDescriptor = i;
  }

  const bool UseMem32 = (AddressMode == WasmAddressMode::Mem32Table32);
  CodeEmitter::ModuleConfig Cfg {
      UseMem32 ? CodeEmitter::TableIndexWidth::I32 : CodeEmitter::TableIndexWidth::I64,
      UseMem32 ? CodeEmitter::MemoryAddressWidth::I32 : CodeEmitter::MemoryAddressWidth::I64};
  CodeEmitter::ModuleBuilder Builder {Cfg};
  const uint64_t MinimumPages = 1;
  if (UseMem32) {
    const uint64_t MaxMem32Pages = (MemoryPages == 0 || MemoryPages > 65536u) ? 65536u : MemoryPages;
    const uint64_t MinMem32Pages = MinimumPages > MaxMem32Pages ? MaxMem32Pages : MinimumPages;
    if (!Builder.ImportSharedMemory32("env", "memory", static_cast<uint32_t>(MinMem32Pages),
                                      static_cast<uint32_t>(MaxMem32Pages))) {
      Result.Error = "Failed to define shared memory32 import";
      return Result;
    }
  } else {
    if (!Builder.ImportSharedMemory64("env", "memory", MinimumPages, MemoryPages)) {
      Result.Error = "Failed to define shared memory64 import";
      return Result;
    }
  }
  const uint32_t BlockTypeIdx = Builder.GetOrAddType(CodeEmitter::BlockABIType());
  if (EnableTailChaining) {
    if (!Builder.TryImportTable("env", "__indirect_function_table", 0)) {
      Result.Error = "Failed to import shared table";
      return Result;
    }
  }

  const uint32_t ResolveSentinel = static_cast<uint32_t>(Runtime.FunctionImports.size());
  const uint32_t HoistSentinel = ResolveSentinel + 1u;

  FEXCore::CPU::WasmSystemImports Pass1Imports = TemplateImports;
  Pass1Imports.DirectFlatGuestMemory = false;
  Pass1Imports.UseMem32Table32 = UseMem32;
  Pass1Imports.ElideStraightlineBudgetCheck = ElideStraightlineBudgetCheck && !EnableTailChaining;
  Pass1Imports.EnableMultiblock = EnableMultiblock;
  Pass1Imports.NativeFloatMath = !(Arch == FEXCore::GuestArch::X86_64 && memory_snapshot());
  Pass1Imports.IsArm64Guest = (Arch == FEXCore::GuestArch::Arm64);
  Pass1Imports.IsX86Guest = (Arch == FEXCore::GuestArch::X86_64 || Arch == FEXCore::GuestArch::X86_32);
  Pass1Imports.UseRelaxedFma = UseRelaxedFma;
  Pass1Imports.OmitDirectModuleEpochCheck = false; // Mandatory epoch check on ExternalMM!
  if (HoistFastMemHelpers) {
    Pass1Imports.HoistFastMemHelpers = true;
    Pass1Imports.InlineExternalTLB = InlineExternalTLB;
    Pass1Imports.HoistFastMemImportBase = HoistSentinel;
  }
  if (EnableTailChaining) {
    Pass1Imports.TailBlockType = BlockTypeIdx;
    Pass1Imports.ResolveTailTarget = ResolveSentinel;
  }

  std::vector<GuestRegionSpec> ActiveRegions;
  std::vector<uint32_t> ActiveIndices;
  std::vector<uint32_t> ActiveDecoded;
  std::vector<uint32_t> ActiveDecodedBytes;
  std::vector<size_t> ExpectedHelperCounts;
  std::vector<uint32_t> ExpectedGlobalCounts;
  std::vector<uint32_t> UsedRuntimeImports;
  bool NeedResolveTail = false;
  bool NeedHoistFastMem = false;

  auto RecordImport = [&](uint32_t Id) {
    if (EnableTailChaining && Id == ResolveSentinel) {
      NeedResolveTail = true;
      return;
    }
    if (HoistFastMemHelpers && Id >= HoistSentinel && Id < HoistSentinel + 12u) {
      NeedHoistFastMem = true;
      // GuestMemoryOps checks MemoryLoad/MemoryStore/Vector presence before emitting hoisted FastMem calls.
      for (const auto& Fb : {TemplateImports.MemoryLoad, TemplateImports.MemoryStore,
                             TemplateImports.MemoryLoadVector, TemplateImports.MemoryStoreVector}) {
        if (Fb && *Fb < Runtime.FunctionImports.size() &&
            std::find(UsedRuntimeImports.begin(), UsedRuntimeImports.end(), *Fb) == UsedRuntimeImports.end()) {
          UsedRuntimeImports.push_back(*Fb);
        }
      }
      return;
    }
    if (Id < Runtime.FunctionImports.size() &&
        std::find(UsedRuntimeImports.begin(), UsedRuntimeImports.end(), Id) == UsedRuntimeImports.end()) {
      UsedRuntimeImports.push_back(Id);
    }
  };

  // Pass 1: discover compact imports, trimmed instruction budgets, and helper counts.
  ActiveRegions.reserve(Regions.size());
  ActiveIndices.reserve(Regions.size());
  ActiveDecoded.reserve(Regions.size());
  ActiveDecodedBytes.reserve(Regions.size());
  ExpectedHelperCounts.reserve(Regions.size());
  for (uint32_t idx = 0; idx < Regions.size(); ++idx) {
    const auto& Region = Regions[idx];
    if (BeforeRegion) BeforeRegion(Region.EntryPC);
    uint32_t Decoded = 0;
    uint32_t DecBytes = 0;
    IRPassTelemetry Tel {};
    FEXCore::CPU::Wasm64IRCompileResult Pass1Comp;
    std::string RegionErr;
    if (!Impl_->CompileSingleRegionIR(
            Arch, Region, Pass1Imports,
            Decoded, &Tel, Pass1Comp, RegionErr,
            EnableMultiblock && Arch == FEXCore::GuestArch::X86_64, &DecBytes, Compat32) ||
        Pass1Comp.FunctionBody.empty() || Decoded == 0) {
      Result.Error = RegionErr.empty() ? "Batch ExternalMM region pass 1 failed" : std::move(RegionErr);
      return Result;
    }
    for (uint32_t Imp : Pass1Comp.UsedImports) RecordImport(Imp);
    GuestRegionSpec Clamped = Region;
    Clamped.MaxInstructions = Decoded;
    ActiveRegions.push_back(std::move(Clamped));
    ActiveIndices.push_back(idx);
    ActiveDecoded.push_back(Decoded);
    ActiveDecodedBytes.push_back(DecBytes);
    ExpectedHelperCounts.push_back(Pass1Comp.InternalHelpers.size());
    ExpectedGlobalCounts.push_back(Pass1Comp.PrivateGlobalCount);
  }

  std::sort(UsedRuntimeImports.begin(), UsedRuntimeImports.end());

  // Build compact import section with exact builder indices for IdentityMode=true in Pass 2.
  FEXCore::CPU::WasmSystemImports Pass2Imports {};
  Pass2Imports.DirectFlatGuestMemory = false;
  Pass2Imports.UseMem32Table32 = UseMem32;
  Pass2Imports.ElideStraightlineBudgetCheck = ElideStraightlineBudgetCheck && !EnableTailChaining;
  Pass2Imports.EnableMultiblock = EnableMultiblock;
  Pass2Imports.NativeFloatMath = Pass1Imports.NativeFloatMath;
  Pass2Imports.IsArm64Guest = Pass1Imports.IsArm64Guest;
  Pass2Imports.IsX86Guest = Pass1Imports.IsX86Guest;
  Pass2Imports.UseRelaxedFma = UseRelaxedFma;
  Pass2Imports.OmitDirectModuleEpochCheck = g_inline_leaf_omit_epoch; // H1-w306: true only for closed [Caller,Leaf,Cont]!

  uint32_t NextImport = 0;
  auto MapField = [&](const std::optional<uint32_t>& Src, std::optional<uint32_t>& Dst, uint32_t OrigIdx, uint32_t MappedIdx) {
    if (Src && *Src == OrigIdx) Dst = MappedIdx;
  };
  for (uint32_t OrigIdx : UsedRuntimeImports) {
    const auto& Import = Runtime.FunctionImports[OrigIdx];
    const auto Added = Builder.TryImportFunction(Import.Module.Buf, Import.Field.Buf, Builder.GetOrAddType(Import.Type));
    if (!Added || *Added != NextImport) {
      Result.Error = "Failed to import batch runtime helper";
      return Result;
    }
    MapField(TemplateImports.MemoryLoad, Pass2Imports.MemoryLoad, OrigIdx, NextImport);
    MapField(TemplateImports.MemoryStore, Pass2Imports.MemoryStore, OrigIdx, NextImport);
    MapField(TemplateImports.MemoryAtomic, Pass2Imports.MemoryAtomic, OrigIdx, NextImport);
    MapField(TemplateImports.MemoryLoadVector, Pass2Imports.MemoryLoadVector, OrigIdx, NextImport);
    MapField(TemplateImports.MemoryStoreVector, Pass2Imports.MemoryStoreVector, OrigIdx, NextImport);
    MapField(TemplateImports.MemoryCAS128, Pass2Imports.MemoryCAS128, OrigIdx, NextImport);
    MapField(TemplateImports.MemoryBulkSet, Pass2Imports.MemoryBulkSet, OrigIdx, NextImport);
    MapField(TemplateImports.MemoryBulkCopy, Pass2Imports.MemoryBulkCopy, OrigIdx, NextImport);
    MapField(TemplateImports.SSEFloat32, Pass2Imports.SSEFloat32, OrigIdx, NextImport);
    MapField(TemplateImports.SSEFloat64, Pass2Imports.SSEFloat64, OrigIdx, NextImport);
    MapField(TemplateImports.SSEHalfConvert, Pass2Imports.SSEHalfConvert, OrigIdx, NextImport);
    MapField(TemplateImports.SSEFMA32, Pass2Imports.SSEFMA32, OrigIdx, NextImport);
    MapField(TemplateImports.SSEFMA64, Pass2Imports.SSEFMA64, OrigIdx, NextImport);
    MapField(TemplateImports.CPUID, Pass2Imports.CPUID, OrigIdx, NextImport);
    MapField(TemplateImports.XGetBV, Pass2Imports.XGetBV, OrigIdx, NextImport);
    MapField(TemplateImports.CycleCounter, Pass2Imports.CycleCounter, OrigIdx, NextImport);
    MapField(TemplateImports.ProcessorID, Pass2Imports.ProcessorID, OrigIdx, NextImport);
    MapField(TemplateImports.Random, Pass2Imports.Random, OrigIdx, NextImport);
    MapField(TemplateImports.SoftFloatBinary, Pass2Imports.SoftFloatBinary, OrigIdx, NextImport);
    MapField(TemplateImports.SoftFloatConvert, Pass2Imports.SoftFloatConvert, OrigIdx, NextImport);
    MapField(TemplateImports.SoftFloatFromInteger, Pass2Imports.SoftFloatFromInteger, OrigIdx, NextImport);
    MapField(TemplateImports.SoftFloatToInteger, Pass2Imports.SoftFloatToInteger, OrigIdx, NextImport);
    MapField(TemplateImports.SoftFloatUnary, Pass2Imports.SoftFloatUnary, OrigIdx, NextImport);
    MapField(TemplateImports.SoftFloatCompare, Pass2Imports.SoftFloatCompare, OrigIdx, NextImport);
    MapField(TemplateImports.SegmentDescriptor, Pass2Imports.SegmentDescriptor, OrigIdx, NextImport);
    ++NextImport;
  }
  if (EnableTailChaining && NeedResolveTail) {
    const auto Added = Builder.TryImportFunction("env", "WafexResolveTailTarget", BlockTypeIdx);
    if (!Added || *Added != NextImport) {
      Result.Error = "Failed to import batch WafexResolveTailTarget";
      return Result;
    }
    Pass2Imports.TailBlockType = BlockTypeIdx;
    Pass2Imports.ResolveTailTarget = NextImport++;
    Pass2Imports.EnablePrivateGlobalMIC = true;
  }
  if (HoistFastMemHelpers && NeedHoistFastMem) {
    static constexpr const char* kHoistableFastMemNames[12] = {
      "WafexFastMemLoad8", "WafexFastMemLoad16", "WafexFastMemLoad32", "WafexFastMemLoad64",
      "WafexFastMemLoad128", "WafexFastMemStore8", "WafexFastMemStore16", "WafexFastMemStore32",
      "WafexFastMemStore64", "WafexFastMemStore128", "WafexFastMemProbeReadSpan", "WafexFastMemProbeWriteSpan",
    };
    auto MakeHoistableFastMemType = [](uint32_t Slot) -> CodeEmitter::FunctionType {
      using VT = CodeEmitter::ValType;
      if (Slot <= 3u) return {{VT::I64, VT::I64, VT::I64, VT::I64}, {VT::I64, VT::I32}};
      if (Slot == 4u) return {{VT::I64, VT::I64, VT::I64, VT::I64}, {VT::V128, VT::I32}};
      if (Slot <= 8u) return {{VT::I64, VT::I64, VT::I64, VT::I64, VT::I64}, {VT::I32}};
      if (Slot == 9u) return {{VT::I64, VT::V128, VT::I64, VT::I64, VT::I64}, {VT::I32}};
      return {{VT::I64, VT::I64, VT::I64, VT::I64}, {VT::I64}};
    };
    const uint32_t HoistBase = NextImport;
    for (uint32_t Slot = 0; Slot < 12u; ++Slot) {
      const uint32_t TypeIdx = Builder.GetOrAddType(MakeHoistableFastMemType(Slot));
      const auto Added = Builder.TryImportFunction("env", kHoistableFastMemNames[Slot], TypeIdx);
      if (!Added || *Added != NextImport) {
        Result.Error = "Failed to import batch hoisted FastMem helper";
        return Result;
      }
      ++NextImport;
    }
    Pass2Imports.HoistFastMemHelpers = true;
    Pass2Imports.InlineExternalTLB = InlineExternalTLB;
    Pass2Imports.HoistFastMemImportBase = HoistBase;
  }

  const uint32_t NumImports = NextImport;
  Result.ImportCount = NumImports;
  Result.FirstRegionFuncIndex = NumImports;

  std::vector<FEXCore::CPU::Wasm64IRCompileResult> FinalCompilations;
  std::vector<FEXCore::CPU::WasmDirectModuleTarget> DirectTargets;
  std::vector<FEXCore::CPU::WasmDirectModuleTarget> DirectReturnTargets;

  // Pass 2 (converges in <= 2 attempts if DirectModuleReturnTargets changes TailProbeHelper count).
  bool Converged = false;
  for (int Attempt = 0; Attempt < 2 && !Converged; ++Attempt) {
    DirectTargets.clear();
    DirectReturnTargets.clear();
    uint32_t NextIdx = NumImports;
    for (size_t i = 0; i < ActiveRegions.size(); ++i) {
      if (EnableDirectModuleCalls && ActiveRegions.size() > 1) {
        DirectTargets.push_back({ActiveRegions[i].EntryPC, NextIdx});
        if (ActiveRegions[i].IsReturnTarget) {
          DirectReturnTargets.push_back({ActiveRegions[i].EntryPC, NextIdx});
        }
      }
      NextIdx += 1u + static_cast<uint32_t>(ExpectedHelperCounts[i]);
    }
    if (NextIdx >= 128u) {
      Result.Error = "Batch module function index exceeds 1-byte ULEB128 limit (128)";
      return Result;
    }
    std::sort(DirectReturnTargets.begin(), DirectReturnTargets.end(),
              [](const auto& A, const auto& B) { return A.GuestRIP < B.GuestRIP; });

    FinalCompilations.clear();
    FinalCompilations.reserve(ActiveRegions.size());
    bool HelperCountsMatch = true;
    uint32_t CurIdx = NumImports;
    uint32_t CurGlobalIdx = 0;
    for (size_t i = 0; i < ActiveRegions.size(); ++i) {
      const auto& Region = ActiveRegions[i];
      if (BeforeRegion) BeforeRegion(Region.EntryPC);
      FEXCore::CPU::WasmSystemImports RegionImports = Pass2Imports;
      RegionImports.DirectFunctionBaseIndex = CurIdx;
      RegionImports.PrivateGlobalBase = CurGlobalIdx;
      std::vector<FEXCore::CPU::WasmDirectModuleTarget> FilteredReturnTargets;
      std::vector<FEXCore::CPU::WasmDirectModuleTarget> FilteredIndirectTargets;
      if (EnableDirectModuleCalls && ActiveRegions.size() > 1) {
        RegionImports.DirectModuleTargets = DirectTargets;
        RegionImports.DirectModuleReturnTargets = DirectReturnTargets;
        if (!Region.AllowedReturnTargets.empty()) {
          for (const auto& T : DirectReturnTargets) {
            if (std::find(Region.AllowedReturnTargets.begin(), Region.AllowedReturnTargets.end(), T.GuestRIP) !=
                Region.AllowedReturnTargets.end()) {
              FilteredReturnTargets.push_back(T);
            }
          }
          RegionImports.DirectModuleReturnTargets = FilteredReturnTargets;
        }
        if (!Region.AllowedIndirectTargets.empty()) {
          for (const auto& T : DirectTargets) {
            if (std::find(Region.AllowedIndirectTargets.begin(), Region.AllowedIndirectTargets.end(), T.GuestRIP) !=
                Region.AllowedIndirectTargets.end()) {
              FilteredIndirectTargets.push_back(T);
              if (FilteredIndirectTargets.size() >= 4) break;
            }
          }
          std::sort(FilteredIndirectTargets.begin(), FilteredIndirectTargets.end(),
                    [](const auto& A, const auto& B) { return A.GuestRIP < B.GuestRIP; });
          RegionImports.DirectModuleIndirectTargets = FilteredIndirectTargets;
        }
      }

      uint32_t Decoded = 0;
      uint32_t DecBytes = 0;
      IRPassTelemetry Tel {};
      FEXCore::CPU::Wasm64IRCompileResult Comp;
      if (!Impl_->CompileSingleRegionIR(
              Arch, Region, RegionImports,
              Decoded, &Tel, Comp, Result.Error,
              EnableMultiblock && Arch == FEXCore::GuestArch::X86_64, &DecBytes, Compat32) ||
          Comp.FunctionBody.empty()) {
        if (Result.Error.empty()) Result.Error = "Batch ExternalMM pass 2 failed";
        return Result;
      }
      if (Comp.InternalHelpers.size() != ExpectedHelperCounts[i]) {
        ExpectedHelperCounts[i] = Comp.InternalHelpers.size();
        HelperCountsMatch = false;
      }
      if (Comp.PrivateGlobalCount != ExpectedGlobalCounts[i]) {
        ExpectedGlobalCounts[i] = Comp.PrivateGlobalCount;
        HelperCountsMatch = false;
      }
      ActiveDecoded[i] = Decoded;
      ActiveDecodedBytes[i] = DecBytes;
      CurIdx += 1u + static_cast<uint32_t>(Comp.InternalHelpers.size());
      CurGlobalIdx += Comp.PrivateGlobalCount;
      FinalCompilations.push_back(std::move(Comp));
    }
    Converged = HelperCountsMatch;
  }

  if (!Converged) {
    Result.Error = "Batch ExternalMM helper counts did not converge";
    return Result;
  }

  // Emit all region functions, private MIC globals, and internal helpers in exact index order.
  uint32_t TotalBatchGlobals = 0;
  for (size_t i = 0; i < ActiveRegions.size(); ++i) {
    const auto& Comp = FinalCompilations[i];
    TotalBatchGlobals += Comp.PrivateGlobalCount;
    const uint32_t FuncIdx = Builder.AddFunction(BlockTypeIdx);
    char NameBuf[16];
    std::snprintf(NameBuf, sizeof(NameBuf), "b%zu", i);
    if (!Builder.ExportFunction(FuncIdx, CodeEmitter::WasmName {NameBuf})) {
      Result.Error = "Failed to export batch region function";
      return Result;
    }
    const CodeEmitter::WasmFunctionBody Body {Comp.FunctionBody.data(), Comp.FunctionBody.size()};
    if (!Builder.SetCodeBody(FuncIdx, Body)) {
      Result.Error = "Failed to set batch region function body";
      return Result;
    }
    if (!Comp.BranchHints.empty()) {
      (void)Builder.SetBranchHints(FuncIdx, Comp.BranchHints);
    }
    for (const auto& Helper : Comp.InternalHelpers) {
      const uint32_t HelperTypeIdx = Builder.GetOrAddType(Helper.Type);
      const uint32_t HelperIdx = Builder.AddFunction(HelperTypeIdx);
      const CodeEmitter::WasmFunctionBody HelperBody {Helper.Body.data(), Helper.Body.size()};
      if (!Builder.SetCodeBody(HelperIdx, HelperBody)) {
        Result.Error = "Failed to set batch internal helper body";
        return Result;
      }
      if (!Helper.BranchHints.empty()) {
        (void)Builder.SetBranchHints(HelperIdx, Helper.BranchHints);
      }
    }
  }

  // C3-w114: Match single-region cold sentinel (UINT64_C(0x100000000), low-32 == 0).
  std::vector<CodeEmitter::ModuleBuilder::GlobalDef> BatchGlobals(
      TotalBatchGlobals, {CodeEmitter::ValType::I64, UINT64_C(0x100000000)});
  const auto ModuleVec = BatchGlobals.empty()
      ? Builder.Finalize()
      : Builder.FinalizeWithGlobals(BatchGlobals);
  Result.WasmModuleBytes.assign(ModuleVec.begin(), ModuleVec.end());
  Result.RegionCount = static_cast<uint32_t>(ActiveRegions.size());
  Result.CompiledRegionIndices = std::move(ActiveIndices);
  Result.DecodedInstructions = std::move(ActiveDecoded);
  Result.DecodedBytes = std::move(ActiveDecodedBytes);
  Result.DirectTargetCount = static_cast<uint32_t>(DirectTargets.size());
  Result.DirectReturnTargetCount = static_cast<uint32_t>(DirectReturnTargets.size());
  Result.Success = true;
  return Result;
#endif
}

} // namespace Wafex::GuestIR
