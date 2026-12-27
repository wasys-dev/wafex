// SPDX-License-Identifier: MIT
// Isolated opt-in production CIR3 end-to-end test for WAFEX_EXPERIMENTAL_CIR_SIDECAR=1.
// Links directly against the REAL production files:
//   - Source/Interface/Core/Interpreter/ColdIR2BExport.cpp (WAFEX_ENABLE_COLD_IR3=1)
//   - Source/Interface/Core/Interpreter/ColdIR2BExecute.c
//   - Source/Interface/Core/Dispatcher/SnapshotDispatch.c (+ WafexCirSidecar.h)
// Requires External/FEX and a build-fex-ir CMake build (see scripts/test-optin-cir-prod.sh).

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/IR/IR.h>

#include <Common/HostFeatures.h>
#include <Interface/Context/Context.h>
#include <Interface/Core/Frontends/GuestFrontend.h>
#include <Interface/IR/IntrusiveIRList.h>

#include "Interface/Core/Interpreter/ColdIR2BExport.h"
#include "Interface/IR/WasmPasses.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <sys/mman.h>
#include <vector>

extern "C" {
#include "Interface/Core/Dispatcher/ExternalDispatchBridge.h"
#include "Interface/Core/Dispatcher/SnapshotDispatch.h"
#include "Interface/Core/Dispatcher/WafexCirSidecar.h"
#include "Interface/Core/Interpreter/ColdIR2BExecute.h"
#include "Interface/Core/Runtime/SnapshotFrame.h"
}

namespace FEX {
void ApplyWasmHostFeatures(FEXCore::HostFeatures& HostFeatures);
} // namespace FEX

namespace {

constexpr uint64_t kCodeBase = 0x20000000ULL;
constexpr uint64_t kEntryAdd = kCodeBase + 0x00u;        // mov rax, rbx; add rax, rcx; ret
constexpr uint64_t kEntryFaultStore = kCodeBase + 0x20u; // mov [rdi], rax; ret
constexpr uint64_t kEntryCond = kCodeBase + 0x40u;       // cmp rbx, rcx; jne +9
constexpr uint64_t kEntryCondTaken = kEntryCond + 5u + 9u;
constexpr uint64_t kEntryCondFall = kEntryCond + 5u;
constexpr uint64_t kEntryVec = kCodeBase + 0x60u;        // movdqu xmm0,[rsi]; pxor xmm0,xmm1; movdqu [rdi],xmm0; ret
constexpr uint64_t kEntryTls = kCodeBase + 0x80u;        // mov rax, fs:[0x28]; ret
constexpr uint64_t kEntryCmov = kCodeBase + 0xa0u;       // cmp rbx, rcx; cmovne rax, rdx; ret
constexpr uint64_t kEntrySbfeAdj = kCodeBase + 0xc0u;    // movsx rax,[rsi]; add rax,1; movsx rax,al; ret
constexpr uint64_t kEntryCqoClobber = kCodeBase + 0xe0u; // cqo; mov rax, rbx; idiv rcx; ret
constexpr uint64_t kEntryCqoClean = kCodeBase + 0x120u;  // cqo; idiv rcx; ret
constexpr uint64_t kEntryMovaps = kCodeBase + 0x140u;    // movaps (%rdi), %xmm0; ret
constexpr uint64_t kEntryUdiv64 = kCodeBase + 0x160u;    // div %rcx; ret
constexpr uint64_t kEntryIdiv64 = kCodeBase + 0x180u;    // idiv %rcx; ret
constexpr uint64_t kEntryDiv8 = kCodeBase + 0x1a0u;      // div %cl; ret
constexpr uint64_t kEntryIdiv8 = kCodeBase + 0x1c0u;     // idiv %cl; ret
constexpr uint64_t kRetTarget = kCodeBase + 0x100u;
constexpr uint64_t kStackBase = 0x30000000ULL;
constexpr uint64_t kStackTop = kStackBase + 0x1000ULL;
constexpr uint64_t kDataBase = 0x30001000ULL;
constexpr uint64_t kDataTop = kDataBase + 0x1000ULL;
constexpr uint64_t kVecSrcAddr = kDataBase + 0x00u;
constexpr uint64_t kVecDstAddr = kDataBase + 0x20u;
constexpr uint64_t kTlsBase = kDataBase + 0x100u;
constexpr uint64_t kTlsCanaryOff = 0x28u;
constexpr uint64_t kTlsCanaryVal = 0x55aa112233445566ULL;
constexpr uint64_t kUnmappedAddr = 0x40000000ULL;
constexpr uint64_t kCodePfn = 0x333ULL;

// Real x86-64 machine code sequences.
// Block A: mov rax, rbx; add rax, rcx; ret (7 bytes, 3 insns)
constexpr uint8_t kAddRetCode[] = {0x48u, 0x89u, 0xd8u, 0x48u, 0x01u, 0xc8u, 0xc3u};
// Block B: mov [rdi], rax; ret (4 bytes, 2 insns)
constexpr uint8_t kStoreRetCode[] = {0x48u, 0x89u, 0x07u, 0xc3u};
// Block C: cmp rbx, rcx; jne +9 (5 bytes, 2 insns)
constexpr uint8_t kCondCode[] = {0x48u, 0x39u, 0xcbu, 0x75u, 0x09u};
// Block D: movdqu xmm0, [rsi]; pxor xmm0, xmm1; movdqu [rdi], xmm0; ret (13 bytes, 4 insns)
constexpr uint8_t kVecCode[] = {
    0xf3u, 0x0fu, 0x6fu, 0x06u,
    0x66u, 0x0fu, 0xefu, 0xc1u,
    0xf3u, 0x0fu, 0x7fu, 0x07u,
    0xc3u,
};
// Block E: mov rax, fs:[0x28]; ret (10 bytes, 2 insns)
constexpr uint8_t kTlsCode[] = {
    0x64u, 0x48u, 0x8bu, 0x04u, 0x25u, 0x28u, 0x00u, 0x00u, 0x00u,
    0xc3u,
};
// Block F: cmp rbx, rcx; cmovne rax, rdx; ret (8 bytes, 3 insns)
constexpr uint8_t kCmovCode[] = {
    0x48u, 0x39u, 0xcbu,
    0x48u, 0x0fu, 0x45u, 0xc2u,
    0xc3u,
};
// Block G: movsx rax, byte ptr [rsi]; add rax, 1; movsx rax, al; ret (13 bytes, 4 insns)
constexpr uint8_t kSbfeAdjCode[] = {
    0x48u, 0x0fu, 0xbeu, 0x06u,
    0x48u, 0x83u, 0xc0u, 0x01u,
    0x48u, 0x0fu, 0xbeu, 0xc0u,
    0xc3u,
};
// Block H: cqo; mov rax, rbx; idiv rcx; ret (9 bytes, 4 insns)
constexpr uint8_t kCqoClobberCode[] = {
    0x48u, 0x99u,
    0x48u, 0x89u, 0xd8u,
    0x48u, 0xf7u, 0xf9u,
    0xc3u,
};
// Block I: cqo; idiv rcx; ret (6 bytes, 3 insns)
constexpr uint8_t kCqoCleanCode[] = {
    0x48u, 0x99u,
    0x48u, 0xf7u, 0xf9u,
    0xc3u,
};
// H3 W430: objdump-verified CheckAlign, live-upper UDiv/IDIV, and x86 byte-div reject cases.
constexpr uint8_t kMovapsCode[] = {0x0fu, 0x28u, 0x07u, 0xc3u};
constexpr uint8_t kUdiv64Code[] = {0x48u, 0xf7u, 0xf1u, 0xc3u};
constexpr uint8_t kIdiv64Code[] = {0x48u, 0xf7u, 0xf9u, 0xc3u};
constexpr uint8_t kDiv8Code[] = {0xf6u, 0xf1u, 0xc3u};
constexpr uint8_t kIdiv8Code[] = {0xf6u, 0xf9u, 0xc3u};

alignas(4096) uint8_t g_stack_page[4096];
alignas(4096) uint8_t g_data_page[4096];
uint8_t* g_code_page = nullptr;
struct WafexCirSidecar g_sc;
alignas(64) struct WafexSnapshotDispatchInstance g_inst;
uint64_t g_gpr[16];
uint64_t g_xmm[16][2];
uint64_t g_st[8][2];
volatile uint32_t g_irq = 0u;
uint64_t g_code_gen = 5ULL;
uint64_t g_link_epoch = 2ULL;
uint32_t g_active_len = 0u;
uint64_t g_active_pc = 0ULL;
std::vector<uint8_t> g_staged_blob;
uint64_t g_store_writes = 0u;
uint64_t g_installs = 0u;
uint64_t g_jit_calls = 0u;
bool g_enable_stage_on_compile = false;

class TestSignalDelegator final : public FEXCore::SignalDelegator {};

class TestSyscallHandler final : public FEXCore::HLE::SyscallHandler {
public:
  void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
      FEXCore::Core::InternalThreadState*, uint64_t Address) override {
    if (Address >= kCodeBase && Address - kCodeBase < 4096ULL) {
      return {kCodeBase, 4096ULL, false};
    }
    return {0, 0, false};
  }
  std::optional<FEXCore::ExecutableFileSectionInfo>
  LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t) override {
    return std::nullopt;
  }
};

struct FexIRSession {
  TestSignalDelegator SigDelegator;
  TestSyscallHandler SysHandler;
  std::unique_ptr<FEXCore::Context::Context> Ctx;
  FEXCore::Context::ContextImpl* CtxImpl {nullptr};
  FEXCore::Core::InternalThreadState* Thread {nullptr};
  bool Ready {false};

  FexIRSession() {
    FEXCore::Config::Initialize();
    FEXCore::Config::Load();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_SMCCHECKS, "0");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    FEXCore::HostFeatures HostFeatures = FEX::FetchHostFeatures();
    FEX::ApplyWasmHostFeatures(HostFeatures);
    HostFeatures.SupportsCodeByteValidation = false;
    Ctx = FEXCore::Context::Context::CreateNewContext(HostFeatures);
    Ctx->SetSignalDelegator(&SigDelegator);
    Ctx->SetSyscallHandler(&SysHandler);
    if (Ctx->InitCore()) {
      CtxImpl = static_cast<FEXCore::Context::ContextImpl*>(Ctx.get());
      Thread = Ctx->CreateThread();
      if (Thread && Thread->PassManager) {
        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thread->PassManager);
      }
      static FEXCore::Core::CPUState::gdt_segment GDT[32] {};
      if (Thread && Thread->CurrentFrame) {
        auto* Frame = Thread->CurrentFrame;
        Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = GDT;
        Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = GDT;
        Frame->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
        auto* CS = FEXCore::Core::CPUState::GetSegmentFromIndex(Frame->State, Frame->State.cs_idx);
        FEXCore::Core::CPUState::SetGDTBase(CS, 0);
        FEXCore::Core::CPUState::SetGDTLimit(CS, 0xfffffu);
        Frame->State.cs_cached = FEXCore::Core::CPUState::CalculateGDTBase(*CS);
        CS->L = 1;
        CS->D = 0;
        Ready = true;
      }
    }
  }

  ~FexIRSession() {
    if (Ctx && Thread) {
      Ctx->DestroyThread(Thread);
      Thread = nullptr;
    }
    Ctx.reset();
    FEXCore::Config::Shutdown();
  }

  Wafex::ColdIR::ColdIR2BExportResult ExportBlock(uint64_t EntryPC, uint32_t CodeLen, uint32_t MaxInsns) {
    assert(Ready);
    Thread->CurrentFrame->State.rip = EntryPC;
    Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, EntryPC, MaxInsns);
    auto Generated = CtxImpl->GenerateIR(Thread, EntryPC, false, MaxInsns);
    assert(Generated.IRView && Generated.IRView->PostRA());
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = EntryPC;
    In.GuestCodeBytes = CodeLen;
    In.ExpectedGuestInsns = static_cast<uint32_t>(Generated.TotalInstructions);
    In.CodePageWritable = false;
    In.HasTrapFlag = false;
    return Wafex::ColdIR::ExportPostRAToCIR2B(*Generated.IRView, In);
  }
};

int t_sync(void* ctx, uint64_t* oa, uint64_t* og, uint64_t* oe) {
  (void)ctx;
  *oa = 1ULL;
  *og = g_code_gen;
  *oe = g_link_epoch;
  return 1;
}

int t_auth(void* ctx, uint64_t pc, uint32_t glen, const uint8_t* eb,
           uint64_t ep0, uint64_t ep1, uint64_t* op0, uint64_t* op1) {
  (void)ctx;
  (void)ep1;
  if (!g_code_page || !eb || glen == 0u) return 0;
  if ((pc & ~0xfffULL) != kCodeBase) return 0;
  if (((pc + glen - 1u) & ~0xfffULL) != kCodeBase) return 0;
  if (ep0 != 0ULL && ep0 != kCodePfn) return 0;
  if (std::memcmp(g_code_page + (pc & 0xfffULL), eb, glen) != 0) return 0;
  *op0 = kCodePfn;
  *op1 = 0xffffffffffffffffULL;
  return 1;
}

int t_mem_read(void* ctx, uint64_t addr, uint8_t width, uint64_t* out_val) {
  (void)ctx;
  if (!out_val) return -1;
  if (width != 1u && width != 2u && width != 4u && width != 8u) return -1;
  uint64_t v = 0ULL;
  if (addr >= kStackBase && addr <= kStackTop - width) {
    std::memcpy(&v, g_stack_page + (addr - kStackBase), width);
    *out_val = v;
    return 0;
  }
  if (addr >= kDataBase && addr <= kDataTop - width) {
    std::memcpy(&v, g_data_page + (addr - kDataBase), width);
    *out_val = v;
    return 0;
  }
  return -1;
}

int t_mem_probe_write(void* ctx, uint64_t addr, uint8_t width) {
  (void)ctx;
  if (width != 1u && width != 2u && width != 4u && width != 8u) return -1;
  // Unmapped address kUnmappedAddr fails write probe -> #PF rollback!
  if (addr >= kStackBase && addr <= kStackTop - width) return 0;
  if (addr >= kDataBase && addr <= kDataTop - width) return 0;
  return -1;
}

int t_mem_write(void* ctx, uint64_t addr, uint8_t width, uint64_t val) {
  (void)ctx;
  if (t_mem_probe_write(nullptr, addr, width) != 0) return -1;
  if (addr >= kStackBase && addr <= kStackTop - width) {
    std::memcpy(g_stack_page + (addr - kStackBase), &val, width);
  } else {
    std::memcpy(g_data_page + (addr - kDataBase), &val, width);
  }
  ++g_store_writes;
  return 0;
}

struct WafexPage t_resolve(void* op, uint64_t va, enum WafexAccess acc, uint64_t rip, unsigned comp) {
  (void)op;
  (void)rip;
  (void)comp;
  struct WafexPage p {};
  if (acc == WafexExecute && (va & ~0xfffULL) == kCodeBase) {
    p.base = g_code_page;
    p.present = 1u;
    p.writable = 0u;
  } else if ((acc == WafexRead || acc == WafexWrite || acc == WafexReadWrite) &&
             (va & ~0xfffULL) == kStackBase) {
    p.base = g_stack_page;
    p.present = 1u;
    p.writable = 1u;
  } else if ((acc == WafexRead || acc == WafexWrite || acc == WafexReadWrite) &&
             (va & ~0xfffULL) == kDataBase) {
    p.base = g_data_page;
    p.present = 1u;
    p.writable = 1u;
  }
  return p;
}

int t_prepare(void* op, uint64_t pc, unsigned sl, uint32_t dc, uint32_t wh) {
  (void)op; (void)pc; (void)sl; (void)dc; (void)wh;
  return 1;
}

int t_lookup(void* op, uint64_t pc, unsigned lim, uint64_t* h, uint64_t* ts,
             WafexSnapshotBlock* fn, unsigned* cnt, unsigned* wr) {
  (void)op; (void)pc; (void)lim; (void)h; (void)ts; (void)fn; (void)cnt; (void)wr;
  return WafexPersistentBlockMiss;
}

int t_compile(void* op, uint64_t pc, const unsigned char* gb, unsigned gl,
              unsigned* out_dec, unsigned char* wb, unsigned cap, unsigned lim) {
  (void)op; (void)gb; (void)gl; (void)cap; (void)lim;
  if (g_enable_stage_on_compile && pc == g_active_pc &&
      !WafexCirSidecarShouldBypassCold(&g_sc, pc) && !g_staged_blob.empty()) {
    const int staged = WafexCirSidecarStageDraft(
        &g_sc, pc, g_active_len, g_staged_blob.data(),
        static_cast<uint32_t>(g_staged_blob.size()));
    assert(staged == 1);
    *out_dec = 0u;
    return WafexSnapshotCompileCirDraft;
  }
  static const uint8_t kWasm[8] = {0x00u, 0x61u, 0x73u, 0x6du, 0x01u, 0x00u, 0x00u, 0x00u};
  std::memcpy(wb, kWasm, sizeof(kWasm));
  *out_dec = 1u;
  return static_cast<int>(sizeof(kWasm));
}

uint64_t t_fake_jit_block(uint64_t frame) {
  auto* f = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(frame));
  ++g_jit_calls;
  wafex_cir_wr64(f + SnapshotRip, wafex_cir_rd64(f + SnapshotRip) + 1u);
  wafex_cir_wr32(f + SnapshotBudget, wafex_cir_rd32(f + SnapshotBudget) - 1u);
  return 0ULL;
}

int t_install(void* op, uint64_t pc, const unsigned char* b, unsigned len,
              unsigned lim, unsigned wr, uint64_t* h, uint64_t* ts,
              WafexSnapshotBlock* fn, unsigned* cnt, unsigned* pers) {
  (void)op; (void)pc; (void)b; (void)len; (void)lim; (void)wr;
  ++g_installs;
  *h = g_installs;
  *ts = g_installs;
  *cnt = 1u;
  *fn = t_fake_jit_block;
  *pers = 0u;
  return WafexPersistentBlockReady;
}

void t_release(void* op, uint64_t h, uint64_t ts) { (void)op; (void)h; (void)ts; }
int t_release_all(void* op) { (void)op; return 0; }
void t_flush(void* op) { (void)op; }
int t_sync_inv(void* op, uint64_t* oe, uint32_t* of) {
  (void)op;
  *oe = g_code_gen;
  *of = 0u;
  return 1;
}

} // namespace

int main() {
  static_assert(WAFEX_EXPERIMENTAL_CIR_SIDECAR == 1,
                "must compile with -DWAFEX_EXPERIMENTAL_CIR_SIDECAR=1");

  void* mapped = mmap(reinterpret_cast<void*>(kCodeBase), 4096u,
                      PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  if (mapped == MAP_FAILED) {
    std::fprintf(stderr, "FAIL: mmap(0x20000000) failed\n");
    return 2;
  }
  g_code_page = static_cast<uint8_t*>(mapped);
  std::memcpy(g_code_page + (kEntryAdd - kCodeBase), kAddRetCode, sizeof(kAddRetCode));
  std::memcpy(g_code_page + (kEntryFaultStore - kCodeBase), kStoreRetCode, sizeof(kStoreRetCode));
  std::memcpy(g_code_page + (kEntryCond - kCodeBase), kCondCode, sizeof(kCondCode));
  std::memcpy(g_code_page + (kEntryVec - kCodeBase), kVecCode, sizeof(kVecCode));
  std::memcpy(g_code_page + (kEntryTls - kCodeBase), kTlsCode, sizeof(kTlsCode));
  std::memcpy(g_code_page + (kEntryCmov - kCodeBase), kCmovCode, sizeof(kCmovCode));
  std::memcpy(g_code_page + (kEntrySbfeAdj - kCodeBase), kSbfeAdjCode, sizeof(kSbfeAdjCode));
  std::memcpy(g_code_page + (kEntryCqoClobber - kCodeBase), kCqoClobberCode, sizeof(kCqoClobberCode));
  std::memcpy(g_code_page + (kEntryCqoClean - kCodeBase), kCqoCleanCode, sizeof(kCqoCleanCode));
  std::memcpy(g_code_page + (kEntryMovaps - kCodeBase), kMovapsCode, sizeof(kMovapsCode));
  std::memcpy(g_code_page + (kEntryUdiv64 - kCodeBase), kUdiv64Code, sizeof(kUdiv64Code));
  std::memcpy(g_code_page + (kEntryIdiv64 - kCodeBase), kIdiv64Code, sizeof(kIdiv64Code));
  std::memcpy(g_code_page + (kEntryDiv8 - kCodeBase), kDiv8Code, sizeof(kDiv8Code));
  std::memcpy(g_code_page + (kEntryIdiv8 - kCodeBase), kIdiv8Code, sizeof(kIdiv8Code));

  // 1. Export real x86-64 blocks via FEXCore GenerateIR -> production ColdIR2BExport.cpp.
  FexIRSession Session;
  const auto AddExport = Session.ExportBlock(kEntryAdd, sizeof(kAddRetCode), 8u);
  if (!AddExport.Success) {
    std::fprintf(stderr, "FAIL: ExportPostRAToCIR2B(add+ret) rejected: %s (%s)\n",
                 AddExport.RejectReason.c_str(), AddExport.RejectOpName.c_str());
    return 1;
  }
  assert(AddExport.Cir3Bytes.size() >= WAFEX_CIR_SIDECAR_MIN_BLOB);
  assert(std::memcmp(AddExport.Cir3Bytes.data(), "CIR3", 4u) == 0);

  const auto StoreExport = Session.ExportBlock(kEntryFaultStore, sizeof(kStoreRetCode), 8u);
  if (!StoreExport.Success) {
    std::fprintf(stderr, "FAIL: ExportPostRAToCIR2B(store+ret) rejected: %s (%s)\n",
                 StoreExport.RejectReason.c_str(), StoreExport.RejectOpName.c_str());
    return 1;
  }

  // 2. Wire real SnapshotDispatch -> WafexCirSidecar -> REAL WafexColdIR2BExecute (exec_fn == nullptr!).
  struct WafexCirPageAuthOps auth {};
  auth.sync_and_get_epoch = t_sync;
  auth.authorize_exec_block = t_auth;
  auth.mem_ops.read = t_mem_read;
  auth.mem_ops.probe_write = t_mem_probe_write;
  auth.mem_ops.write = t_mem_write;
  auth.exec_fn = nullptr; // Calls production WafexColdIR2BExecute directly.
  WafexCirSidecarInit(&g_sc, &auth, /*enabled=*/1u, /*promote_threshold=*/1u);

  struct WafexPersistentDispatchHooks hooks {};
  hooks.version = WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION;
  hooks.struct_size = sizeof(hooks);
  hooks.prepare_block = t_prepare;
  hooks.compile_snapshot = t_compile;
  hooks.lookup_block = t_lookup;
  hooks.install_block = t_install;
  hooks.release_block = t_release;
  hooks.release_all = t_release_all;
  hooks.sync_invalidation = t_sync_inv;
  hooks.on_data_cache_flush = t_flush;
  struct WafexSnapshotDispatchHooks shooks {};
  shooks.hooks_size = WAFEX_SNAPSHOT_DISPATCH_CIR_SIDECAR_SIZE;
  shooks.cir_sidecar = &g_sc;

  // Prepare stack frame: [rsp] = kRetTarget.
  std::memset(g_stack_page, 0, sizeof(g_stack_page));
  const uint64_t rsp0 = kStackTop - 8u;
  std::memcpy(g_stack_page + (rsp0 - kStackBase), &kRetTarget, sizeof(kRetTarget));
  std::memset(g_gpr, 0, sizeof(g_gpr));
  g_gpr[3] = 19ULL; // rbx
  g_gpr[1] = 23ULL; // rcx
  g_gpr[4] = rsp0;  // rsp

  g_active_pc = kEntryAdd;
  g_active_len = static_cast<uint32_t>(sizeof(kAddRetCode));
  g_staged_blob = AddExport.Cir3Bytes;
  g_enable_stage_on_compile = true;

  struct WafexRun run {};
  run.gpr = g_gpr;
  run.xmm = g_xmm;
  run.x87.st = g_st;
  run.pc = kEntryAdd;
  run.budget = AddExport.GuestInsns;
  run.retired = 100u;
  run.irq = &g_irq;
  run.resolve = t_resolve;

  const enum WafexStop st1 = WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks);
  assert(st1 == WafexSlice);
  assert(g_gpr[0] == 42ULL); // rax == 19 + 23
  assert(g_gpr[4] == kStackTop);
  assert(run.pc == kRetTarget);
  assert(run.budget == 0u);
  assert(run.retired == 100u + AddExport.GuestInsns);
  assert(g_sc.stats.blocks_executed == 1u);
  assert(g_sc.stats.draft_published == 1u);
  assert(g_jit_calls == 0u);
  assert(g_sc.trace_count == 2u);
  assert(g_sc.trace[0].kind == WAFEX_CIR_TRACE_DRAFT_REDISPATCH);
  assert(g_sc.trace[1].kind == WAFEX_CIR_TRACE_CIR_EXEC);

  // 3. Promotion / fallback-to-JIT exit (threshold == 1 reached).
  assert(WafexCirSidecarShouldBypassCold(&g_sc, kEntryAdd) == 1);
  run.pc = kEntryAdd;
  run.budget = 1u;
  run.retired = 200u;
  const enum WafexStop st2 = WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks);
  assert(st2 == WafexSlice);
  assert(g_installs == 1u && g_jit_calls == 1u);
  assert(g_sc.stats.promoted_entries == 1u);
  assert(g_sc.trace_count == 3u);
  assert(g_sc.trace[2].kind == WAFEX_CIR_TRACE_PROMOTE_HANDOFF);

  // 4a. Real invalidation exit: bump code_gen so cached record becomes stale.
  ++g_code_gen;
  g_enable_stage_on_compile = false;
  assert(WafexCirSidecarShouldBypassCold(&g_sc, kEntryAdd) == 0);
  const uint64_t prev_jit_calls = g_jit_calls;
  run.pc = kEntryAdd;
  run.budget = 1u;
  run.retired = 300u;
  const enum WafexStop st3 = WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks);
  assert(st3 == WafexSlice);
  assert(g_jit_calls == prev_jit_calls + 1u);

  // 4b. Real #PF fault exit with zero partial writes via production WafexColdIR2BExecute.
  g_active_pc = kEntryFaultStore;
  g_active_len = static_cast<uint32_t>(sizeof(kStoreRetCode));
  g_staged_blob = StoreExport.Cir3Bytes;
  g_enable_stage_on_compile = true;
  g_store_writes = 0u;
  g_gpr[0] = 0xdeadbeefcafebabeULL; // rax
  g_gpr[7] = kUnmappedAddr;         // rdi (unmapped -> probe_write fails!)
  g_gpr[4] = rsp0;
  std::memcpy(g_stack_page + (rsp0 - kStackBase), &kRetTarget, sizeof(kRetTarget));
  run.pc = kEntryFaultStore;
  run.budget = StoreExport.GuestInsns;
  run.retired = 400u;
  const uint64_t jit_before_fault = g_jit_calls;
  const enum WafexStop st4 = WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks);
  assert(st4 == WafexSlice);
  assert(g_store_writes == 0u);
  assert(g_jit_calls == jit_before_fault + 1u); // fell back to JIT on #PF!
  assert(g_gpr[0] == 0xdeadbeefcafebabeULL);
  assert(g_gpr[7] == kUnmappedAddr);
  assert(g_gpr[4] == rsp0);
  assert(g_sc.stats.fallback_jit >= 1u);

  // 5. Conditional branch (cmp rbx, rcx; jne +9): taken AND fallthrough via real CIR3.
  const auto CondExport = Session.ExportBlock(kEntryCond, sizeof(kCondCode), 8u);
  if (!CondExport.Success) {
    std::fprintf(stderr, "FAIL: ExportPostRAToCIR2B(cmp+jne) rejected: %s (%s)\n",
                 CondExport.RejectReason.c_str(), CondExport.RejectOpName.c_str());
    return 1;
  }
  g_sc.promote_threshold = 4u;
  g_active_pc = kEntryCond;
  g_active_len = static_cast<uint32_t>(sizeof(kCondCode));
  g_staged_blob = CondExport.Cir3Bytes;
  g_enable_stage_on_compile = true;
  const uint64_t jit_before_cond = g_jit_calls;
  g_gpr[3] = 10ULL; // rbx
  g_gpr[1] = 20ULL; // rcx -> != -> taken
  run.pc = kEntryCond;
  run.budget = CondExport.GuestInsns;
  run.retired = 500u;
  assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
  assert(run.pc == kEntryCondTaken && run.budget == 0u);
  assert(g_jit_calls == jit_before_cond);

  g_gpr[3] = 20ULL; // rbx == rcx -> fallthrough
  g_gpr[1] = 20ULL;
  run.pc = kEntryCond;
  run.budget = CondExport.GuestInsns;
  run.retired = 600u;
  assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
  assert(run.pc == kEntryCondFall && run.budget == 0u);
  assert(g_jit_calls == jit_before_cond);

  // 6. Vector load + XOR + store (movdqu xmm0,[rsi]; pxor xmm0,xmm1; movdqu [rdi],xmm0; ret).
  const auto VecExport = Session.ExportBlock(kEntryVec, sizeof(kVecCode), 8u);
  if (!VecExport.Success) {
    std::fprintf(stderr, "FAIL: ExportPostRAToCIR2B(vec xor) rejected: %s (%s)\n",
                 VecExport.RejectReason.c_str(), VecExport.RejectOpName.c_str());
    return 1;
  }
  std::memset(g_data_page, 0, sizeof(g_data_page));
  const uint64_t src_lo = 0x0123456789abcdefULL;
  const uint64_t src_hi = 0xfedcba9876543210ULL;
  const uint64_t xor_lo = 0x0f0f0f0f0f0f0f0fULL;
  const uint64_t xor_hi = 0xf0f0f0f0f0f0f0f0ULL;
  std::memcpy(g_data_page + (kVecSrcAddr - kDataBase), &src_lo, 8u);
  std::memcpy(g_data_page + (kVecSrcAddr - kDataBase) + 8u, &src_hi, 8u);
  g_xmm[1][0] = xor_lo;
  g_xmm[1][1] = xor_hi;
  g_gpr[6] = kVecSrcAddr; // rsi
  g_gpr[7] = kVecDstAddr; // rdi
  g_gpr[4] = rsp0;
  std::memcpy(g_stack_page + (rsp0 - kStackBase), &kRetTarget, sizeof(kRetTarget));
  g_active_pc = kEntryVec;
  g_active_len = static_cast<uint32_t>(sizeof(kVecCode));
  g_staged_blob = VecExport.Cir3Bytes;
  const uint64_t jit_before_vec = g_jit_calls;
  run.pc = kEntryVec;
  run.budget = VecExport.GuestInsns;
  run.retired = 700u;
  assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
  assert(run.pc == kRetTarget && g_gpr[4] == kStackTop && run.budget == 0u);
  assert(g_jit_calls == jit_before_vec);
  uint64_t dst_lo = 0ULL, dst_hi = 0ULL;
  std::memcpy(&dst_lo, g_data_page + (kVecDstAddr - kDataBase), 8u);
  std::memcpy(&dst_hi, g_data_page + (kVecDstAddr - kDataBase) + 8u, 8u);
  assert(dst_lo == (src_lo ^ xor_lo) && dst_hi == (src_hi ^ xor_hi));

  // 7. TLS canary load (mov rax, fs:[0x28]; ret).
  const auto TlsExport = Session.ExportBlock(kEntryTls, sizeof(kTlsCode), 8u);
  if (!TlsExport.Success) {
    std::fprintf(stderr, "FAIL: ExportPostRAToCIR2B(fs:[0x28]) rejected: %s (%s)\n",
                 TlsExport.RejectReason.c_str(), TlsExport.RejectOpName.c_str());
    return 1;
  }
  std::memcpy(g_data_page + (kTlsBase - kDataBase) + kTlsCanaryOff, &kTlsCanaryVal, 8u);
  run.fs_base = kTlsBase;
  g_gpr[0] = 0ULL;
  g_gpr[4] = rsp0;
  std::memcpy(g_stack_page + (rsp0 - kStackBase), &kRetTarget, sizeof(kRetTarget));
  g_active_pc = kEntryTls;
  g_active_len = static_cast<uint32_t>(sizeof(kTlsCode));
  g_staged_blob = TlsExport.Cir3Bytes;
  const uint64_t jit_before_tls = g_jit_calls;
  run.pc = kEntryTls;
  run.budget = TlsExport.GuestInsns;
  run.retired = 800u;
  assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
  assert(run.pc == kRetTarget && g_gpr[4] == kStackTop && run.budget == 0u);
  assert(g_gpr[0] == kTlsCanaryVal);
  assert(g_jit_calls == jit_before_tls);

  // 8a. CMOVcc (cmp rbx, rcx; cmovne rax, rdx; ret): taken AND not-taken via real CIR3.
  const auto CmovExport = Session.ExportBlock(kEntryCmov, sizeof(kCmovCode), 8u);
  if (!CmovExport.Success) {
    std::fprintf(stderr, "FAIL: ExportPostRAToCIR2B(cmovne+ret) rejected: %s (%s)\n",
                 CmovExport.RejectReason.c_str(), CmovExport.RejectOpName.c_str());
    return 1;
  }
  g_active_pc = kEntryCmov;
  g_active_len = static_cast<uint32_t>(sizeof(kCmovCode));
  g_staged_blob = CmovExport.Cir3Bytes;
  const uint64_t jit_before_cmov = g_jit_calls;
  g_gpr[0] = 111ULL; g_gpr[2] = 999ULL; g_gpr[3] = 10ULL; g_gpr[1] = 20ULL; g_gpr[4] = rsp0;
  std::memcpy(g_stack_page + (rsp0 - kStackBase), &kRetTarget, sizeof(kRetTarget));
  run.pc = kEntryCmov; run.budget = CmovExport.GuestInsns; run.retired = 900u;
  assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
  assert(g_gpr[0] == 999ULL && run.pc == kRetTarget && g_gpr[4] == kStackTop);
  assert(g_jit_calls == jit_before_cmov);

  g_gpr[0] = 111ULL; g_gpr[2] = 999ULL; g_gpr[3] = 20ULL; g_gpr[1] = 20ULL; g_gpr[4] = rsp0;
  std::memcpy(g_stack_page + (rsp0 - kStackBase), &kRetTarget, sizeof(kRetTarget));
  run.pc = kEntryCmov; run.budget = CmovExport.GuestInsns; run.retired = 1000u;
  assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
  assert(g_gpr[0] == 111ULL && run.pc == kRetTarget && g_gpr[4] == kStackTop);
  assert(g_jit_calls == jit_before_cmov);

  // 8b. Regression for ColdIR2BExport stale LastLoadRecIdx across intervening ALU op:
  //     movsx rax, byte ptr [rsi] (0x7f -> +127); add rax, 1 (128 = 0x80);
  //     movsx rax, al (must yield -128 = 0xffffffffffffff80ULL).
  const auto SbfeExport = Session.ExportBlock(kEntrySbfeAdj, sizeof(kSbfeAdjCode), 8u);
  if (!SbfeExport.Success) {
    std::fprintf(stderr, "FAIL: ExportPostRAToCIR2B(movsx+add+movsx) rejected: %s (%s)\n",
                 SbfeExport.RejectReason.c_str(), SbfeExport.RejectOpName.c_str());
    return 1;
  }
  g_data_page[0] = 0x7fu;
  g_gpr[6] = kDataBase; g_gpr[0] = 0ULL; g_gpr[4] = rsp0;
  std::memcpy(g_stack_page + (rsp0 - kStackBase), &kRetTarget, sizeof(kRetTarget));
  g_active_pc = kEntrySbfeAdj;
  g_active_len = static_cast<uint32_t>(sizeof(kSbfeAdjCode));
  g_staged_blob = SbfeExport.Cir3Bytes;
  const uint64_t jit_before_sbfe = g_jit_calls;
  run.pc = kEntrySbfeAdj; run.budget = SbfeExport.GuestInsns; run.retired = 1100u;
  assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
  assert(g_gpr[0] == 0xffffffffffffff80ULL && run.pc == kRetTarget && g_gpr[4] == kStackTop);
  assert(g_jit_calls == jit_before_sbfe);

  // 9a. H3 W428/W430: cqo; mov rax, rbx; idiv rcx; ret now lowers via HAS_UPPER=0x80
  //     using pre-mov old RAX sign (never stale SlotHasSignExt!).
  const auto CqoClobberExport = Session.ExportBlock(kEntryCqoClobber, sizeof(kCqoClobberCode), 8u);
  if (!CqoClobberExport.Success) {
    std::fprintf(stderr, "FAIL: ExportPostRAToCIR2B(cqo; mov rax,rbx; idiv rcx) rejected: %s (%s)\n",
                 CqoClobberExport.RejectReason.c_str(), CqoClobberExport.RejectOpName.c_str());
    return 1;
  }
  g_active_pc = kEntryCqoClobber;
  g_active_len = static_cast<uint32_t>(sizeof(kCqoClobberCode));
  g_staged_blob = CqoClobberExport.Cir3Bytes;
  const uint64_t jit_before_cqoc = g_jit_calls;
  g_gpr[0] = ~0ULL; g_gpr[3] = 10ULL; g_gpr[1] = 3ULL; g_gpr[2] = 0ULL; g_gpr[4] = rsp0;
  std::memcpy(g_stack_page + (rsp0 - kStackBase), &kRetTarget, sizeof(kRetTarget));
  run.pc = kEntryCqoClobber; run.budget = CqoClobberExport.GuestInsns; run.retired = 1150u;
  assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
  assert(g_gpr[0] == 0xaaaaaaaaaaaaaaaeULL && g_gpr[2] == 0ULL && run.pc == kRetTarget && g_gpr[4] == kStackTop);
  assert(g_jit_calls == jit_before_cqoc);
  g_gpr[0] = ~0ULL; g_gpr[3] = 0x8000000000000000ULL; g_gpr[1] = ~0ULL; g_gpr[2] = 0x555ULL; g_gpr[4] = rsp0;
  std::memcpy(g_stack_page + (rsp0 - kStackBase), &kRetTarget, sizeof(kRetTarget));
  run.pc = kEntryCqoClobber; run.budget = CqoClobberExport.GuestInsns; run.retired = 1160u;
  assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
  assert(g_jit_calls == jit_before_cqoc + 1u && g_gpr[0] == ~0ULL && g_gpr[2] == 0x555ULL);

  // 9b. Clean cqo; idiv rcx; ret (-10 / 3 == -3 rem -1) MUST still export and execute.
  const auto CqoCleanExport = Session.ExportBlock(kEntryCqoClean, sizeof(kCqoCleanCode), 8u);
  if (!CqoCleanExport.Success) {
    std::fprintf(stderr, "FAIL: ExportPostRAToCIR2B(cqo; idiv rcx) rejected: %s (%s)\n",
                 CqoCleanExport.RejectReason.c_str(), CqoCleanExport.RejectOpName.c_str());
    return 1;
  }
  g_gpr[0] = static_cast<uint64_t>(-10LL); // rax
  g_gpr[1] = 3ULL;                         // rcx
  g_gpr[2] = 0ULL;                         // rdx
  g_gpr[4] = rsp0;
  std::memcpy(g_stack_page + (rsp0 - kStackBase), &kRetTarget, sizeof(kRetTarget));
  g_active_pc = kEntryCqoClean;
  g_active_len = static_cast<uint32_t>(sizeof(kCqoCleanCode));
  g_staged_blob = CqoCleanExport.Cir3Bytes;
  const uint64_t jit_before_cqo = g_jit_calls;
  run.pc = kEntryCqoClean; run.budget = CqoCleanExport.GuestInsns; run.retired = 1200u;
  assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
  assert(g_gpr[0] == static_cast<uint64_t>(-3LL) && g_gpr[2] == static_cast<uint64_t>(-1LL));
  assert(run.pc == kRetTarget && g_gpr[4] == kStackTop);
  assert(g_jit_calls == jit_before_cqo);

  // 10. H3 W427/W430: CheckAlign (movaps (%rdi),%xmm0; ret) aligned exec + misaligned rollback.
  const auto MovapsExport = Session.ExportBlock(kEntryMovaps, sizeof(kMovapsCode), 8u);
  if (!MovapsExport.Success) {
    std::fprintf(stderr, "FAIL: ExportPostRAToCIR2B(movaps) rejected: %s (%s)\n",
                 MovapsExport.RejectReason.c_str(), MovapsExport.RejectOpName.c_str());
    return 1;
  }
  const uint64_t ma_lo = 0x1122334455667788ULL, ma_hi = 0x99aabbccddeeff00ULL;
  std::memcpy(g_data_page + 0x40u, &ma_lo, 8u);
  std::memcpy(g_data_page + 0x48u, &ma_hi, 8u);
  g_active_pc = kEntryMovaps; g_active_len = static_cast<uint32_t>(sizeof(kMovapsCode));
  g_staged_blob = MovapsExport.Cir3Bytes;
  const uint64_t jit_before_ma = g_jit_calls;
  g_xmm[0][0] = 0ULL; g_xmm[0][1] = 0ULL; g_gpr[7] = kDataBase + 0x40u; g_gpr[4] = rsp0;
  std::memcpy(g_stack_page + (rsp0 - kStackBase), &kRetTarget, sizeof(kRetTarget));
  run.pc = kEntryMovaps; run.budget = MovapsExport.GuestInsns; run.retired = 1300u;
  assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
  assert(g_xmm[0][0] == ma_lo && g_xmm[0][1] == ma_hi && run.pc == kRetTarget && g_jit_calls == jit_before_ma);
  g_xmm[0][0] = 0xdeadULL; g_xmm[0][1] = 0xbeefULL; g_gpr[7] = kDataBase + 0x48u; g_gpr[4] = rsp0;
  std::memcpy(g_stack_page + (rsp0 - kStackBase), &kRetTarget, sizeof(kRetTarget));
  run.pc = kEntryMovaps; run.budget = MovapsExport.GuestInsns; run.retired = 1310u;
  assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
  assert(g_jit_calls == jit_before_ma + 1u && g_xmm[0][0] == 0xdeadULL && g_xmm[0][1] == 0xbeefULL);

  // 11. H3 W427/W430: live-upper unsigned UDiv (div %rcx; ret).
  const auto Udiv64Export = Session.ExportBlock(kEntryUdiv64, sizeof(kUdiv64Code), 8u);
  if (!Udiv64Export.Success) {
    std::fprintf(stderr, "FAIL: ExportPostRAToCIR2B(div rcx) rejected: %s (%s)\n",
                 Udiv64Export.RejectReason.c_str(), Udiv64Export.RejectOpName.c_str());
    return 1;
  }
  g_active_pc = kEntryUdiv64; g_active_len = static_cast<uint32_t>(sizeof(kUdiv64Code));
  g_staged_blob = Udiv64Export.Cir3Bytes;
  const uint64_t jit_before_udiv = g_jit_calls;
  g_gpr[2] = 1ULL; g_gpr[0] = 0ULL; g_gpr[1] = 3ULL; g_gpr[4] = rsp0;
  std::memcpy(g_stack_page + (rsp0 - kStackBase), &kRetTarget, sizeof(kRetTarget));
  run.pc = kEntryUdiv64; run.budget = Udiv64Export.GuestInsns; run.retired = 1400u;
  assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
  assert(g_gpr[0] == 0x5555555555555555ULL && g_gpr[2] == 1ULL && run.pc == kRetTarget && g_jit_calls == jit_before_udiv);
  g_gpr[2] = 3ULL; g_gpr[0] = 5ULL; g_gpr[1] = 3ULL; g_gpr[4] = rsp0;
  std::memcpy(g_stack_page + (rsp0 - kStackBase), &kRetTarget, sizeof(kRetTarget));
  run.pc = kEntryUdiv64; run.budget = Udiv64Export.GuestInsns; run.retired = 1410u;
  assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
  assert(g_jit_calls == jit_before_udiv + 1u && g_gpr[2] == 3ULL && g_gpr[0] == 5ULL);

  // 12. H3 W428/W430: live-upper signed IDIV (idiv %rcx; ret).
  const auto Idiv64Export = Session.ExportBlock(kEntryIdiv64, sizeof(kIdiv64Code), 8u);
  if (!Idiv64Export.Success) {
    std::fprintf(stderr, "FAIL: ExportPostRAToCIR2B(idiv rcx) rejected: %s (%s)\n",
                 Idiv64Export.RejectReason.c_str(), Idiv64Export.RejectOpName.c_str());
    return 1;
  }
  g_active_pc = kEntryIdiv64; g_active_len = static_cast<uint32_t>(sizeof(kIdiv64Code));
  g_staged_blob = Idiv64Export.Cir3Bytes;
  const uint64_t jit_before_idiv = g_jit_calls;
  g_gpr[2] = ~0ULL; g_gpr[0] = 7ULL; g_gpr[1] = 3ULL; g_gpr[4] = rsp0;
  std::memcpy(g_stack_page + (rsp0 - kStackBase), &kRetTarget, sizeof(kRetTarget));
  run.pc = kEntryIdiv64; run.budget = Idiv64Export.GuestInsns; run.retired = 1500u;
  assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
  assert(g_gpr[0] == 0xaaaaaaaaaaaaaaadULL && g_gpr[2] == 0ULL && run.pc == kRetTarget && g_jit_calls == jit_before_idiv);
  g_gpr[2] = ~0ULL; g_gpr[0] = 0x8000000000000000ULL; g_gpr[1] = ~0ULL; g_gpr[4] = rsp0;
  std::memcpy(g_stack_page + (rsp0 - kStackBase), &kRetTarget, sizeof(kRetTarget));
  run.pc = kEntryIdiv64; run.budget = Idiv64Export.GuestInsns; run.retired = 1510u;
  assert(WafexDispatchPersistentInstance(&g_inst, &run, &hooks, &shooks) == WafexSlice);
  assert(g_jit_calls == jit_before_idiv + 1u && g_gpr[0] == 0x8000000000000000ULL && g_gpr[2] == ~0ULL);

  // 13. H3 W430: x86 DIV/IDIV r/m8 MUST fail closed ("unsupported_x86_byte_div") so 8-bit #DE is never omitted.
  const auto Div8Export = Session.ExportBlock(kEntryDiv8, sizeof(kDiv8Code), 8u);
  assert(!Div8Export.Success && Div8Export.RejectReason == "unsupported_x86_byte_div");
  const auto Idiv8Export = Session.ExportBlock(kEntryIdiv8, sizeof(kIdiv8Code), 8u);
  assert(!Idiv8Export.Success && Idiv8Export.RejectReason == "unsupported_x86_byte_div");

  munmap(mapped, 4096u);
  std::printf("PASS [H3_W373_OPTIN_PROD_CIR_E2E] add_bytes=%zu store_bytes=%zu cir_exec=%llu promoted=%llu fallback_jit=%llu store_writes=%llu\n",
              AddExport.Cir3Bytes.size(),
              StoreExport.Cir3Bytes.size(),
              static_cast<unsigned long long>(g_sc.stats.blocks_executed),
              static_cast<unsigned long long>(g_sc.stats.promoted_entries),
              static_cast<unsigned long long>(g_sc.stats.fallback_jit),
              static_cast<unsigned long long>(g_store_writes));
  return 0;
}
