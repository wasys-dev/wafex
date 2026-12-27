// SPDX-License-Identifier: MIT
#include <FEXCore/Core/GuestState.h>
#include "Interface/Core/Frontends/GuestFrontend.h"
#include "Interface/Core/GuestIRCompiler.h"
#include "Linux/Utils/ELFContainer.h"
#include "LinuxSyscalls/Guest/GuestSyscallTable.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/GuestArch.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/IR/IR.h>
#include <FEXCore/Utils/LogManager.h>
#include <Common/HostFeatures.h>
#include <Interface/Context/Context.h>
#include <Interface/IR/IntrusiveIRList.h>
#include <Interface/IR/RegisterAllocationData.h>
#include "Interface/Core/Interpreter/ColdIR2BExport.h"
#include "Interface/IR/WasmPasses.h"

extern "C" {
#include "Interface/Core/Interpreter/ColdIR2BExecute.h"
#include "Interface/Core/Dispatcher/WafexCirSidecar.h"
#include "Interface/Core/Runtime/SnapshotFrame.h"
}

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <sys/mman.h>
#include <vector>

namespace FEX {
void ApplyWasmHostFeatures(FEXCore::HostFeatures& HostFeatures);
} // namespace FEX

#define CHECK(cond)                                                               \
  do {                                                                            \
    if (!(cond)) {                                                                \
      std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      std::exit(1);                                                               \
    }                                                                             \
  } while (0)

using namespace Wafex::GuestIR;

namespace {

void WriteFile(const std::string& Path, const std::vector<uint8_t>& Bytes) {
  std::ofstream Out(Path, std::ios::binary);
  Out.write(reinterpret_cast<const char*>(Bytes.data()), static_cast<std::streamsize>(Bytes.size()));
  CHECK(Out.good());
}

void AppendU32(std::vector<uint8_t>& Buf, uint32_t V) {
  Buf.push_back(static_cast<uint8_t>(V & 0xFFu));
  Buf.push_back(static_cast<uint8_t>((V >> 8) & 0xFFu));
  Buf.push_back(static_cast<uint8_t>((V >> 16) & 0xFFu));
  Buf.push_back(static_cast<uint8_t>((V >> 24) & 0xFFu));
}

void AppendU16(std::vector<uint8_t>& Buf, uint16_t V) {
  Buf.push_back(static_cast<uint8_t>(V & 0xFFu));
  Buf.push_back(static_cast<uint8_t>((V >> 8) & 0xFFu));
}

#if defined(WAFEX_ENABLE_COLD_IR3) && defined(WAFEX_EXPERIMENTAL_CIR_SIDECAR)
struct AlignSyntheticIR {
  std::vector<uint8_t> Data;
  std::vector<uint8_t> List;
  static size_t Align8(size_t V) { return (V + 7u) & ~size_t{7u}; }
  template<typename T>
  FEXCore::IR::OrderedNodeWrapper AppendOp(FEXCore::IR::IROps Op, FEXCore::IR::OpSize Size, T** OutOp) {
    const size_t Offset = Data.size();
    Data.resize(Offset + Align8(sizeof(T)), 0u);
    auto* H = reinterpret_cast<FEXCore::IR::IROp_Header*>(Data.data() + Offset);
    H->Op = Op;
    H->Size = Size;
    H->ElementSize = Size;
    const size_t NodeOff = List.size();
    List.resize(NodeOff + sizeof(FEXCore::IR::OrderedNode), 0u);
    auto* N = reinterpret_cast<FEXCore::IR::OrderedNode*>(List.data() + NodeOff);
    N->Header.Value.SetOffset(0u, static_cast<uint32_t>(Offset));
    *OutOp = reinterpret_cast<T*>(Data.data() + Offset);
    FEXCore::IR::OrderedNodeWrapper W;
    W.SetOffset(0u, static_cast<uint32_t>(NodeOff));
    return W;
  }
  void LinkNext(FEXCore::IR::OrderedNodeWrapper Prev, FEXCore::IR::OrderedNodeWrapper Next) {
    reinterpret_cast<FEXCore::IR::OrderedNode*>(List.data() + Prev.NodeOffset)->Header.Next = Next;
  }
  void SetReg(FEXCore::IR::OrderedNodeWrapper W, FEXCore::IR::RegClass Cls, uint8_t Reg) {
    reinterpret_cast<FEXCore::IR::OrderedNode*>(List.data() + W.NodeOffset)->Reg =
        FEXCore::IR::PhysicalRegister(Cls, Reg).Raw;
  }
};
#endif

} // namespace

int main(int argc, char** argv) {
  LogMan::Throw::InstallHandler([](const char* Msg) {
    std::fprintf(stderr, "FEXCore THROW: %s\n", Msg ? Msg : "(null)");
    std::fflush(stderr);
    std::abort();
  });
  LogMan::Msg::InstallHandler([](LogMan::DebugLevels, const char* Msg) {
    std::fprintf(stderr, "FEXCore MSG: %s\n", Msg ? Msg : "(null)");
  });
  const std::string OutDir = (argc > 1) ? argv[1] : "/tmp";

  GuestIRCompiler Compiler;

  // -------------------------------------------------------------------------
  // 1. ARM64 multi-block loop + CMP+CSEL + ADDS dead-flag + X19..X21 forwarding + SVC
  //    X0 = 0 (sum), X1 = 5 (counter), X19 = 10, X20 = X19 + 2 (=12), X21 = X19 + X20 (=22)
  //    loop:
  //      ADD X0, X0, X1
  //      SUBS X1, X1, #1
  //      B.NE loop (-8)
  //    ADDS X2, X0, #100   (dead flags! overwritten by CMP below)
  //    CMP X0, #15         (SubNZCV folded into CSEL -> Select!)
  //    CSEL X3, X21, X2, EQ
  //    ADDS X4, X3, #1     (proves NZCV is dead after CSEL -> folds CMP+CSEL & ADDS X2!)
  //    MSR TPIDR_EL0, X19
  //    MRS X22, TPIDR_EL0  (forwarded directly from MSR -> eliminates LoadContext!)
  //    STR X3, [SP]
  //    LDR X5, [SP]        (DirectFlatGuestMemory store + load)
  //    ADD V0.4S, V1.4S, V2.4S (NEON SIMD via FEXCore::IR)
  //    MOV X8, #93
  //    SVC #0
  // -------------------------------------------------------------------------
  std::vector<uint8_t> Arm64Code;
  AppendU32(Arm64Code, 0xD2800000u); // MOV X0, #0
  AppendU32(Arm64Code, 0xD28000A1u); // MOV X1, #5
  AppendU32(Arm64Code, 0xD2800153u); // MOV X19, #10
  AppendU32(Arm64Code, 0x91000A74u); // ADD X20, X19, #2 (=12)
  AppendU32(Arm64Code, 0x8B140275u); // ADD X21, X19, X20 (=22)
  // loop (PC + 20):
  AppendU32(Arm64Code, 0x8B010000u); // ADD X0, X0, X1
  AppendU32(Arm64Code, 0xF1000421u); // SUBS X1, X1, #1
  AppendU32(Arm64Code, 0x54FFFFC1u); // B.NE -8 (offset -2*4 = -8 -> 0x54FFFFC1)
  AppendU32(Arm64Code, 0xB1019002u); // ADDS X2, X0, #100 (15+100=115, dead flags)
  AppendU32(Arm64Code, 0xF1003C1Fu); // CMP X0, #15
  AppendU32(Arm64Code, 0x9A8202A3u); // CSEL X3, X21, X2, EQ (X3 = X21 = 22)
  AppendU32(Arm64Code, 0xB1000464u); // ADDS X4, X3, #1 (=23)
  AppendU32(Arm64Code, 0xD51BD053u); // MSR TPIDR_EL0, X19
  AppendU32(Arm64Code, 0xD53BD056u); // MRS X22, TPIDR_EL0
  AppendU32(Arm64Code, 0xF90003E3u); // STR X3, [SP]
  AppendU32(Arm64Code, 0xF94003E5u); // LDR X5, [SP]
  AppendU32(Arm64Code, 0x4EA28420u); // ADD V0.4S, V1.4S, V2.4S
  AppendU32(Arm64Code, 0xDAC00E66u); // REV X6, X19
  AppendU32(Arm64Code, 0xDAC01267u); // CLZ X7, X19
  AppendU32(Arm64Code, 0x9E620263u); // SCVTF D3, X19
  AppendU32(Arm64Code, 0x1E632863u); // FADD D3, D3, D3
  AppendU32(Arm64Code, 0xD2800BA8u); // MOV X8, #93
  AppendU32(Arm64Code, 0xD4000001u); // SVC #0

  auto R64 = Compiler.CompileRegion(FEXCore::GuestArch::Arm64, Arm64Code.data(), Arm64Code.size(), 0x10000, 0x10000);
  if (!R64.Success) {
    std::fprintf(stderr, "ARM64 compile failed: %s\n", R64.Error.c_str());
    return 1;
  }
  CHECK(R64.Telemetry.PostRA);
  CHECK(R64.Telemetry.PostBlockCount >= 3);
  // NormalizeWasmLocalContextForwarding should eliminate redundant X19/X20 LoadContext!
  CHECK(R64.Telemetry.PostLoadContextCount < R64.Telemetry.PreLoadContextCount);
  // NormalizeWasmFlagSelects + DeadFlag should eliminate SUBNZCV & NZCVSELECT!
  CHECK(R64.Telemetry.PostSubNZCVCount < R64.Telemetry.PreSubNZCVCount);
  CHECK(R64.Telemetry.PostNZCVSelectCount < R64.Telemetry.PreNZCVSelectCount);
  WriteFile(OutDir + "/fexir_arm64.wasm", R64.WasmModuleBytes);

  // 1b. ARM64 recursive BL -> RET with cross-block DeferredExternalReturnFlags
  std::vector<uint8_t> Arm64ExtRetCode;
  AppendU32(Arm64ExtRetCode, 0x7100041Fu); // cmp w0, #1
  AppendU32(Arm64ExtRetCode, 0x54000109u); // b.ls +0x20 (-> 0x10024)
  AppendU32(Arm64ExtRetCode, 0xA9BF7BF3u); // stp x19, x30, [sp, #-16]!
  AppendU32(Arm64ExtRetCode, 0x2A0003F3u); // mov w19, w0
  AppendU32(Arm64ExtRetCode, 0x51000400u); // sub w0, w0, #1
  AppendU32(Arm64ExtRetCode, 0x97FFFFFBu); // bl -0x14 (-> 0x10000)
  AppendU32(Arm64ExtRetCode, 0x0B130000u); // add w0, w0, w19
  AppendU32(Arm64ExtRetCode, 0x7100067Fu); // cmp w19, #1
  AppendU32(Arm64ExtRetCode, 0xA8C17BF3u); // ldp x19, x30, [sp], #16
  AppendU32(Arm64ExtRetCode, 0xD65F03C0u); // ret
  auto R64ExtRet =
    Compiler.CompileRegion(FEXCore::GuestArch::Arm64, Arm64ExtRetCode.data(), Arm64ExtRetCode.size(), 0x10000, 0x10000);
  if (!R64ExtRet.Success) {
    std::fprintf(stderr, "ARM64 ext-ret compile failed: %s\n", R64ExtRet.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_ext_ret_flags.wasm", R64ExtRet.WasmModuleBytes);

  // 1c. ARM64 CMP + CCMP + B.cc (SubCondSub) fusion test
  std::vector<uint8_t> Arm64SubCondSubCode;
  AppendU32(Arm64SubCondSubCode, 0xF100001Fu); // cmp x0, #0
  AppendU32(Arm64SubCondSubCode, 0xFA401824u); // ccmp x1, #0, #4, ne
  AppendU32(Arm64SubCondSubCode, 0x54000080u); // b.eq +0x10 (-> 0x10018)
  AppendU32(Arm64SubCondSubCode, 0xD2800022u); // mov x2, #1
  AppendU32(Arm64SubCondSubCode, 0xD2800BA8u); // mov x8, #93
  AppendU32(Arm64SubCondSubCode, 0xD4000001u); // svc #0
  AppendU32(Arm64SubCondSubCode, 0xD2800042u); // mov x2, #2
  AppendU32(Arm64SubCondSubCode, 0xD2800BA8u); // mov x8, #93
  AppendU32(Arm64SubCondSubCode, 0xD4000001u); // svc #0
  auto R64SubCondSub = Compiler.CompileRegion(
    FEXCore::GuestArch::Arm64, Arm64SubCondSubCode.data(), Arm64SubCondSubCode.size(), 0x10000, 0x10000);
  if (!R64SubCondSub.Success) {
    std::fprintf(stderr, "ARM64 SubCondSub compile failed: %s\n", R64SubCondSub.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_sub_cond_sub.wasm", R64SubCondSub.WasmModuleBytes);

  // 1f. Multi-function BatchModuleCodeManager batch compilation (3 Arm64 regions -> 1 Wasm64 module)
  const GuestRegionSpec BatchRegions[3] = {
    {Arm64ExtRetCode.data(), Arm64ExtRetCode.size(), 0x20000, 0x20000, 256, false},
    {Arm64Code.data(), Arm64Code.size(), 0x10000, 0x10000, 256, false},
    {Arm64SubCondSubCode.data(), Arm64SubCondSubCode.size(), 0x30000, 0x30000, 256, false},
  };
  auto R64Batch = Compiler.CompileBatchRegions(FEXCore::GuestArch::Arm64, BatchRegions, 4, false);
  if (!R64Batch.Success) {
    std::fprintf(stderr, "ARM64 Batch compile failed: %s\n", R64Batch.Error.c_str());
    return 1;
  }
  CHECK(R64Batch.RegionCount == 3);
  CHECK(R64Batch.DecodedInstructions.size() == 3);
  WriteFile(OutDir + "/fexir_arm64_batch.wasm", R64Batch.WasmModuleBytes);
  std::printf("[PASS] ARM64 BatchModule (3 regions -> 1 Wasm64 module): wasm=%zuB\n",
              R64Batch.WasmModuleBytes.size());

  // 1g. Cross-region static direct call (b0 -> BL b2 -> RET b1) in 1 Wasm64 module
  std::vector<uint8_t> Arm64CallerCode;
  AppendU32(Arm64CallerCode, 0xD2800140u); // MOV X0, #10
  AppendU32(Arm64CallerCode, 0xD2800281u); // MOV X1, #20
  AppendU32(Arm64CallerCode, 0x94003FFEu); // BL 0x20000 (from PC=0x10008, delta=+0xFFF8)

  std::vector<uint8_t> Arm64CallerContCode;
  AppendU32(Arm64CallerContCode, 0x91001400u); // ADD X0, X0, #5
  AppendU32(Arm64CallerContCode, 0xD2800BA8u); // MOV X8, #93
  AppendU32(Arm64CallerContCode, 0xD4000001u); // SVC #0

  std::vector<uint8_t> Arm64CalleeCode;
  AppendU32(Arm64CalleeCode, 0x8B010000u); // ADD X0, X0, X1
  AppendU32(Arm64CalleeCode, 0xD65F03C0u); // RET

  const GuestRegionSpec DirectCallRegions[3] = {
    {Arm64CallerCode.data(), Arm64CallerCode.size(), 0x10000, 0x10000, 256, false, false},
    {Arm64CallerContCode.data(), Arm64CallerContCode.size(), 0x1000C, 0x1000C, 256, false, true},
    {Arm64CalleeCode.data(), Arm64CalleeCode.size(), 0x20000, 0x20000, 256, false, false},
  };
  auto R64DirectBatch = Compiler.CompileBatchRegions(
      FEXCore::GuestArch::Arm64, DirectCallRegions, 4, false, true);
  if (!R64DirectBatch.Success) {
    std::fprintf(stderr, "ARM64 DirectCallBatch compile failed: %s\n", R64DirectBatch.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_direct_call_batch.wasm", R64DirectBatch.WasmModuleBytes);
  std::printf("[PASS] ARM64 DirectCallBatch (b0 -> b2 -> b1): wasm=%zuB\n",
              R64DirectBatch.WasmModuleBytes.size());

  // 1h. ARM64 NativeFloatMath vector/scalar int<->float conversions (SCVTF/FCVTZS/FCVTNS)
  std::vector<uint8_t> Arm64FloatCvtCode;
  AppendU32(Arm64FloatCvtCode, 0x4E21D820u); // scvtf v0.4s, v1.4s
  AppendU32(Arm64FloatCvtCode, 0x4EA1B882u); // fcvtzs v2.4s, v4.4s
  AppendU32(Arm64FloatCvtCode, 0x4E21A885u); // fcvtns v5.4s, v4.4s
  AppendU32(Arm64FloatCvtCode, 0x1E600060u); // fcvtns w0, d3
  AppendU32(Arm64FloatCvtCode, 0x1E780061u); // fcvtzs w1, d3
  AppendU32(Arm64FloatCvtCode, 0xD2800BA8u); // mov x8, #93
  AppendU32(Arm64FloatCvtCode, 0xD4000001u); // svc #0
  auto R64FloatCvt = Compiler.CompileRegion(
      FEXCore::GuestArch::Arm64, Arm64FloatCvtCode.data(), Arm64FloatCvtCode.size(), 0x10000, 0x10000);
  if (!R64FloatCvt.Success) {
    std::fprintf(stderr, "ARM64 FloatCvt compile failed: %s\n", R64FloatCvt.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_float_cvt.wasm", R64FloatCvt.WasmModuleBytes);

  // 1i. ARM64 NativeFloatMath vector/scalar FMAX/FMIN/FRINT*
  std::vector<uint8_t> Arm64FloatMinMaxRoundCode;
  AppendU32(Arm64FloatMinMaxRoundCode, 0x4E24F426u); // fmax v6.4s, v1.4s, v4.4s
  AppendU32(Arm64FloatMinMaxRoundCode, 0x4EA4F427u); // fmin v7.4s, v1.4s, v4.4s
  AppendU32(Arm64FloatMinMaxRoundCode, 0x4EA18888u); // frintp v8.4s, v4.4s
  AppendU32(Arm64FloatMinMaxRoundCode, 0x4E219889u); // frintm v9.4s, v4.4s
  AppendU32(Arm64FloatMinMaxRoundCode, 0x1E63484Au); // fmax d10, d2, d3
  AppendU32(Arm64FloatMinMaxRoundCode, 0x1E63584Bu); // fmin d11, d2, d3
  AppendU32(Arm64FloatMinMaxRoundCode, 0x1E65C06Cu); // frintz d12, d3
  AppendU32(Arm64FloatMinMaxRoundCode, 0xD2800BA8u); // mov x8, #93
  AppendU32(Arm64FloatMinMaxRoundCode, 0xD4000001u); // svc #0
  auto R64FloatMinMaxRound = Compiler.CompileRegion(
      FEXCore::GuestArch::Arm64, Arm64FloatMinMaxRoundCode.data(), Arm64FloatMinMaxRoundCode.size(), 0x10000, 0x10000);
  if (!R64FloatMinMaxRound.Success) {
    std::fprintf(stderr, "ARM64 FloatMinMaxRound compile failed: %s\n", R64FloatMinMaxRound.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_float_minmax_round.wasm", R64FloatMinMaxRound.WasmModuleBytes);

  // 1d. ARM64 CMP + CSET + CSET + SUB (SubNZCV -> NZCVSELECT fusion, both dead-NZCV and live-NZCV)
  std::vector<uint8_t> Arm64CmpCsetDeadCode;
  AppendU32(Arm64CmpCsetDeadCode, 0x6B00005Fu); // cmp w2, w0
  AppendU32(Arm64CmpCsetDeadCode, 0x1A9FD7E1u); // cset w1, gt
  AppendU32(Arm64CmpCsetDeadCode, 0x1A9FA7E0u); // cset w0, lt
  AppendU32(Arm64CmpCsetDeadCode, 0x4B000020u); // sub w0, w1, w0
  AppendU32(Arm64CmpCsetDeadCode, 0x6B03007Fu); // cmp w3, w3 (kills earlier NZCV)
  AppendU32(Arm64CmpCsetDeadCode, 0xD2800BA8u); // mov x8, #93
  AppendU32(Arm64CmpCsetDeadCode, 0xD4000001u); // svc #0
  auto R64CmpCsetDead = Compiler.CompileRegion(
    FEXCore::GuestArch::Arm64, Arm64CmpCsetDeadCode.data(), Arm64CmpCsetDeadCode.size(), 0x10000, 0x10000);
  if (!R64CmpCsetDead.Success) {
    std::fprintf(stderr, "ARM64 CmpCsetDead compile failed: %s\n", R64CmpCsetDead.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_cmp_cset_dead.wasm", R64CmpCsetDead.WasmModuleBytes);

  std::vector<uint8_t> Arm64CmpCsetLiveCode;
  AppendU32(Arm64CmpCsetLiveCode, 0x6B00005Fu); // cmp w2, w0
  AppendU32(Arm64CmpCsetLiveCode, 0x1A9FD7E1u); // cset w1, gt
  AppendU32(Arm64CmpCsetLiveCode, 0xD2800BA8u); // mov x8, #93
  AppendU32(Arm64CmpCsetLiveCode, 0xD4000001u); // svc #0
  auto R64CmpCsetLive = Compiler.CompileRegion(
    FEXCore::GuestArch::Arm64, Arm64CmpCsetLiveCode.data(), Arm64CmpCsetLiveCode.size(), 0x10000, 0x10000);
  if (!R64CmpCsetLive.Success) {
    std::fprintf(stderr, "ARM64 CmpCsetLive compile failed: %s\n", R64CmpCsetLive.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_cmp_cset_live.wasm", R64CmpCsetLive.WasmModuleBytes);

  // 1e. ARM64 NEON SMULL / SMULL2 / UMULL (native Wasm SIMD128 extmul)
  std::vector<uint8_t> Arm64SimdExtmulCode;
  AppendU32(Arm64SimdExtmulCode, 0x0EA2C020u); // smull v0.2d, v1.2s, v2.2s
  AppendU32(Arm64SimdExtmulCode, 0x4EA2C023u); // smull2 v3.2d, v1.4s, v2.4s
  AppendU32(Arm64SimdExtmulCode, 0x2EA2C024u); // umull v4.2d, v1.2s, v2.2s
  AppendU32(Arm64SimdExtmulCode, 0xD2800BA8u); // mov x8, #93
  AppendU32(Arm64SimdExtmulCode, 0xD4000001u); // svc #0
  auto R64SimdExtmul = Compiler.CompileRegion(
    FEXCore::GuestArch::Arm64, Arm64SimdExtmulCode.data(), Arm64SimdExtmulCode.size(), 0x10000, 0x10000);
  if (!R64SimdExtmul.Success) {
    std::fprintf(stderr, "ARM64 SimdExtmul compile failed: %s\n", R64SimdExtmul.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_simd_extmul.wasm", R64SimdExtmul.WasmModuleBytes);
  std::printf("[PASS] ARM64 FEXCore::IR -> PassManager -> CompileWasm64IR: blocks=%u->%u subnzcv=%u->%u nzcvsel=%u->%u loadctx=%u->%u wasm=%zuB\n",
              R64.Telemetry.PreBlockCount, R64.Telemetry.PostBlockCount,
              R64.Telemetry.PreSubNZCVCount, R64.Telemetry.PostSubNZCVCount,
              R64.Telemetry.PreNZCVSelectCount, R64.Telemetry.PostNZCVSelectCount,
              R64.Telemetry.PreLoadContextCount, R64.Telemetry.PostLoadContextCount,
              R64.WasmModuleBytes.size());

  // -------------------------------------------------------------------------
  // 2. ARM32 A32 multi-block loop + SVC
  //    MOV R0, #0; MOV R1, #5
  //    loop: ADD R0, R0, R1; SUBS R1, R1, #1; BNE loop; MOV R7, #1; SVC #0
  // -------------------------------------------------------------------------
  std::vector<uint8_t> Arm32Code;
  AppendU32(Arm32Code, 0xE3A00000u); // MOV R0, #0
  AppendU32(Arm32Code, 0xE3A01005u); // MOV R1, #5
  AppendU32(Arm32Code, 0xE0800001u); // ADD R0, R0, R1
  AppendU32(Arm32Code, 0xE2511001u); // SUBS R1, R1, #1
  AppendU32(Arm32Code, 0x1AFFFFFCu); // BNE -16 (PC+8-16 = PC-8 -> loop)
  AppendU32(Arm32Code, 0xE16F2F10u); // CLZ R2, R0
  AppendU32(Arm32Code, 0xE0843092u); // UMULL R3, R4, R2, R0
  AppendU32(Arm32Code, 0xE3A07001u); // MOV R7, #1
  AppendU32(Arm32Code, 0xEF000000u); // SVC #0

  auto R32 = Compiler.CompileRegion(FEXCore::GuestArch::Arm32, Arm32Code.data(), Arm32Code.size(), 0x10000, 0x10000, 256, false);
  if (!R32.Success) {
    std::fprintf(stderr, "ARM32 A32 compile failed: %s\n", R32.Error.c_str());
    return 1;
  }
  CHECK(R32.Telemetry.PostRA);
  CHECK(R32.Telemetry.PostBlockCount >= 3);
  WriteFile(OutDir + "/fexir_arm32.wasm", R32.WasmModuleBytes);
  std::printf("[PASS] ARM32 A32 FEXCore::IR -> PassManager -> CompileWasm64IR: blocks=%u->%u wasm=%zuB\n",
              R32.Telemetry.PreBlockCount, R32.Telemetry.PostBlockCount, R32.WasmModuleBytes.size());

  // -------------------------------------------------------------------------
  // 3. ARM32 Thumb-2 multi-block loop + SVC
  //    MOVS R0, #0; MOVS R1, #5
  //    loop: ADD R0, R0, R1 (1840); SUBS R1, #1 (3901); BNE -8 (D1FC); MOVS R7, #1 (2701); SVC #0 (DF00)
  // -------------------------------------------------------------------------
  std::vector<uint8_t> ThumbCode;
  AppendU16(ThumbCode, 0x2000u); // MOVS R0, #0
  AppendU16(ThumbCode, 0x2105u); // MOVS R1, #5
  AppendU16(ThumbCode, 0x1840u); // ADDS R0, R0, R1
  AppendU16(ThumbCode, 0x3901u); // SUBS R1, #1
  AppendU16(ThumbCode, 0xD1FCu); // BNE -8 (PC+4-8 = PC-4)
  AppendU16(ThumbCode, 0x2701u); // MOVS R7, #1
  AppendU16(ThumbCode, 0xDF00u); // SVC #0

  auto RThumb = Compiler.CompileRegion(FEXCore::GuestArch::Arm32, ThumbCode.data(), ThumbCode.size(), 0x10000, 0x10000, 256, true);
  if (!RThumb.Success) {
    std::fprintf(stderr, "ARM32 Thumb-2 compile failed: %s\n", RThumb.Error.c_str());
    return 1;
  }
  CHECK(RThumb.Telemetry.PostRA);
  CHECK(RThumb.Telemetry.PostBlockCount >= 3);
  WriteFile(OutDir + "/fexir_thumb2.wasm", RThumb.WasmModuleBytes);
  std::printf("[PASS] ARM32 Thumb-2 FEXCore::IR -> PassManager -> CompileWasm64IR: blocks=%u->%u wasm=%zuB\n",
              RThumb.Telemetry.PreBlockCount, RThumb.Telemetry.PostBlockCount, RThumb.WasmModuleBytes.size());

  // -------------------------------------------------------------------------
  // 4. RISC-V 64 (RV64GC) multi-block loop + x20 context forwarding + ECALL
  //    ADDI x10, x0, 0   (a0 = 0)
  //    ADDI x11, x0, 5   (a1 = 5)
  //    ADDI x20, x0, 7   (s4 = 7)
  //    ADDI x21, x20, 3  (s5 = 10 -> tests x20 forwarding!)
  //    loop:
  //      ADD x10, x10, x11
  //      ADDI x11, x11, -1
  //      BNE x11, x0, -8
  //    ADD x12, x10, x21 (a2 = 15 + 10 = 25)
  //    ADDI x17, x0, 93  (a7 = 93)
  //    ECALL
  // -------------------------------------------------------------------------
  std::vector<uint8_t> Rv64Code;
  AppendU32(Rv64Code, 0x00000513u); // ADDI x10, x0, 0
  AppendU32(Rv64Code, 0x00500593u); // ADDI x11, x0, 5
  AppendU32(Rv64Code, 0x00700A13u); // ADDI x20, x0, 7
  AppendU32(Rv64Code, 0x003A0A93u); // ADDI x21, x20, 3
  AppendU32(Rv64Code, 0x00B50533u); // ADD x10, x10, x11
  AppendU32(Rv64Code, 0xFFF58593u); // ADDI x11, x11, -1
  AppendU32(Rv64Code, 0xFE059CE3u); // BNE x11, x0, -8
  AppendU32(Rv64Code, 0x01550633u); // ADD x12, x10, x21
  AppendU32(Rv64Code, 0xF20A00D3u); // FMV.D.X f1, x20
  AppendU32(Rv64Code, 0x021080D3u); // FADD.D f1, f1, f1
  AppendU32(Rv64Code, 0x05D00893u); // ADDI x17, x0, 93
  AppendU32(Rv64Code, 0x00000073u); // ECALL

  auto RRV64 = Compiler.CompileRegion(FEXCore::GuestArch::RiscV64, Rv64Code.data(), Rv64Code.size(), 0x10000, 0x10000);
  if (!RRV64.Success) {
    std::fprintf(stderr, "RISC-V 64 compile failed: %s\n", RRV64.Error.c_str());
    return 1;
  }
  CHECK(RRV64.Telemetry.PostRA);
  CHECK(RRV64.Telemetry.PostBlockCount >= 3);
  CHECK(RRV64.Telemetry.PostLoadContextCount <= RRV64.Telemetry.PreLoadContextCount);
  WriteFile(OutDir + "/fexir_rv64.wasm", RRV64.WasmModuleBytes);
  std::printf("[PASS] RISC-V 64 FEXCore::IR -> PassManager -> CompileWasm64IR: blocks=%u->%u loadctx=%u->%u wasm=%zuB\n",
              RRV64.Telemetry.PreBlockCount, RRV64.Telemetry.PostBlockCount,
              RRV64.Telemetry.PreLoadContextCount, RRV64.Telemetry.PostLoadContextCount,
              RRV64.WasmModuleBytes.size());

  // -------------------------------------------------------------------------
  // 5. RISC-V 32 (RV32GC) multi-block loop + ECALL
  // -------------------------------------------------------------------------
  auto RRV32 = Compiler.CompileRegion(FEXCore::GuestArch::RiscV32, Rv64Code.data(), Rv64Code.size(), 0x10000, 0x10000);
  if (!RRV32.Success) {
    std::fprintf(stderr, "RISC-V 32 compile failed: %s\n", RRV32.Error.c_str());
    return 1;
  }
  CHECK(RRV32.Telemetry.PostRA);
  CHECK(RRV32.Telemetry.PostBlockCount >= 3);
  WriteFile(OutDir + "/fexir_rv32.wasm", RRV32.WasmModuleBytes);
  std::printf("[PASS] RISC-V 32 FEXCore::IR -> PassManager -> CompileWasm64IR: blocks=%u->%u wasm=%zuB\n",
              RRV32.Telemetry.PreBlockCount, RRV32.Telemetry.PostBlockCount, RRV32.WasmModuleBytes.size());

  // 4b. RISC-V 64 F/D floating-point (FCVT/FADD/FMADD/FMIN/FMAX/FSGNJN/FLT/FEQ/FCVT.W.D)
  std::vector<uint8_t> RV64FPCode;
  AppendU32(RV64FPCode, 0xD20500D3u); // fcvt.d.w f1, x10
  AppendU32(RV64FPCode, 0xD2058153u); // fcvt.d.w f2, x11
  AppendU32(RV64FPCode, 0x022081D3u); // fadd.d f3, f1, f2
  AppendU32(RV64FPCode, 0x1A208243u); // fmadd.d f4, f1, f2, f3
  AppendU32(RV64FPCode, 0x2A2082D3u); // fmin.d f5, f1, f2
  AppendU32(RV64FPCode, 0x2A209353u); // fmax.d f6, f1, f2
  AppendU32(RV64FPCode, 0x224213D3u); // fsgnjn.d f7, f4, f4 (fneg.d)
  AppendU32(RV64FPCode, 0xA2209653u); // flt.d x12, f1, f2
  AppendU32(RV64FPCode, 0xA24226D3u); // feq.d x13, f4, f4
  AppendU32(RV64FPCode, 0xC2039753u); // fcvt.w.d x14, f7, rtz
  // Pack 2x16-bit RVC FP stack store/load: c.fsdsp f4, 8(sp); c.fldsp f8, 8(sp)
  // c.fsdsp f4, 8(sp): 101 001 000 00100 10 = 0xA412
  // c.fldsp f8, 8(sp): 001 0 01000 01 000 10 = 0x2422
  AppendU32(RV64FPCode, (0x2422u << 16) | 0xA412u);
  AppendU32(RV64FPCode, 0x05D00893u); // addi x17, x0, 93
  AppendU32(RV64FPCode, 0x00000073u); // ecall
  auto RRV64FP = Compiler.CompileRegion(
      FEXCore::GuestArch::RiscV64, RV64FPCode.data(), RV64FPCode.size(), 0x40000, 0x40000);
  if (!RRV64FP.Success) {
    std::fprintf(stderr, "RISC-V 64 FP compile failed: %s\n", RRV64FP.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_rv64_fp.wasm", RRV64FP.WasmModuleBytes);

  // 4c. ARM32 VFP floating-point (VMOV S<->R, VCVT.F64.S32, VADD.F64, VMUL.F64, VNEG.F64, VCVT.S32.F64)
  std::vector<uint8_t> Arm32VfpCode;
  AppendU32(Arm32VfpCode, 0xEE000A10u); // vmov s0, r0
  AppendU32(Arm32VfpCode, 0xEE001A90u); // vmov s1, r1
  AppendU32(Arm32VfpCode, 0xEEB82BC0u); // vcvt.f64.s32 d2, s0
  AppendU32(Arm32VfpCode, 0xEEB83BE0u); // vcvt.f64.s32 d3, s1
  AppendU32(Arm32VfpCode, 0xEE324B03u); // vadd.f64 d4, d2, d3
  AppendU32(Arm32VfpCode, 0xEE245B02u); // vmul.f64 d5, d4, d2
  AppendU32(Arm32VfpCode, 0xEEB16B45u); // vneg.f64 d6, d5
  AppendU32(Arm32VfpCode, 0xEEBD7BC6u); // vcvt.s32.f64 s14, d6
  AppendU32(Arm32VfpCode, 0xEE172A10u); // vmov r2, s14
  AppendU32(Arm32VfpCode, 0xE3A07001u); // mov r7, #1
  AppendU32(Arm32VfpCode, 0xEF000000u); // svc #0
  auto RArm32Vfp = Compiler.CompileRegion(
      FEXCore::GuestArch::Arm32, Arm32VfpCode.data(), Arm32VfpCode.size(), 0x50000, 0x50000);
  if (!RArm32Vfp.Success) {
    std::fprintf(stderr, "ARM32 VFP compile failed: %s\n", RArm32Vfp.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm32_vfp.wasm", RArm32Vfp.WasmModuleBytes);

  // 12. ARM64 LSE atomic min/max: LDSMAX, LDSMIN, LDUMAX, LDUMIN
  auto Arm64Lse = [](uint32_t SizeBits, uint32_t OpcA, uint32_t Rs, uint32_t Rn, uint32_t Rt) -> uint32_t {
    return (SizeBits << 30) | 0x38200000u | (Rs << 16) | (OpcA << 12) | (Rn << 5) | Rt;
  };
  std::vector<uint8_t> Arm64AtomicMinMaxCode;
  AppendU32(Arm64AtomicMinMaxCode, Arm64Lse(3, 4, 1, 0, 10)); // ldsmax x1, x10, [x0]
  AppendU32(Arm64AtomicMinMaxCode, Arm64Lse(2, 5, 1, 2, 11)); // ldsmin w1, w11, [x2]
  AppendU32(Arm64AtomicMinMaxCode, Arm64Lse(2, 6, 1, 3, 12)); // ldumax w1, w12, [x3]
  AppendU32(Arm64AtomicMinMaxCode, Arm64Lse(3, 7, 4, 5, 13)); // ldumin x4, x13, [x5]
  AppendU32(Arm64AtomicMinMaxCode, 0xD2800BA8u);               // mov x8, #93
  AppendU32(Arm64AtomicMinMaxCode, 0xD4000001u);               // svc #0
  auto RArm64AtomicMinMax = Compiler.CompileRegion(
      FEXCore::GuestArch::Arm64, Arm64AtomicMinMaxCode.data(), Arm64AtomicMinMaxCode.size(), 0x60000, 0x60000);
  if (!RArm64AtomicMinMax.Success) {
    std::fprintf(stderr, "ARM64 atomic min/max compile failed: %s\n", RArm64AtomicMinMax.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_atomic_minmax.wasm", RArm64AtomicMinMax.WasmModuleBytes);

  // 13. RISC-V 64 A-extension atomic min/max: amomin.w, amomax.w, amominu.w, amomaxu.w, amomin.d, amomax.d
  auto RvAmo = [](uint32_t Funct5, uint32_t Funct3, uint32_t Rs2, uint32_t Rs1, uint32_t Rd) -> uint32_t {
    return (Funct5 << 27) | (Rs2 << 20) | (Rs1 << 15) | (Funct3 << 12) | (Rd << 7) | 0x2Fu;
  };
  std::vector<uint8_t> RvAtomicMinMaxCode;
  AppendU32(RvAtomicMinMaxCode, RvAmo(0x10u, 2u, 11u, 10u, 20u)); // amomin.w x20, x11, (x10)
  AppendU32(RvAtomicMinMaxCode, RvAmo(0x14u, 2u, 11u, 12u, 21u)); // amomax.w x21, x11, (x12)
  AppendU32(RvAtomicMinMaxCode, RvAmo(0x18u, 2u, 11u, 13u, 22u)); // amominu.w x22, x11, (x13)
  AppendU32(RvAtomicMinMaxCode, RvAmo(0x1Cu, 2u, 11u, 14u, 23u)); // amomaxu.w x23, x11, (x14)
  AppendU32(RvAtomicMinMaxCode, RvAmo(0x10u, 3u, 11u, 15u, 24u)); // amomin.d x24, x11, (x15)
  AppendU32(RvAtomicMinMaxCode, RvAmo(0x14u, 3u, 17u, 16u, 25u)); // amomax.d x25, x17, (x16)
  AppendU32(RvAtomicMinMaxCode, 0x05D00893u);                     // addi a7, x0, 93
  AppendU32(RvAtomicMinMaxCode, 0x00000073u);                     // ecall
  auto RRvAtomicMinMax = Compiler.CompileRegion(
      FEXCore::GuestArch::RiscV64, RvAtomicMinMaxCode.data(), RvAtomicMinMaxCode.size(), 0x70000, 0x70000);
  if (!RRvAtomicMinMax.Success) {
    std::fprintf(stderr, "RV64 atomic min/max compile failed: %s\n", RRvAtomicMinMax.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_rv64_atomic_minmax.wasm", RRvAtomicMinMax.WasmModuleBytes);

  // 14. ARM64 32-bit/64-bit CLZ/CLS + CASB/CASH
  std::vector<uint8_t> Arm64BitCountCasCode;
  auto Arm64Clz = [](uint32_t Sf, uint32_t Rn, uint32_t Rd) -> uint32_t {
    return (Sf << 31) | 0x5AC01000u | (Rn << 5) | Rd;
  };
  auto Arm64Cls = [](uint32_t Sf, uint32_t Rn, uint32_t Rd) -> uint32_t {
    return (Sf << 31) | 0x5AC01400u | (Rn << 5) | Rd;
  };
  AppendU32(Arm64BitCountCasCode, Arm64Clz(0, 0, 10));                      // clz w10, w0
  AppendU32(Arm64BitCountCasCode, Arm64Clz(0, 1, 11));                      // clz w11, w1
  AppendU32(Arm64BitCountCasCode, Arm64Cls(0, 2, 12));                      // cls w12, w2
  AppendU32(Arm64BitCountCasCode, Arm64Cls(0, 3, 13));                      // cls w13, w3
  AppendU32(Arm64BitCountCasCode, Arm64Cls(1, 4, 14));                      // cls x14, x4
  AppendU32(Arm64BitCountCasCode, 0x08A07C00u | (5u << 16) | (7u << 5) | 6u);   // casb w5, w6, [x7]
  AppendU32(Arm64BitCountCasCode, 0x48A07C00u | (16u << 16) | (15u << 5) | 17u); // cash w16, w17, [x15]
  AppendU32(Arm64BitCountCasCode, 0xD2800BA8u);                             // mov x8, #93
  AppendU32(Arm64BitCountCasCode, 0xD4000001u);                             // svc #0
  auto RArm64BitCountCas = Compiler.CompileRegion(
      FEXCore::GuestArch::Arm64, Arm64BitCountCasCode.data(), Arm64BitCountCasCode.size(), 0x80000, 0x80000);
  if (!RArm64BitCountCas.Success) {
    std::fprintf(stderr, "ARM64 bitcount/cas compile failed: %s\n", RArm64BitCountCas.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_bitcount_cas.wasm", RArm64BitCountCas.WasmModuleBytes);

  // 15. RISC-V 64 Zbb bitmanip: clz/ctz/cpop/sext.b/sext.h/zext.h/min/max/andn/orn/xnor/rol/rori/rev8
  std::vector<uint8_t> RvZbbCode;
  auto RvOpImm = [](uint32_t Imm12, uint32_t Rs1, uint32_t Funct3, uint32_t Rd, uint32_t Opcode = 0x13u) -> uint32_t {
    return ((Imm12 & 0xFFFu) << 20) | (Rs1 << 15) | (Funct3 << 12) | (Rd << 7) | Opcode;
  };
  auto RvOp = [](uint32_t Funct7, uint32_t Rs2, uint32_t Rs1, uint32_t Funct3, uint32_t Rd, uint32_t Opcode = 0x33u) -> uint32_t {
    return (Funct7 << 25) | (Rs2 << 20) | (Rs1 << 15) | (Funct3 << 12) | (Rd << 7) | Opcode;
  };
  AppendU32(RvZbbCode, RvOpImm(0x600u, 10u, 1u, 20u));          // clz x20, x10
  AppendU32(RvZbbCode, RvOpImm(0x601u, 10u, 1u, 21u));          // ctz x21, x10
  AppendU32(RvZbbCode, RvOpImm(0x602u, 10u, 1u, 22u));          // cpop x22, x10
  AppendU32(RvZbbCode, RvOpImm(0x604u, 10u, 1u, 23u));          // sext.b x23, x10
  AppendU32(RvZbbCode, RvOpImm(0x605u, 10u, 1u, 24u));          // sext.h x24, x10
  AppendU32(RvZbbCode, RvOp(0x04u, 0u, 10u, 4u, 25u, 0x3Bu));   // zext.h x25, x10
  AppendU32(RvZbbCode, RvOp(0x05u, 12u, 11u, 4u, 26u));         // min x26, x11, x12
  AppendU32(RvZbbCode, RvOp(0x05u, 12u, 11u, 6u, 27u));         // max x27, x11, x12
  AppendU32(RvZbbCode, RvOp(0x20u, 12u, 11u, 7u, 28u));         // andn x28, x11, x12
  AppendU32(RvZbbCode, RvOp(0x30u, 13u, 10u, 1u, 29u));         // rol x29, x10, x13
  AppendU32(RvZbbCode, RvOpImm(0x6B8u, 10u, 5u, 30u));          // rev8 x30, x10
  AppendU32(RvZbbCode, RvOpImm(0x604u, 10u, 5u, 31u));          // rori x31, x10, 4
  AppendU32(RvZbbCode, 0x05D00893u);                            // addi a7, x0, 93
  AppendU32(RvZbbCode, 0x00000073u);                            // ecall
  auto RRvZbb = Compiler.CompileRegion(
      FEXCore::GuestArch::RiscV64, RvZbbCode.data(), RvZbbCode.size(), 0x90000, 0x90000);
  if (!RRvZbb.Success) {
    std::fprintf(stderr, "RV64 Zbb compile failed: %s\n", RRvZbb.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_rv64_zbb.wasm", RRvZbb.WasmModuleBytes);

  // 16. ARM32 A32 SDIV/UDIV, BFI/BFC, REV/REV16/RBIT/REVSH
  std::vector<uint8_t> Arm32BitDivCode;
  AppendU32(Arm32BitDivCode, 0xE714F110u); // sdiv r4, r0, r1
  AppendU32(Arm32BitDivCode, 0xE735F112u); // udiv r5, r2, r1
  AppendU32(Arm32BitDivCode, 0xE6BF6F30u); // rev r6, r0
  AppendU32(Arm32BitDivCode, 0xE6BF8FB0u); // rev16 r8, r0
  AppendU32(Arm32BitDivCode, 0xE6FF9FB3u); // revsh r9, r3
  AppendU32(Arm32BitDivCode, 0xE7CB0412u); // bfi r0, r2, #8, #4 (msb=11, lsb=8)
  AppendU32(Arm32BitDivCode, 0xE7C7021Fu); // bfc r0, #4, #4 (msb=7, lsb=4)
  AppendU32(Arm32BitDivCode, 0xE3A07001u); // mov r7, #1
  AppendU32(Arm32BitDivCode, 0xEF000000u); // svc #0
  auto RArm32BitDiv = Compiler.CompileRegion(
      FEXCore::GuestArch::Arm32, Arm32BitDivCode.data(), Arm32BitDivCode.size(), 0xA0000, 0xA0000);
  if (!RArm32BitDiv.Success) {
    std::fprintf(stderr, "ARM32 bitops/div compile failed: %s\n", RArm32BitDiv.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm32_bitops_div.wasm", RArm32BitDiv.WasmModuleBytes);

  // 17. ARM64 AdvSIMD SMAX/UMIN, CNT, ABS, NEG, NOT
  std::vector<uint8_t> Arm64NeonOpsCode;
  AppendU32(Arm64NeonOpsCode, 0x4EA26423u); // smax v3.4s, v1.4s, v2.4s
  AppendU32(Arm64NeonOpsCode, 0x6EA26C24u); // umin v4.4s, v1.4s, v2.4s
  AppendU32(Arm64NeonOpsCode, 0x4E205825u); // cnt v5.16b, v1.16b
  AppendU32(Arm64NeonOpsCode, 0x4EA0B826u); // abs v6.4s, v1.4s
  AppendU32(Arm64NeonOpsCode, 0x6EA0B827u); // neg v7.4s, v1.4s
  AppendU32(Arm64NeonOpsCode, 0x6E205848u); // not v8.16b, v2.16b
  AppendU32(Arm64NeonOpsCode, 0xD2800BA8u); // mov x8, #93
  AppendU32(Arm64NeonOpsCode, 0xD4000001u); // svc #0
  auto RArm64NeonOps = Compiler.CompileRegion(
      FEXCore::GuestArch::Arm64, Arm64NeonOpsCode.data(), Arm64NeonOpsCode.size(), 0xB0000, 0xB0000);
  if (!RArm64NeonOps.Success) {
    std::fprintf(stderr, "ARM64 NEON ops compile failed: %s\n", RArm64NeonOps.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_neon_ops.wasm", RArm64NeonOps.WasmModuleBytes);

  // 18. ARM32 A32 register-offset LDR/STR/LDRB/STRB (LSL #2, negative offset, pre-index writeback)
  std::vector<uint8_t> Arm32RegLdrStrCode;
  AppendU32(Arm32RegLdrStrCode, 0xE7813102u); // str  r3, [r1, r2, lsl #2]
  AppendU32(Arm32RegLdrStrCode, 0xE7914102u); // ldr  r4, [r1, r2, lsl #2]
  AppendU32(Arm32RegLdrStrCode, 0xE7015102u); // str  r5, [r1, -r2, lsl #2]
  AppendU32(Arm32RegLdrStrCode, 0xE7116102u); // ldr  r6, [r1, -r2, lsl #2]
  AppendU32(Arm32RegLdrStrCode, 0xE7E13002u); // strb r3, [r1, r2]!
  AppendU32(Arm32RegLdrStrCode, 0xE5D18000u); // ldrb r8, [r1]
  AppendU32(Arm32RegLdrStrCode, 0xE3A07001u); // mov r7, #1
  AppendU32(Arm32RegLdrStrCode, 0xEF000000u); // svc #0
  auto RArm32RegLdrStr = Compiler.CompileRegion(
      FEXCore::GuestArch::Arm32, Arm32RegLdrStrCode.data(), Arm32RegLdrStrCode.size(), 0xC0000, 0xC0000);
  if (!RArm32RegLdrStr.Success) {
    std::fprintf(stderr, "ARM32 reg-offset LDR/STR compile failed: %s\n", RArm32RegLdrStr.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm32_reg_ldrstr.wasm", RArm32RegLdrStr.WasmModuleBytes);

  // 19. ARM64 UBFM/SBFM (LSL/LSR/ASR/SBFIZ), EXTR (ROR), MNEG, CSETM, BIC, ADD/SUB shifted
  std::vector<uint8_t> Arm64BitfieldCompoundCode;
  AppendU32(Arm64BitfieldCompoundCode, 0xD2824680u); // movz x0, #0x1234
  AppendU32(Arm64BitfieldCompoundCode, 0xD37CEC01u); // lsl x1, x0, #4
  AppendU32(Arm64BitfieldCompoundCode, 0xD342FC22u); // lsr x2, x1, #2
  AppendU32(Arm64BitfieldCompoundCode, 0x92801FE3u); // movn x3, #0xFF (-256)
  AppendU32(Arm64BitfieldCompoundCode, 0x9344FC64u); // asr x4, x3, #4 (-16)
  AppendU32(Arm64BitfieldCompoundCode, 0xD28010A6u); // movz x6, #0x85
  AppendU32(Arm64BitfieldCompoundCode, 0x937C1CC5u); // sbfiz x5, x6, #4, #8 (-1968)
  AppendU32(Arm64BitfieldCompoundCode, 0x93C01007u); // ror x7, x0, #4
  AppendU32(Arm64BitfieldCompoundCode, 0x9B00FCC9u); // mneg x9, x6, x0
  AppendU32(Arm64BitfieldCompoundCode, 0xEB06001Fu); // cmp x0, x6
  AppendU32(Arm64BitfieldCompoundCode, 0xDA9F03EAu); // csetm x10, ne
  AppendU32(Arm64BitfieldCompoundCode, 0x8A26000Bu); // bic x11, x0, x6
  AppendU32(Arm64BitfieldCompoundCode, 0x8B060C0Cu); // add x12, x0, x6, lsl #3
  AppendU32(Arm64BitfieldCompoundCode, 0x4B06080Du); // sub w13, w0, w6, lsl #2
  AppendU32(Arm64BitfieldCompoundCode, 0xD2800BA8u); // mov x8, #93
  AppendU32(Arm64BitfieldCompoundCode, 0xD4000001u); // svc #0
  auto RArm64BitfieldCompound = Compiler.CompileRegion(
      FEXCore::GuestArch::Arm64, Arm64BitfieldCompoundCode.data(), Arm64BitfieldCompoundCode.size(), 0xD0000, 0xD0000);
  if (!RArm64BitfieldCompound.Success) {
    std::fprintf(stderr, "ARM64 bitfield/compound compile failed: %s\n", RArm64BitfieldCompound.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_bitfield_compound.wasm", RArm64BitfieldCompound.WasmModuleBytes);

  // 20. ARM64 AdvSIMD ZIP1/ZIP2/TRN1/TRN2 (128-bit) and UZP1/UZP2 (64-bit)
  std::vector<uint8_t> Arm64NeonPermuteCode;
  AppendU32(Arm64NeonPermuteCode, 0x4E823823u); // zip1 v3.4s, v1.4s, v2.4s
  AppendU32(Arm64NeonPermuteCode, 0x4E827824u); // zip2 v4.4s, v1.4s, v2.4s
  AppendU32(Arm64NeonPermuteCode, 0x4E822825u); // trn1 v5.4s, v1.4s, v2.4s
  AppendU32(Arm64NeonPermuteCode, 0x4E826826u); // trn2 v6.4s, v1.4s, v2.4s
  AppendU32(Arm64NeonPermuteCode, 0x0E821827u); // uzp1 v7.2s, v1.2s, v2.2s
  AppendU32(Arm64NeonPermuteCode, 0x0E825828u); // uzp2 v8.2s, v1.2s, v2.2s
  AppendU32(Arm64NeonPermuteCode, 0xD2800BA8u); // mov x8, #93
  AppendU32(Arm64NeonPermuteCode, 0xD4000001u); // svc #0
  auto RArm64NeonPermute = Compiler.CompileRegion(
      FEXCore::GuestArch::Arm64, Arm64NeonPermuteCode.data(), Arm64NeonPermuteCode.size(), 0xE0000, 0xE0000);
  if (!RArm64NeonPermute.Success) {
    std::fprintf(stderr, "ARM64 NEON permute compile failed: %s\n", RArm64NeonPermute.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_neon_permute.wasm", RArm64NeonPermute.WasmModuleBytes);

  // 21. ARM64 AdvSIMD REV64/REV32
  std::vector<uint8_t> Arm64NeonRevCode;
  AppendU32(Arm64NeonRevCode, 0x4EA00822u); // rev64 v2.4s, v1.4s
  AppendU32(Arm64NeonRevCode, 0x6E600823u); // rev32 v3.8h, v1.8h
  AppendU32(Arm64NeonRevCode, 0x0E200824u); // rev64 v4.8b, v1.8b
  AppendU32(Arm64NeonRevCode, 0xD2800BA8u); // mov x8, #93
  AppendU32(Arm64NeonRevCode, 0xD4000001u); // svc #0
  auto RArm64NeonRev = Compiler.CompileRegion(
      FEXCore::GuestArch::Arm64, Arm64NeonRevCode.data(), Arm64NeonRevCode.size(), 0xF0000, 0xF0000);
  if (!RArm64NeonRev.Success) {
    std::fprintf(stderr, "ARM64 NEON rev compile failed: %s\n", RArm64NeonRev.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_neon_rev.wasm", RArm64NeonRev.WasmModuleBytes);

  // 22. RISC-V 64 Zba (SH1ADD/SH2ADD/SH3ADD/ADD.UW/SH2ADD.UW/SLLI.UW)
  std::vector<uint8_t> RvZbaCode;
  AppendU32(RvZbaCode, 0x20B52633u); // sh1add x12, x10, x11
  AppendU32(RvZbaCode, 0x20A5C6B3u); // sh2add x13, x11, x10
  AppendU32(RvZbaCode, 0x20B5E733u); // sh3add x14, x11, x11
  AppendU32(RvZbaCode, 0x08B507BBu); // add.uw x15, x10, x11
  AppendU32(RvZbaCode, 0x20B5483Bu); // sh2add.uw x16, x10, x11
  AppendU32(RvZbaCode, 0x0845189Bu); // slli.uw x17, x10, 4
  AppendU32(RvZbaCode, 0x00000073u); // ecall
  auto RRvZba = Compiler.CompileRegion(
      FEXCore::GuestArch::RiscV64, RvZbaCode.data(), RvZbaCode.size(), 0xF4000, 0xF4000);
  if (!RRvZba.Success) {
    std::fprintf(stderr, "RISC-V Zba compile failed: %s\n", RRvZba.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_rv64_zba.wasm", RRvZba.WasmModuleBytes);

  // 23. ARM64 AdvSIMD TBL (1/2/4-reg) & TBX (1/2-reg)
  std::vector<uint8_t> Arm64NeonTblCode;
  AppendU32(Arm64NeonTblCode, 0x4E040007u); // tbl v7.16b, {v0.16b}, v4.16b
  AppendU32(Arm64NeonTblCode, 0x0E040008u); // tbl v8.8b, {v0.16b}, v4.8b
  AppendU32(Arm64NeonTblCode, 0x4E042009u); // tbl v9.16b, {v0.16b, v1.16b}, v4.16b
  AppendU32(Arm64NeonTblCode, 0x4E04600Au); // tbl v10.16b, {v0.16b..v3.16b}, v4.16b
  AppendU32(Arm64NeonTblCode, 0x4E041005u); // tbx v5.16b, {v0.16b}, v4.16b
  AppendU32(Arm64NeonTblCode, 0x4E043006u); // tbx v6.16b, {v0.16b, v1.16b}, v4.16b
  AppendU32(Arm64NeonTblCode, 0xD4000001u); // svc #0
  auto RArm64NeonTbl = Compiler.CompileRegion(
      FEXCore::GuestArch::Arm64, Arm64NeonTblCode.data(), Arm64NeonTblCode.size(), 0xF5000, 0xF5000);
  if (!RArm64NeonTbl.Success) {
    std::fprintf(stderr, "ARM64 NEON TBL/TBX compile failed: %s\n", RArm64NeonTbl.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_neon_tbl.wasm", RArm64NeonTbl.WasmModuleBytes);

  // 24. RISC-V 64 Zbs (BSETI/BCLRI/BINVI/BEXTI/BSET/BEXT/BCLR/BINV)
  std::vector<uint8_t> RvZbsCode;
  AppendU32(RvZbsCode, 0x2A851613u); // bseti x12, x10, 40
  AppendU32(RvZbsCode, 0x48861693u); // bclri x13, x12, 8
  AppendU32(RvZbsCode, 0x68069713u); // binvi x14, x13, 0
  AppendU32(RvZbsCode, 0x4A875793u); // bexti x15, x14, 40
  AppendU32(RvZbsCode, 0x28B71833u); // bset  x16, x14, x11
  AppendU32(RvZbsCode, 0x48B858B3u); // bext  x17, x16, x11
  AppendU32(RvZbsCode, 0x48B81933u); // bclr  x18, x16, x11
  AppendU32(RvZbsCode, 0x68B919B3u); // binv  x19, x18, x11
  AppendU32(RvZbsCode, 0x00000073u); // ecall
  auto RRvZbs = Compiler.CompileRegion(
      FEXCore::GuestArch::RiscV64, RvZbsCode.data(), RvZbsCode.size(), 0xF6000, 0xF6000);
  if (!RRvZbs.Success) {
    std::fprintf(stderr, "RISC-V Zbs compile failed: %s\n", RRvZbs.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_rv64_zbs.wasm", RRvZbs.WasmModuleBytes);

  // 25. ARM64 OP_WASMBITSELECT (64-bit Pattern A, 32-bit Pattern A, 64-bit Pattern C) + REV32
  std::vector<uint8_t> ArmBitSelCode;
  AppendU32(ArmBitSelCode, 0x8a030020u); // and x0, x1, x3
  AppendU32(ArmBitSelCode, 0x8a230044u); // bic x4, x2, x3
  AppendU32(ArmBitSelCode, 0xaa040000u); // orr x0, x0, x4
  AppendU32(ArmBitSelCode, 0x0a030028u); // and w8, w1, w3
  AppendU32(ArmBitSelCode, 0x0a230044u); // bic w4, w2, w3
  AppendU32(ArmBitSelCode, 0x2a040108u); // orr w8, w8, w4
  AppendU32(ArmBitSelCode, 0xd2800004u); // mov x4, #0 (kills dead temp x4)
  AppendU32(ArmBitSelCode, 0xca02002bu); // eor x11, x1, x2
  AppendU32(ArmBitSelCode, 0x8a03016bu); // and x11, x11, x3
  AppendU32(ArmBitSelCode, 0xca02016bu); // eor x11, x11, x2
  AppendU32(ArmBitSelCode, 0xdac0082cu); // rev32 x12, x1
  AppendU32(ArmBitSelCode, 0xd4000001u); // svc #0
  auto RArmBitSelV8 = Compiler.CompileRegion(
      FEXCore::GuestArch::Arm64, ArmBitSelCode.data(), ArmBitSelCode.size(), 0x110000, 0x110000);
  if (!RArmBitSelV8.Success || RArmBitSelV8.Telemetry.PostWasmBitSelectCount < 3) {
    std::fprintf(stderr, "ARM64 BitSelect/REV32 compile failed (PostWasmBitSelectCount=%u): %s\n",
                 RArmBitSelV8.Telemetry.PostWasmBitSelectCount, RArmBitSelV8.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_bitselect_rev32.wasm", RArmBitSelV8.WasmModuleBytes);

  // 26. RISC-V 64 OP_WASMBITSELECT (xor a3, a0, a1; and a3, a3, a2; xor a3, a3, a1; ecall)
  std::vector<uint8_t> RvBitSelCode;
  AppendU32(RvBitSelCode, 0x00b546b3u); // xor a3(x13), a0(x10), a1(x11)
  AppendU32(RvBitSelCode, 0x00c6f6b3u); // and a3(x13), a3(x13), a2(x12)
  AppendU32(RvBitSelCode, 0x00b6c6b3u); // xor a3(x13), a3(x13), a1(x11)
  AppendU32(RvBitSelCode, 0x00000073u); // ecall
  auto RRvBitSelV8 = Compiler.CompileRegion(
      FEXCore::GuestArch::RiscV64, RvBitSelCode.data(), RvBitSelCode.size(), 0x120000, 0x120000);
  if (!RRvBitSelV8.Success || RRvBitSelV8.Telemetry.PostWasmBitSelectCount < 1) {
    std::fprintf(stderr, "RISC-V BitSelect compile failed (PostWasmBitSelectCount=%u): %s\n",
                 RRvBitSelV8.Telemetry.PostWasmBitSelectCount, RRvBitSelV8.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_rv64_bitselect.wasm", RRvBitSelV8.WasmModuleBytes);

  // 27. ARM64 OP_WASMEXTENDALU (add x0, x1, w2, sxtw #2; sub x3, x1, w2, uxtw #3; add x4, x1, w2, uxth; svc #0)
  std::vector<uint8_t> ArmExtendAluCode;
  AppendU32(ArmExtendAluCode, 0x8b22c820u); // add x0, x1, w2, sxtw #2
  AppendU32(ArmExtendAluCode, 0xcb224c23u); // sub x3, x1, w2, uxtw #3
  AppendU32(ArmExtendAluCode, 0x8b222024u); // add x4, x1, w2, uxth #0
  AppendU32(ArmExtendAluCode, 0xd4000001u); // svc #0
  auto RArmExtAlu = Compiler.CompileRegion(
      FEXCore::GuestArch::Arm64, ArmExtendAluCode.data(), ArmExtendAluCode.size(), 0x130000, 0x130000);
  if (!RArmExtAlu.Success || RArmExtAlu.Telemetry.PostWasmExtendALUCount < 3) {
    std::fprintf(stderr, "ARM64 ExtendALU compile failed (PostWasmExtendALUCount=%u): %s\n",
                 RArmExtAlu.Telemetry.PostWasmExtendALUCount, RArmExtAlu.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_extend_alu.wasm", RArmExtAlu.WasmModuleBytes);

  // 28. RISC-V 64 Zba OP_WASMEXTENDALU (sh2add.uw a2, a1, a0; add.uw a3, a1, a0; ecall)
  std::vector<uint8_t> RvExtendAluCode;
  AppendU32(RvExtendAluCode, 0x20a5c63bu); // sh2add.uw a2(x12), a1(x11), a0(x10) -> x10 + (zext.w(x11) << 2)
  AppendU32(RvExtendAluCode, 0x08a586bbu); // add.uw a3(x13), a1(x11), a0(x10) -> x10 + zext.w(x11)
  AppendU32(RvExtendAluCode, 0x00000073u); // ecall
  auto RRvExtAlu = Compiler.CompileRegion(
      FEXCore::GuestArch::RiscV64, RvExtendAluCode.data(), RvExtendAluCode.size(), 0x140000, 0x140000);
  if (!RRvExtAlu.Success || RRvExtAlu.Telemetry.PostWasmExtendALUCount < 2) {
    std::fprintf(stderr, "RISC-V ExtendALU compile failed (PostWasmExtendALUCount=%u): %s\n",
                 RRvExtAlu.Telemetry.PostWasmExtendALUCount, RRvExtAlu.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_rv64_extend_alu.wasm", RRvExtAlu.WasmModuleBytes);

  // 29. ARM64 OP_WASMMINMAX (64-bit SMIN/UMAX + 32-bit SMAX) + AND+CBZ->TSTZ folding
  std::vector<uint8_t> ArmMinMaxCode;
  AppendU32(ArmMinMaxCode, 0xeb02003fu); // cmp x1, x2
  AppendU32(ArmMinMaxCode, 0x9a82b020u); // csel x0, x1, x2, lt (SMIN)
  AppendU32(ArmMinMaxCode, 0xeb02003fu); // cmp x1, x2
  AppendU32(ArmMinMaxCode, 0x9a828023u); // csel x3, x1, x2, hi (UMAX)
  AppendU32(ArmMinMaxCode, 0x6b02003fu); // cmp w1, w2
  AppendU32(ArmMinMaxCode, 0x1a82c024u); // csel w4, w1, w2, gt (32-bit SMAX)
  AppendU32(ArmMinMaxCode, 0x92400025u); // and x5, x1, #1
  AppendU32(ArmMinMaxCode, 0xb4000045u); // cbz x5, +8
  AppendU32(ArmMinMaxCode, 0x91019000u); // add x0, x0, #100
  AppendU32(ArmMinMaxCode, 0xd2800005u); // mov x5, #0
  AppendU32(ArmMinMaxCode, 0xd4000001u); // svc #0
  auto RArmMinMax = Compiler.CompileRegion(
      FEXCore::GuestArch::Arm64, ArmMinMaxCode.data(), ArmMinMaxCode.size(), 0x150000, 0x150000);
  if (!RArmMinMax.Success || RArmMinMax.Telemetry.PostWasmMinMaxCount < 3) {
    std::fprintf(stderr, "ARM64 MinMax compile failed (PostWasmMinMaxCount=%u): %s\n",
                 RArmMinMax.Telemetry.PostWasmMinMaxCount, RArmMinMax.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_arm64_minmax_tst.wasm", RArmMinMax.WasmModuleBytes);

  // 30. RISC-V 64 Zbb OP_WASMMINMAX (min/max/minu/maxu) + andi+beqz->TSTZ folding
  std::vector<uint8_t> RvMinMaxCode;
  AppendU32(RvMinMaxCode, 0x0ab54633u); // min a2, a0, a1
  AppendU32(RvMinMaxCode, 0x0ab566b3u); // max a3, a0, a1
  AppendU32(RvMinMaxCode, 0x0ab55733u); // minu a4, a0, a1
  AppendU32(RvMinMaxCode, 0x0ab577b3u); // maxu a5, a0, a1
  AppendU32(RvMinMaxCode, 0x00157293u); // andi t0, a0, 1
  AppendU32(RvMinMaxCode, 0x00028463u); // beqz t0, +8
  AppendU32(RvMinMaxCode, 0x06460613u); // addi a2, a2, 100
  AppendU32(RvMinMaxCode, 0x00000293u); // li t0, 0
  AppendU32(RvMinMaxCode, 0x00000073u); // ecall
  auto RRvMinMax = Compiler.CompileRegion(
      FEXCore::GuestArch::RiscV64, RvMinMaxCode.data(), RvMinMaxCode.size(), 0x160000, 0x160000);
  if (!RRvMinMax.Success || RRvMinMax.Telemetry.PostWasmMinMaxCount < 4) {
    std::fprintf(stderr, "RISC-V MinMax compile failed (PostWasmMinMaxCount=%u): %s\n",
                 RRvMinMax.Telemetry.PostWasmMinMaxCount, RRvMinMax.Error.c_str());
    return 1;
  }
  WriteFile(OutDir + "/fexir_rv64_minmax_tst.wasm", RRvMinMax.WasmModuleBytes);

  // Verify Arm64 MAdd, AddrScaleAdd, fixed-point SCVTF, AdvSIMD by-element FMLA, and StaticAOT batch compilation
  {
    std::vector<uint8_t> A64FusedCode;
    AppendU32(A64FusedCode, 0x9B010800u); // madd x0, x0, x1, x2
    AppendU32(A64FusedCode, 0x9B018800u); // msub x0, x0, x1, x2
    AppendU32(A64FusedCode, 0x8B010C00u); // add x0, x0, x1, lsl #3
    AppendU32(A64FusedCode, 0x91004000u); // add x0, x0, #16
    AppendU32(A64FusedCode, 0x1E42F9C0u); // scvtf d0, w14, #2
    AppendU32(A64FusedCode, 0x4FC11002u); // fmla v2.2d, v0.2d, v1.d[0]
    AppendU32(A64FusedCode, 0xD65F03C0u); // ret
    auto RA64Fused = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, A64FusedCode.data(), A64FusedCode.size(), 0xF8000, 0xF8000);
    if (!RA64Fused.Success) {
      std::fprintf(stderr, "Arm64 fused/FP/SIMD compile failed: %s\n", RA64Fused.Error.c_str());
      return 1;
    }

    std::vector<uint8_t> A64Callee;
    AppendU32(A64Callee, 0x91000400u); // add x0, x0, #1
    AppendU32(A64Callee, 0xD65F03C0u); // ret
    std::vector<uint8_t> A64Caller;
    AppendU32(A64Caller, 0x94000040u); // bl +0x100
    AppendU32(A64Caller, 0xD65F03C0u); // ret

    std::vector<Wafex::GuestIR::GuestRegionSpec> BatchRegions {
        {A64Caller.data(), A64Caller.size(), 0x100000, 0x100000, 64, false, false, {}},
        {A64Caller.data(), A64Caller.size(), 0x100000, 0x100004, 64, false, true, {}},
        {A64Callee.data(), A64Callee.size(), 0x100100, 0x100100, 64, false, false, {0x100004}},
    };
    auto RBatchStatic = Compiler.CompileBatchRegions(
        FEXCore::GuestArch::Arm64, BatchRegions, 16, /*EnableTailChaining=*/true,
        /*EnableDirectModuleCalls=*/true, /*StaticAOT=*/true);
    if (!RBatchStatic.Success || RBatchStatic.WasmModuleBytes.empty()) {
      std::fprintf(stderr, "StaticAOT batch compile failed: %s\n", RBatchStatic.Error.c_str());
      return 1;
    }

    // Verify Arm64 UBFX (WasmBitfieldAndShift) + ROR/EOR (WasmRotXor) + SUBS/CSEL + CSETM (-1/0)
    std::vector<uint8_t> A64BitfieldCode;
    AppendU32(A64BitfieldCode, 0xD3442C00u); // ubfx x0, x0, #4, #8 -> (x0 >> 4) & 0xff
    AppendU32(A64BitfieldCode, 0xCA811C00u); // eor x0, x0, x1, ror #7 -> WasmRotXor
    AppendU32(A64BitfieldCode, 0xEB010002u); // subs x2, x0, x1
    AppendU32(A64BitfieldCode, 0xDA9F03E3u); // csetm x3, eq (all-ones / 0)
    AppendU32(A64BitfieldCode, 0x9A810040u); // csel x0, x2, x1, eq
    AppendU32(A64BitfieldCode, 0xD65F03C0u); // ret
    auto RA64Bitfield = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, A64BitfieldCode.data(), A64BitfieldCode.size(), 0xF9000, 0xF9000);
    if (!RA64Bitfield.Success) {
      std::fprintf(stderr, "Arm64 bitfield/rotxor/subs-csel compile failed: %s\n", RA64Bitfield.Error.c_str());
      return 1;
    }

    // Verify x86_64 unified GuestIRCompiler StaticAOT batch compilation
    const std::vector<uint8_t> X64Code {
        0x48, 0x83, 0xC7, 0x05, // add rdi, 5
        0x48, 0x89, 0xF8,       // mov rax, rdi
        0xC3                    // ret
    };
    std::vector<Wafex::GuestIR::GuestRegionSpec> X64Regions {
        {X64Code.data(), X64Code.size(), 0x2100000, 0x2100000, 64, false, false, {}},
    };
    auto RX64 = Compiler.CompileBatchRegions(
        FEXCore::GuestArch::X86_64, X64Regions, 16, /*EnableTailChaining=*/true,
        /*EnableDirectModuleCalls=*/true, /*StaticAOT=*/true);
    if (!RX64.Success || RX64.WasmModuleBytes.empty()) {
      std::fprintf(stderr, "x86_64 StaticAOT batch compile failed: %s\n", RX64.Error.c_str());
      return 1;
    }

    // x86_64 inline getpid (mov eax, 39; syscall; ret) in StaticAOT batch
    static const uint8_t X64Getpid[] = {
        0xb8, 0x27, 0x00, 0x00, 0x00, // mov eax, 39
        0x0f, 0x05,                   // syscall
        0xc3,                         // ret
    };
    const Wafex::GuestIR::GuestRegionSpec X64GetpidSpec{
        X64Getpid, sizeof(X64Getpid), 0x2010000ULL, 0x2010000ULL, 32, false};
    const auto RGetpid = Compiler.CompileBatchRegions(
        FEXCore::GuestArch::X86_64, std::span<const Wafex::GuestIR::GuestRegionSpec>(&X64GetpidSpec, 1),
        1024, true, false, true);
    CHECK(RGetpid.Success && !RGetpid.WasmModuleBytes.empty());
  }

  // Verify OP_WASMSHIFTALU on Arm64 (eor x0, x1, x2, lsl #3; sub x0, x0, x3, lsr #2; ret)
  // and RV64 (slli t0, a1, 3; xor a0, a0, t0; ret)
  {
    static const uint32_t Arm64ShiftAlu[] = {
        0xca020c20U, // eor x0, x1, x2, lsl #3
        0xcb430800U, // sub x0, x0, x3, lsr #2
        0xd65f03c0U, // ret
    };
    const auto RArmShift = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, reinterpret_cast<const uint8_t*>(Arm64ShiftAlu),
        sizeof(Arm64ShiftAlu), 0x400000ULL, 0x400000ULL, 16, false, 1024, true);
    CHECK(RArmShift.Success && !RArmShift.WasmModuleBytes.empty());

    static const uint32_t Rv64ShiftAlu[] = {
        0x00359293U, // slli t0, a1, 3
        0x00554533U, // xor a0, a0, t0
        0x00008067U, // ret
    };
    const auto RRvShift = Compiler.CompileRegion(
        FEXCore::GuestArch::RiscV64, reinterpret_cast<const uint8_t*>(Rv64ShiftAlu),
        sizeof(Rv64ShiftAlu), 0x400000ULL, 0x400000ULL, 16, false, 1024, true);
    CHECK(RRvShift.Success && !RRvShift.WasmModuleBytes.empty());

    static const uint32_t Arm64VecFma[] = {
        0x4e22cc20U, // fmla v0.4s, v1.4s, v2.4s
        0x4ee2cc20U, // fmls v0.2d, v1.2d, v2.2d
        0xd65f03c0U, // ret
    };
    const auto RArmVecFma = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, reinterpret_cast<const uint8_t*>(Arm64VecFma),
        sizeof(Arm64VecFma), 0x400000ULL, 0x400000ULL, 16, false, 1024, true);
    CHECK(RArmVecFma.Success && !RArmVecFma.WasmModuleBytes.empty());

    // Verify OP_WASMBITSELECT fusion on Arm64 (and x0, x1, x3; bic x4, x2, x3; orr x0, x0, x4; mov x4, #0; ret)
    static const uint32_t Arm64BitSelect[] = {
        0x8a030020U, // and x0, x1, x3
        0x8a230044U, // bic x4, x2, x3
        0xaa040000U, // orr x0, x0, x4
        0xd2800004U, // mov x4, #0
        0xd65f03c0U, // ret
    };
    const auto RArmBitSel = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, reinterpret_cast<const uint8_t*>(Arm64BitSelect),
        sizeof(Arm64BitSelect), 0x400000ULL, 0x400000ULL, 16, false, 1024, true);
    CHECK(RArmBitSel.Success && !RArmBitSel.WasmModuleBytes.empty());
    CHECK(RArmBitSel.Telemetry.PostWasmBitSelectCount >= 1);
  }

  // Verify FEX-wasm Guest Linux syscall tables across all 4 architectures
  CHECK(std::strcmp(FEX::HLE::LookupGuestSyscallName(FEXCore::GuestArch::Arm64, 172), "getpid") == 0);
  CHECK(std::strcmp(FEX::HLE::LookupGuestSyscallName(FEXCore::GuestArch::Arm64, 93), "exit") == 0);
  CHECK(std::strcmp(FEX::HLE::LookupGuestSyscallName(FEXCore::GuestArch::Arm32, 20), "getpid") == 0);
  CHECK(std::strcmp(FEX::HLE::LookupGuestSyscallName(FEXCore::GuestArch::Arm32, 248), "exit_group") == 0);
  CHECK(std::strcmp(FEX::HLE::LookupGuestSyscallName(FEXCore::GuestArch::RiscV64, 172), "getpid") == 0);
  CHECK(std::strcmp(FEX::HLE::LookupGuestSyscallName(FEXCore::GuestArch::RiscV64, 259), "riscv_flush_icache") == 0);
  CHECK(std::strcmp(FEX::HLE::LookupGuestSyscallName(FEXCore::GuestArch::RiscV32, 403), "clock_gettime64") == 0);
  CHECK(std::strcmp(FEX::HLE::LookupGuestSyscallName(FEXCore::GuestArch::RiscV32, 222), "mmap2") == 0);

  // Verify Guest -> x64 / x32 syscall number translation
  for (auto Arch : {FEXCore::GuestArch::Arm64, FEXCore::GuestArch::RiscV64}) {
    CHECK(FEX::HLE::TranslateGuestSyscallToX64(Arch, 51) == 161); // chroot
    CHECK(FEX::HLE::TranslateGuestSyscallToX64(Arch, 97) == 272); // unshare
  }
  CHECK(FEX::HLE::TranslateGuestSyscallToX64(FEXCore::GuestArch::Arm64, 172) == 39);    // getpid
  CHECK(FEX::HLE::TranslateGuestSyscallToX64(FEXCore::GuestArch::Arm64, 93) == 60);     // exit
  CHECK(FEX::HLE::TranslateGuestSyscallToX64(FEXCore::GuestArch::Arm64, 64) == 1);      // write
  CHECK(FEX::HLE::TranslateGuestSyscallToX64(FEXCore::GuestArch::RiscV64, 172) == 39);  // getpid
  CHECK(FEX::HLE::TranslateGuestSyscallToX64(FEXCore::GuestArch::RiscV64, 64) == 1);    // write
  CHECK(FEX::HLE::TranslateGuestSyscallToX32(FEXCore::GuestArch::Arm32, 20) == 20);     // getpid
  CHECK(FEX::HLE::TranslateGuestSyscallToX32(FEXCore::GuestArch::Arm32, 248) == 252);   // exit_group
  CHECK(FEX::HLE::TranslateGuestSyscallToX32(FEXCore::GuestArch::RiscV32, 64) == 4);    // write

  // Verify Frontends/X86 bridge, GuestState offsets, and FEX::HLE::Guest::* namespaces
  static_assert(FEXCore::Frontend::GuestArchUsesNativeX86Frontend(FEXCore::GuestArch::X86_64));
  static_assert(FEXCore::Frontend::GuestArchUsesNativeX86Frontend(FEXCore::GuestArch::X86_32));
  static_assert(!FEXCore::Frontend::GuestArchUsesNativeX86Frontend(FEXCore::GuestArch::Arm64));
  static_assert(!FEXCore::Frontend::GuestArchUsesNativeX86Frontend(FEXCore::GuestArch::Arm32));
  static_assert(!FEXCore::Frontend::GuestArchUsesNativeX86Frontend(FEXCore::GuestArch::RiscV64));
  static_assert(!FEXCore::Frontend::GuestArchUsesNativeX86Frontend(FEXCore::GuestArch::RiscV32));
  static_assert(!FEXCore::Frontend::GuestArchUsesNativeX86Frontend(FEXCore::GuestArch::Unknown));
  CHECK(FEXCore::Frontend::X86::IsNativeX86FrontendLinked());
  static_assert(FEXCore::Frontend::CPUStateOffsets::RIP == offsetof(FEXCore::Core::CPUState, rip));
  CHECK(std::strcmp(FEX::HLE::Guest::Arm64::LookupSyscallName(93), "exit") == 0);
  CHECK(std::strcmp(FEX::HLE::Guest::Arm32::LookupSyscallName(20), "getpid") == 0);
  CHECK(std::strcmp(FEX::HLE::Guest::RiscV64::LookupSyscallName(64), "write") == 0);
  CHECK(std::strcmp(FEX::HLE::Guest::RiscV32::LookupSyscallName(64), "write") == 0);

  // Verify ELFContainer multi-architecture classification
  using ELFT = ELFLoader::ELFContainer::ELFType;
  static_assert(ELFLoader::ELFContainer::IsSupportedELFType(ELFT::TYPE_X86_64));
  static_assert(ELFLoader::ELFContainer::IsSupportedELFType(ELFT::TYPE_ARM64));
  static_assert(ELFLoader::ELFContainer::IsSupportedELFType(ELFT::TYPE_ARM32));
  static_assert(ELFLoader::ELFContainer::IsSupportedELFType(ELFT::TYPE_RISCV64));
  static_assert(ELFLoader::ELFContainer::IsSupportedELFType(ELFT::TYPE_RISCV32));
  static_assert(!ELFLoader::ELFContainer::IsSupportedELFType(ELFT::TYPE_OTHER_ELF));
  static_assert(ELFLoader::ELFContainer::Is64BitELFType(ELFT::TYPE_ARM64));
  static_assert(ELFLoader::ELFContainer::Is64BitELFType(ELFT::TYPE_RISCV64));
  static_assert(ELFLoader::ELFContainer::Is32BitELFType(ELFT::TYPE_ARM32));
  static_assert(ELFLoader::ELFContainer::Is32BitELFType(ELFT::TYPE_RISCV32));

  // 31. OP_WASMABS across ARM64, RISC-V 64, and x86_64
  {
    std::vector<uint8_t> ArmAbsCode;
    AppendU32(ArmAbsCode, 0xF100003Fu); // cmp x1, #0
    AppendU32(ArmAbsCode, 0xDA81A420u); // cneg x0, x1, lt
    AppendU32(ArmAbsCode, 0x7100005Fu); // cmp w2, #0
    AppendU32(ArmAbsCode, 0x5A82A443u); // cneg w3, w2, lt
    AppendU32(ArmAbsCode, 0xD4000001u); // svc #0
    auto RArmAbs = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, ArmAbsCode.data(), ArmAbsCode.size(), 0x160000, 0x160000);
    CHECK(RArmAbs.Success && !RArmAbs.WasmModuleBytes.empty());
    CHECK(RArmAbs.Telemetry.PostWasmAbsCount >= 2);
    WriteFile(OutDir + "/fexir_arm64_abs.wasm", RArmAbs.WasmModuleBytes);

    std::vector<uint8_t> RvAbsCode;
    AppendU32(RvAbsCode, 0x43F55593u); // srai x11, x10, 63
    AppendU32(RvAbsCode, 0x00B54633u); // xor  x12, x10, x11
    AppendU32(RvAbsCode, 0x40B60633u); // sub  x12, x12, x11
    AppendU32(RvAbsCode, 0x41F6D71Bu); // sraiw x14, x13, 31
    AppendU32(RvAbsCode, 0x00E6C7B3u); // xor  x15, x13, x14
    AppendU32(RvAbsCode, 0x40E787BBu); // subw x15, x15, x14
    AppendU32(RvAbsCode, 0x00000073u); // ecall
    auto RRvAbs = Compiler.CompileRegion(
        FEXCore::GuestArch::RiscV64, RvAbsCode.data(), RvAbsCode.size(), 0x161000, 0x161000);
    CHECK(RRvAbs.Success && !RRvAbs.WasmModuleBytes.empty());
    CHECK(RRvAbs.Telemetry.PostWasmAbsCount >= 1);
    WriteFile(OutDir + "/fexir_rv64_abs.wasm", RRvAbs.WasmModuleBytes);

    const uint8_t X86AbsCode[] = {
      0x89, 0xF8,                   // mov eax, edi
      0x99,                         // cdq
      0x31, 0xD0,                   // xor eax, edx
      0x29, 0xD0,                   // sub eax, edx
      0x48, 0x89, 0xF1,             // mov rcx, rsi
      0x48, 0xF7, 0xD9,             // neg rcx
      0x48, 0x83, 0xFE, 0x00,       // cmp rsi, 0
      0x48, 0x0F, 0x4D, 0xCE,       // cmovge rcx, rsi
      0x48, 0x89, 0xCE,             // mov rsi, rcx
      0x0F, 0x05,                   // syscall
    };
    auto RX86Abs = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X86AbsCode, sizeof(X86AbsCode), 0x162000, 0x162000);
    CHECK(RX86Abs.Success && !RX86Abs.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_64_abs.wasm", RX86Abs.WasmModuleBytes);
  }

  // 32. OP_WASMTHREEWAYCMP + Relaxed SIMD FMA
  {
    std::vector<uint8_t> ThreeWayCode;
    AppendU32(ThreeWayCode, 0x6B02003Fu); // cmp w1, w2
    AppendU32(ThreeWayCode, 0x1A9FD7E3u); // cset w3, gt
    AppendU32(ThreeWayCode, 0x1A9FA7E0u); // cset w0, lt
    AppendU32(ThreeWayCode, 0x4B000060u); // sub w0, w3, w0
    AppendU32(ThreeWayCode, 0xEB05009Fu); // cmp x4, x5
    AppendU32(ThreeWayCode, 0x9A9F97E6u); // cset x6, hi
    AppendU32(ThreeWayCode, 0x9A9F27E7u); // cset x7, lo
    AppendU32(ThreeWayCode, 0xCB0700C8u); // sub x8, x6, x7
    AppendU32(ThreeWayCode, 0xD4000001u); // svc #0
    auto RThreeWay = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, ThreeWayCode.data(), ThreeWayCode.size(), 0x163000, 0x163000);
    CHECK(RThreeWay.Success && !RThreeWay.WasmModuleBytes.empty());
    CHECK(RThreeWay.Telemetry.PostWasmThreeWayCmpCount >= 2);
    WriteFile(OutDir + "/fexir_arm64_threeway.wasm", RThreeWay.WasmModuleBytes);

    std::vector<uint8_t> FmaCode;
    AppendU32(FmaCode, 0x4E62CC20u); // fmla v0.2d, v1.2d, v2.2d
    AppendU32(FmaCode, 0x4E25CC83u); // fmla v3.4s, v4.4s, v5.4s
    AppendU32(FmaCode, 0x4EE8CCE6u); // fmls v6.2d, v7.2d, v8.2d
    AppendU32(FmaCode, 0x4EABCD49u); // fmls v9.4s, v10.4s, v11.4s
    AppendU32(FmaCode, 0xD4000001u); // svc #0
    auto RFma = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, FmaCode.data(), FmaCode.size(), 0x164000, 0x164000);
    CHECK(RFma.Success && !RFma.WasmModuleBytes.empty());
    auto ContainsBytes = [](const std::vector<uint8_t>& Hay, const std::array<uint8_t, 3>& Needle) {
      return std::search(Hay.begin(), Hay.end(), Needle.begin(), Needle.end()) != Hay.end();
    };
    WriteFile(OutDir + "/fexir_arm64_relaxed_fma.wasm", RFma.WasmModuleBytes);
    CHECK(ContainsBytes(RFma.WasmModuleBytes, {0xFD, 0x87, 0x02})); // f64x2.relaxed_madd
    CHECK(ContainsBytes(RFma.WasmModuleBytes, {0xFD, 0x85, 0x02})); // f32x4.relaxed_madd
    CHECK(ContainsBytes(RFma.WasmModuleBytes, {0xFD, 0x88, 0x02})); // f64x2.relaxed_nmadd
    CHECK(ContainsBytes(RFma.WasmModuleBytes, {0xFD, 0x86, 0x02})); // f32x4.relaxed_nmadd

    // 33. OP_WASMXORMUL across ARM64 / RISC-V 64 / x86_64
    // ARM64: eor x0, x1, x2; mul x0, x0, x3; eor w4, w5, w6; mul w4, w4, w7; svc #0
    std::vector<uint8_t> A64XorMul;
    AppendU32(A64XorMul, 0xCA020020u); // eor x0, x1, x2
    AppendU32(A64XorMul, 0x9B037C00u); // mul x0, x0, x3
    AppendU32(A64XorMul, 0x4A0600A4u); // eor w4, w5, w6
    AppendU32(A64XorMul, 0x1B077C84u); // mul w4, w4, w7
    AppendU32(A64XorMul, 0xD4000001u); // svc #0
    auto RA64XorMul = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, A64XorMul.data(), A64XorMul.size(), 0x165000, 0x165000);
    CHECK(RA64XorMul.Success && !RA64XorMul.WasmModuleBytes.empty());
    CHECK(RA64XorMul.Telemetry.PostWasmXorMulCount >= 2);
    WriteFile(OutDir + "/fexir_arm64_xormul.wasm", RA64XorMul.WasmModuleBytes);

    // RISC-V 64: xor a0, a1, a2; mul a0, a0, a3; ecall
    std::vector<uint8_t> RvXorMul;
    AppendU32(RvXorMul, 0x00C5C533u); // xor a0, a1, a2
    AppendU32(RvXorMul, 0x02D50533u); // mul a0, a0, a3
    AppendU32(RvXorMul, 0x00000073u); // ecall
    auto RRvXorMul = Compiler.CompileRegion(
        FEXCore::GuestArch::RiscV64, RvXorMul.data(), RvXorMul.size(), 0x166000, 0x166000);
    CHECK(RRvXorMul.Success && !RRvXorMul.WasmModuleBytes.empty());
    CHECK(RRvXorMul.Telemetry.PostWasmXorMulCount >= 1);
    WriteFile(OutDir + "/fexir_rv64_xormul.wasm", RRvXorMul.WasmModuleBytes);

    // x86_64: xor rax, rsi; imul rax, rdx; syscall
    const std::vector<uint8_t> X64XorMul = {
        0x48, 0x31, 0xF0, // xor rax, rsi
        0x48, 0x0F, 0xAF, 0xC2, // imul rax, rdx
        0x0F, 0x05, // syscall
    };
    auto RX64XorMul = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X64XorMul.data(), X64XorMul.size(), 0x2230000, 0x2230000);
    CHECK(RX64XorMul.Success && !RX64XorMul.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_64_xormul.wasm", RX64XorMul.WasmModuleBytes);

    // 34. CondJump(OP_WASMTHREEWAYCMP, 0) folding + RISC-V 64 in-region leaf JAL/RET
    // ARM64: cmp w1, w2; cset w3, gt; cset w0, lt; sub w0, w3, w0; cmp w0, #0; b.gt +8; mov w0, #10; svc #0; mov w0, #20; svc #0
    std::vector<uint8_t> A64FoldTW;
    AppendU32(A64FoldTW, 0x6B02003Fu); // cmp w1, w2
    AppendU32(A64FoldTW, 0x1A9FD7E3u); // cset w3, gt
    AppendU32(A64FoldTW, 0x1A9FA7E0u); // cset w0, lt
    AppendU32(A64FoldTW, 0x4B000060u); // sub w0, w3, w0
    AppendU32(A64FoldTW, 0x7100001Fu); // cmp w0, #0
    AppendU32(A64FoldTW, 0x5400006Cu); // b.gt +12 (PC+12 -> mov w0, #20)
    AppendU32(A64FoldTW, 0x52800140u); // mov w0, #10
    AppendU32(A64FoldTW, 0xD4000001u); // svc #0
    AppendU32(A64FoldTW, 0x52800280u); // mov w0, #20
    AppendU32(A64FoldTW, 0xD4000001u); // svc #0
    auto RFoldTW = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, A64FoldTW.data(), A64FoldTW.size(), 0x167000, 0x167000);
    CHECK(RFoldTW.Success && !RFoldTW.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_arm64_fold_threeway.wasm", RFoldTW.WasmModuleBytes);

    // RISC-V 64 self-recursive JAL ra, EntryPC + RET (wrapped by driver: jal ra, +8; ecall; rec: beqz a0, +16; addi sp,-16; sd ra,0(sp); addi a0,a0,-1; jal ra, rec; ld ra,0(sp); addi sp,16; addi a0,a0,1; ret)
    // Simpler: test direct leaf JAL in-region where EntryPC is rec:
    // 0x168000: beqz a0, +24 (base); addi sp, sp, -16; sd ra, 0(sp); addi a0, a0, -1; jal ra, -16 (0x168000); ld ra, 0(sp); addi sp, sp, 16; addi a0, a0, 1; ret; base: li a0, 10; ret
    // Wait: top-level caller at 0x168000: bnez a1, +12 (skip); jal ra, +12 (rec); ecall; rec(a1=0): ...
    // Simplest: 0x168000: addi a0, a0, -1; blt zero, a0, +8; ecall; jal ra, -12 (0x168000); addi a0, a0, 10; ret
    // When a0=2: 0x168000 -> a0=1 (>0) -> +8 (0x16800c: jal ra, 0x168000) -> a0=0 (<=0) -> ecall (exitReason=1, a0=0)!
    std::vector<uint8_t> RvLeafCall;
    AppendU32(RvLeafCall, 0xFFF50513u); // addi a0, a0, -1
    AppendU32(RvLeafCall, 0x00A04463u); // blt zero, a0, +8 (0x16800c)
    AppendU32(RvLeafCall, 0x00000073u); // ecall
    AppendU32(RvLeafCall, 0xFF5FF0EFu); // jal ra, -12 (0x168000)
    AppendU32(RvLeafCall, 0x00A50513u); // addi a0, a0, 10
    AppendU32(RvLeafCall, 0x00008067u); // ret
    auto RRvLeaf = Compiler.CompileRegion(
        FEXCore::GuestArch::RiscV64, RvLeafCall.data(), RvLeafCall.size(), 0x168000, 0x168000);
    CHECK(RRvLeaf.Success && !RRvLeaf.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_rv64_leaf_jal.wasm", RRvLeaf.WasmModuleBytes);

    // 35. OP_WASMMASKALU across ARM64 / RISC-V 64 / x86_64 + FoldSubWithFlagsBranch (SUBS + B.LT)
    // ARM64: and w0, w1, #0xff; add w0, w0, w2; svc #0
    std::vector<uint8_t> A64MaskAlu;
    AppendU32(A64MaskAlu, 0x12001C20u); // and w0, w1, #0xff
    AppendU32(A64MaskAlu, 0x0B020000u); // add w0, w0, w2
    AppendU32(A64MaskAlu, 0xD4000001u); // svc #0
    auto RA64MaskAlu = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, A64MaskAlu.data(), A64MaskAlu.size(), 0x169000, 0x169000);
    CHECK(RA64MaskAlu.Success && !RA64MaskAlu.WasmModuleBytes.empty());
    CHECK(RA64MaskAlu.Telemetry.PostWasmMaskALUCount >= 1);
    WriteFile(OutDir + "/fexir_arm64_maskalu.wasm", RA64MaskAlu.WasmModuleBytes);

    // RISC-V 64: andi a0, a1, 0xff; xor a0, a0, a2; ecall
    std::vector<uint8_t> RvMaskAlu;
    AppendU32(RvMaskAlu, 0x0FF5F513u); // andi a0, a1, 0xff
    AppendU32(RvMaskAlu, 0x00C54533u); // xor a0, a0, a2
    AppendU32(RvMaskAlu, 0x00000073u); // ecall
    auto RRvMaskAlu = Compiler.CompileRegion(
        FEXCore::GuestArch::RiscV64, RvMaskAlu.data(), RvMaskAlu.size(), 0x16A000, 0x16A000);
    CHECK(RRvMaskAlu.Success && !RRvMaskAlu.WasmModuleBytes.empty());
    CHECK(RRvMaskAlu.Telemetry.PostWasmMaskALUCount >= 1);
    WriteFile(OutDir + "/fexir_rv64_maskalu.wasm", RRvMaskAlu.WasmModuleBytes);

    // x86_64: and eax, 0xff; add eax, esi; syscall
    const std::vector<uint8_t> X64MaskAlu = {
        0x25, 0xFF, 0x00, 0x00, 0x00, // and eax, 0xff
        0x01, 0xF0,                   // add eax, esi
        0x0F, 0x05,                   // syscall
    };
    auto RX64MaskAlu = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X64MaskAlu.data(), X64MaskAlu.size(), 0x2240000, 0x2240000);
    CHECK(RX64MaskAlu.Success && !RX64MaskAlu.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_64_maskalu.wasm", RX64MaskAlu.WasmModuleBytes);

    // ARM64: subs w0, w1, w2; b.lt +8; mov w3, #1; svc #0; mov w3, #2; svc #0
    std::vector<uint8_t> A64SubCmp;
    AppendU32(A64SubCmp, 0x6B020020u); // subs w0, w1, w2
    AppendU32(A64SubCmp, 0x5400006Bu); // b.lt +12 (PC+12 -> mov w3, #2)
    AppendU32(A64SubCmp, 0x52800023u); // mov w3, #1
    AppendU32(A64SubCmp, 0xD4000001u); // svc #0
    AppendU32(A64SubCmp, 0x52800043u); // mov w3, #2
    AppendU32(A64SubCmp, 0xD4000001u); // svc #0
    auto RA64SubCmp = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, A64SubCmp.data(), A64SubCmp.size(), 0x16B000, 0x16B000);
    CHECK(RA64SubCmp.Success && !RA64SubCmp.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_arm64_subflags_cmp.wasm", RA64SubCmp.WasmModuleBytes);

    // 36. DirectFlatGuestMemory memarg.offset folding across ARM64 (LDP/STP + LDR/STR) / RISC-V 64 / x86_64
    std::vector<uint8_t> A64MemDisp;
    AppendU32(A64MemDisp, 0xA9010801u); // stp x1, x2, [x0, #16]
    AppendU32(A64MemDisp, 0xA9411003u); // ldp x3, x4, [x0, #16]
    AppendU32(A64MemDisp, 0xB9400805u); // ldr w5, [x0, #8]
    AppendU32(A64MemDisp, 0xB9000C05u); // str w5, [x0, #12]
    AppendU32(A64MemDisp, 0xD4000001u); // svc #0
    auto RA64MemDisp = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, A64MemDisp.data(), A64MemDisp.size(), 0x16C000, 0x16C000);
    CHECK(RA64MemDisp.Success && !RA64MemDisp.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_arm64_memdisp.wasm", RA64MemDisp.WasmModuleBytes);

    std::vector<uint8_t> RvMemDisp;
    AppendU32(RvMemDisp, 0x00B53823u); // sd a1, 16(a0)
    AppendU32(RvMemDisp, 0x01053603u); // ld a2, 16(a0)
    AppendU32(RvMemDisp, 0x00852683u); // lw a3, 8(a0)
    AppendU32(RvMemDisp, 0x00D52623u); // sw a3, 12(a0)
    AppendU32(RvMemDisp, 0x00000073u); // ecall
    auto RRvMemDisp = Compiler.CompileRegion(
        FEXCore::GuestArch::RiscV64, RvMemDisp.data(), RvMemDisp.size(), 0x16D000, 0x16D000);
    CHECK(RRvMemDisp.Success && !RRvMemDisp.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_rv64_memdisp.wasm", RRvMemDisp.WasmModuleBytes);

    const std::vector<uint8_t> X64MemDisp = {
        0x48, 0x89, 0x77, 0x10, // mov [rdi+16], rsi
        0x48, 0x8B, 0x47, 0x10, // mov rax, [rdi+16]
        0x8B, 0x4F, 0x08,       // mov ecx, [rdi+8]
        0x89, 0x4F, 0x0C,       // mov [rdi+12], ecx
        0x0F, 0x05,             // syscall
    };
    auto RX64MemDisp = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X64MemDisp.data(), X64MemDisp.size(), 0x2250000, 0x2250000);
    CHECK(RX64MemDisp.Success && !RX64MemDisp.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_64_memdisp.wasm", RX64MemDisp.WasmModuleBytes);

    // 37. VectorOps memarg.offset folding + IR Address-Add folding into LoadMem Offset
    // ARM64: ldr q0, [x0, #16]; str q0, [x0, #32]; svc #0
    std::vector<uint8_t> A64VecMemDisp;
    AppendU32(A64VecMemDisp, 0x3DC00400u); // ldr q0, [x0, #16]
    AppendU32(A64VecMemDisp, 0x3D800800u); // str q0, [x0, #32]
    AppendU32(A64VecMemDisp, 0xD4000001u); // svc #0
    auto RA64VecMemDisp = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, A64VecMemDisp.data(), A64VecMemDisp.size(), 0x16E000, 0x16E000);
    CHECK(RA64VecMemDisp.Success && !RA64VecMemDisp.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_arm64_vecmemdisp.wasm", RA64VecMemDisp.WasmModuleBytes);

    // x86_64: lea rdx, [rdi+16]; mov rax, [rdx]; syscall (folds Add(rdi, 16) -> LoadMem Offset)
    const std::vector<uint8_t> X64AddMemDisp = {
        0x48, 0x8D, 0x57, 0x10, // lea rdx, [rdi+16]
        0x48, 0x8B, 0x02,       // mov rax, [rdx]
        0x0F, 0x05,             // syscall
    };
    auto RX64AddMemDisp = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X64AddMemDisp.data(), X64AddMemDisp.size(), 0x2260000, 0x2260000);
    CHECK(RX64AddMemDisp.Success && !RX64AddMemDisp.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_64_addmemdisp.wasm", RX64AddMemDisp.WasmModuleBytes);

    // 38. Inverted CondJump opcode fusion + ScalarFloatOps DirectFPR1 scalar-width path
    // ARM64: cbz w0, +8; add x0, x0, #1; svc #0; scvtf s0, x0; fmul s0, s0, s1; svc #0
    std::vector<uint8_t> A64CondScalar;
    AppendU32(A64CondScalar, 0x34000040u); // cbz w0, #8 -> 0x16F008
    AppendU32(A64CondScalar, 0x91000400u); // add x0, x0, #1
    AppendU32(A64CondScalar, 0x9E220000u); // scvtf s0, w0
    AppendU32(A64CondScalar, 0x1E210800u); // fmul s0, s0, s1
    AppendU32(A64CondScalar, 0xD4000001u); // svc #0
    auto RA64CondScalar = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, A64CondScalar.data(), A64CondScalar.size(), 0x16F000, 0x16F000);
    CHECK(RA64CondScalar.Success && !RA64CondScalar.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_arm64_cond_scalar.wasm", RA64CondScalar.WasmModuleBytes);

    // 39. Pre-RA OP_CONSTANT->OP_INLINECONSTANT, EmitCompareOperand i32, & PostRA DirectFPR1
    std::vector<uint8_t> A64InlineConst;
    AppendU32(A64InlineConst, 0x7100041Fu); // cmp w0, #1
    AppendU32(A64InlineConst, 0x54000080u); // b.eq +16
    AppendU32(A64InlineConst, 0x51000400u); // sub w0, w0, #1
    AppendU32(A64InlineConst, 0x9E220000u); // scvtf s0, w0
    AppendU32(A64InlineConst, 0x1E210800u); // fmul s0, s0, s1
    AppendU32(A64InlineConst, 0xD4000001u); // svc #0
    auto RA64InlineConst = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, A64InlineConst.data(), A64InlineConst.size(), 0x170000, 0x170000);
    CHECK(RA64InlineConst.Success && !RA64InlineConst.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_arm64_inlineconst.wasm", RA64InlineConst.WasmModuleBytes);

    std::vector<uint8_t> RvInlineConst;
    AppendU32(RvInlineConst, 0xFF050513u); // addi a0, a0, -16
    AppendU32(RvInlineConst, 0x0FF57513u); // andi a0, a0, 255
    AppendU32(RvInlineConst, 0x00000073u); // ecall
    auto RRvInlineConst = Compiler.CompileRegion(
        FEXCore::GuestArch::RiscV64, RvInlineConst.data(), RvInlineConst.size(), 0x171000, 0x171000);
    CHECK(RRvInlineConst.Success && !RRvInlineConst.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_rv64_inlineconst.wasm", RRvInlineConst.WasmModuleBytes);

    const std::vector<uint8_t> X64InlineConst = {
        0x48, 0x83, 0xC7, 0x10, // add rdi, 16
        0x48, 0x83, 0xEF, 0x08, // sub rdi, 8
        0x83, 0xFF, 0x01,       // cmp edi, 1
        0x0F, 0x05,             // syscall
    };
    auto RX64InlineConst = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X64InlineConst.data(), X64InlineConst.size(), 0x2270000, 0x2270000);
    CHECK(RX64InlineConst.Success && !RX64InlineConst.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_64_inlineconst.wasm", RX64InlineConst.WasmModuleBytes);

    // 40. OP_NZCVSELECT constant inlining + dead OP_LOADNZCV elimination
    std::vector<uint8_t> A64CmpCset;
    AppendU32(A64CmpCset, 0x6B00005Fu); // cmp w2, w0
    AppendU32(A64CmpCset, 0x1A9FD7E1u); // cset w1, gt
    AppendU32(A64CmpCset, 0x1A9FA7E0u); // cset w0, lt
    AppendU32(A64CmpCset, 0x4B000020u); // sub w0, w1, w0
    AppendU32(A64CmpCset, 0xD4000001u); // svc #0
    auto RA64CmpCset = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, A64CmpCset.data(), A64CmpCset.size(), 0x172000, 0x172000);
    CHECK(RA64CmpCset.Success && !RA64CmpCset.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_arm64_cmp_cset.wasm", RA64CmpCset.WasmModuleBytes);

    std::vector<uint8_t> RvSltSub;
    AppendU32(RvSltSub, 0x00B52633u); // slt a2, a0, a1
    AppendU32(RvSltSub, 0x00A5A533u); // slt a0, a1, a0
    AppendU32(RvSltSub, 0x40C50533u); // sub a0, a0, a2
    AppendU32(RvSltSub, 0x00000073u); // ecall
    auto RRvSltSub = Compiler.CompileRegion(
        FEXCore::GuestArch::RiscV64, RvSltSub.data(), RvSltSub.size(), 0x173000, 0x173000);
    CHECK(RRvSltSub.Success && !RRvSltSub.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_rv64_sltsub.wasm", RRvSltSub.WasmModuleBytes);

    const std::vector<uint8_t> X64Cmov = {
        0x39, 0xF7,             // cmp edi, esi
        0xB8, 0x01, 0x00, 0x00, 0x00, // mov eax, 1
        0xBA, 0x00, 0x00, 0x00, 0x00, // mov edx, 0
        0x0F, 0x4F, 0xC2,       // cmovg eax, edx
        0x0F, 0x05,             // syscall
    };
    auto RX64Cmov = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X64Cmov.data(), X64Cmov.size(), 0x2280000, 0x2280000);
    CHECK(RX64Cmov.Success && !RX64Cmov.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_64_cmov.wasm", RX64Cmov.WasmModuleBytes);

    // 41. Deferred OP_ADDNZCV (cmn; b.hi) and live-result OP_ADDWITHFLAGS (subs w4, w4, #1; b.ne)
    std::vector<uint8_t> ArmCmnBhi;
    AppendU32(ArmCmnBhi, 0xB140041Fu); // cmn x0, #0x1000
    AppendU32(ArmCmnBhi, 0x54000068u); // b.hi +12 (to mov x1, #2)
    AppendU32(ArmCmnBhi, 0xD2800021u); // mov x1, #1
    AppendU32(ArmCmnBhi, 0xD4000001u); // svc #0
    AppendU32(ArmCmnBhi, 0xD2800041u); // mov x1, #2
    AppendU32(ArmCmnBhi, 0xD4000001u); // svc #0
    auto RArmCmnBhi = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, ArmCmnBhi.data(), ArmCmnBhi.size(), 0x174000, 0x174000);
    CHECK(RArmCmnBhi.Success && !RArmCmnBhi.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_arm64_cmn_bhi.wasm", RArmCmnBhi.WasmModuleBytes);

    std::vector<uint8_t> ArmSubsLoop;
    AppendU32(ArmSubsLoop, 0x71000484u); // subs w4, w4, #1
    AppendU32(ArmSubsLoop, 0x54FFFFE1u); // b.ne -4
    AppendU32(ArmSubsLoop, 0xAA0403E0u); // mov x0, x4
    AppendU32(ArmSubsLoop, 0xD4000001u); // svc #0
    auto RArmSubsLoop = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, ArmSubsLoop.data(), ArmSubsLoop.size(), 0x175000, 0x175000);
    CHECK(RArmSubsLoop.Success && !RArmSubsLoop.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_arm64_subs_loop.wasm", RArmSubsLoop.WasmModuleBytes);

    // 42. Exact Temp-GPR Liveness & 3-Way Local-Copy Elimination (ExtGPR x19 = ExtGPR[3])
    std::vector<uint8_t> ArmExtGprFnv;
    AppendU32(ArmExtGprFnv, 0xCA000273u); // eor x19, x19, x0
    AppendU32(ArmExtGprFnv, 0x9B017E73u); // mul x19, x19, x1
    AppendU32(ArmExtGprFnv, 0xF1000442u); // subs x2, x2, #1
    AppendU32(ArmExtGprFnv, 0x54FFFFA1u); // b.ne -12
    AppendU32(ArmExtGprFnv, 0xD4000001u); // svc #0
    auto RArmExtFnv = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, ArmExtGprFnv.data(), ArmExtGprFnv.size(), 0x176000, 0x176000);
    CHECK(RArmExtFnv.Success && !RArmExtFnv.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_arm64_extgpr_fnv.wasm", RArmExtFnv.WasmModuleBytes);

    std::vector<uint8_t> ArmExtGprSelfXor;
    AppendU32(ArmExtGprSelfXor, 0xCA130273u); // eor x19, x19, x19
    AppendU32(ArmExtGprSelfXor, 0x91001E73u); // add x19, x19, #7
    AppendU32(ArmExtGprSelfXor, 0xD4000001u); // svc #0
    auto RArmExtSelfXor = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, ArmExtGprSelfXor.data(), ArmExtGprSelfXor.size(), 0x177000, 0x177000);
    CHECK(RArmExtSelfXor.Success && !RArmExtSelfXor.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_arm64_extgpr_selfxor.wasm", RArmExtSelfXor.WasmModuleBytes);

    std::vector<uint8_t> ArmExtGprLdrSelf;
    AppendU32(ArmExtGprLdrSelf, 0xF9400273u); // ldr x19, [x19]
    AppendU32(ArmExtGprLdrSelf, 0x91000673u); // add x19, x19, #1
    AppendU32(ArmExtGprLdrSelf, 0xD4000001u); // svc #0
    auto RArmExtLdrSelf = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, ArmExtGprLdrSelf.data(), ArmExtGprLdrSelf.size(), 0x178000, 0x178000);
    CHECK(RArmExtLdrSelf.Success && !RArmExtLdrSelf.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_arm64_extgpr_ldrself.wasm", RArmExtLdrSelf.WasmModuleBytes);

    std::vector<uint8_t> ArmExtGprCrossBlk;
    AppendU32(ArmExtGprCrossBlk, 0x91000E73u); // add x19, x19, #3
    AppendU32(ArmExtGprCrossBlk, 0xF100005Fu); // cmp x2, #0
    AppendU32(ArmExtGprCrossBlk, 0x54000060u); // b.eq +12
    AppendU32(ArmExtGprCrossBlk, 0x91001673u); // add x19, x19, #5
    AppendU32(ArmExtGprCrossBlk, 0xD4000001u); // svc #0
    AppendU32(ArmExtGprCrossBlk, 0x91001E73u); // add x19, x19, #7
    AppendU32(ArmExtGprCrossBlk, 0xD4000001u); // svc #0
    auto RArmExtCrossBlk = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64, ArmExtGprCrossBlk.data(), ArmExtGprCrossBlk.size(), 0x179000, 0x179000);
    CHECK(RArmExtCrossBlk.Success && !RArmExtCrossBlk.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_arm64_extgpr_crossblk.wasm", RArmExtCrossBlk.WasmModuleBytes);
  }

  // Section 43: Multi-exit x86_64 function with heavy dirty XMM state shares one tail-exit
  // epilogue instead of duplicating all v128.stores across every ExitFunction.
  {
    // Touch xmm0..xmm5 (addpd xmmN, xmmN), then branch to 3 distinct external exits.
    // 66 0f 58 c0+9*N: addpd xmmN, xmmN (N=0..5)
    std::vector<uint8_t> X86HeavyXmm = {
      0x66, 0x0f, 0x58, 0xc0, // addpd xmm0, xmm0
      0x66, 0x0f, 0x58, 0xc9, // addpd xmm1, xmm1
      0x66, 0x0f, 0x58, 0xd2, // addpd xmm2, xmm2
      0x66, 0x0f, 0x58, 0xdb, // addpd xmm3, xmm3
      0x66, 0x0f, 0x58, 0xe4, // addpd xmm4, xmm4
      0x66, 0x0f, 0x58, 0xed, // addpd xmm5, xmm5
      0x48, 0x83, 0xff, 0x01, // cmp rdi, 1
      0x74, 0x0b,             // je +11 (to exit 2)
      0x48, 0x83, 0xff, 0x02, // cmp rdi, 2
      0x74, 0x0a,             // je +10 (to exit 3)
      0xe9, 0x00, 0x10, 0x00, 0x00, // jmp +0x1000 (external exit 1)
      0xe9, 0x00, 0x20, 0x00, 0x00, // jmp +0x2000 (external exit 2)
      0xe9, 0x00, 0x30, 0x00, 0x00, // jmp +0x3000 (external exit 3)
    };
    auto RX86HeavyXmm = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X86HeavyXmm.data(), X86HeavyXmm.size(), 0x180000, 0x180000);
    CHECK(RX86HeavyXmm.Success && !RX86HeavyXmm.WasmModuleBytes.empty());
    // Shared tail exit + shared cold exit store xmm0..xmm5 twice (12), rather than
    // duplicating 6 v128.stores across all 3 constant-RIP exits (24).
    const auto& Bytes = RX86HeavyXmm.WasmModuleBytes;
    uint32_t V128StoreCount = 0;
    for (size_t i = 0; i + 1 < Bytes.size(); ++i) {
      if (Bytes[i] == 0xfdu && Bytes[i + 1] == 0x0bu) {
        ++V128StoreCount;
      }
    }
    CHECK(V128StoreCount <= 12u);
    std::printf("[PASS] X86_64 heavy-XMM multi-exit shares tail epilogue: v128.store=%u wasm=%zuB\n",
                V128StoreCount, Bytes.size());
  }

  // Section 44: OP_ANDWITHFLAGS deferred across CondJump with dead NZCV/PF on both
  // successors must still materialize its GPR destination via Op_AndNoFlags.
  {
    std::vector<uint8_t> X86AndDeadNzcv = {
      0x48, 0x21, 0xf8,             // and rax, rdi
      0x74, 0x09,                   // jz +9 (to taken)
      0x48, 0x83, 0xc0, 0x01,       // add rax, 1
      0x48, 0x39, 0xc9,             // cmp rcx, rcx (kills NZCV/PF)
      0x0f, 0x05,                   // syscall
      // taken:
      0x48, 0x39, 0xc9,             // cmp rcx, rcx (kills NZCV/PF)
      0x0f, 0x05,                   // syscall
    };
    auto RX86AndDeadNzcv = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X86AndDeadNzcv.data(), X86AndDeadNzcv.size(), 0x181000, 0x181000);
    CHECK(RX86AndDeadNzcv.Success && !RX86AndDeadNzcv.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_andwithflags_deadnzcv.wasm", RX86AndDeadNzcv.WasmModuleBytes);
    std::printf("[PASS] X86_64 OP_ANDWITHFLAGS deferred with dead NZCV: wasm=%zuB\n",
                RX86AndDeadNzcv.WasmModuleBytes.size());
  }

  // Section 45: Canonical 0/1 and mask/0 results from OP_SELECT and fused OP_NZCVSELECT
  // when Cmp1/Cmp2 != 0/1 (regression for EmitCondJumpCondition non-canonical truthy shortcut).
  {
    std::vector<uint8_t> X86SelectCanon = {
      0x85, 0xff,                   // test edi, edi
      0x0f, 0x95, 0xc0,             // setne al
      0x0f, 0xb6, 0xc0,             // movzx eax, al
      0xb9, 0xff, 0xff, 0xff, 0xff, // mov ecx, 0xffffffff
      0x31, 0xd2,                   // xor edx, edx
      0x85, 0xf6,                   // test esi, esi
      0x0f, 0x45, 0xd1,             // cmovne edx, ecx
      0x83, 0xff, 0x00,             // cmp edi, 0
      0x0f, 0x95, 0xc3,             // setne bl
      0x0f, 0xb6, 0xdb,             // movzx ebx, bl
      0x0f, 0x05,                   // syscall
    };
    auto RSelectCanon = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X86SelectCanon.data(), X86SelectCanon.size(), 0x182000, 0x182000);
    CHECK(RSelectCanon.Success && !RSelectCanon.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_select_canon.wasm", RSelectCanon.WasmModuleBytes);
    std::printf("[PASS] X86_64 canonical select/nzcvselect 0/1 & mask/0: wasm=%zuB\n",
                RSelectCanon.WasmModuleBytes.size());
  }

  // Section 46: FusedNZCVSelects clobber across OP_POP and LiveAfterGpr liveness.
  {
    std::vector<uint8_t> X86FusedPop = {
      0x39, 0xf1,                   // cmp ecx, esi
      0x59,                         // pop rcx (clobbers rcx without GetHasDest)
      0x0f, 0x9f, 0xc0,             // setg al
      0x0f, 0xb6, 0xc0,             // movzx eax, al
      0x41, 0x89, 0xc0,             // mov r8d, eax
      0x39, 0xf7,                   // cmp edi, esi
      0x89, 0xf8,                   // mov eax, edi
      0xbf, 0x00, 0x00, 0x00, 0x00, // mov edi, 0 (clobbers edi without touching flags)
      0x0f, 0x9f, 0xc2,             // setg dl
      0x0f, 0xb6, 0xd2,             // movzx edx, dl
      0x0f, 0x05,                   // syscall
    };
    auto RFusedPop = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X86FusedPop.data(), X86FusedPop.size(), 0x183000, 0x183000);
    CHECK(RFusedPop.Success && !RFusedPop.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_fused_pop.wasm", RFusedPop.WasmModuleBytes);
    std::printf("[PASS] X86_64 FusedNZCVSelects OP_POP clobber & LiveAfterGpr: wasm=%zuB\n",
                RFusedPop.WasmModuleBytes.size());
  }

  // Section 47: Folded OP_SUBNZCV + MI/PL OP_CONDJUMP with inverted branch layout.
  {
    std::vector<uint8_t> X86SignBranch = {
      0x39, 0xf7,                   // cmp edi, esi
      0x78, 0x07,                   // js +7 (taken if SF==1)
      0xb8, 0x16, 0x00, 0x00, 0x00, // mov eax, 22
      0x0f, 0x05,                   // syscall
      0xb8, 0x0b, 0x00, 0x00, 0x00, // mov eax, 11
      0x0f, 0x05,                   // syscall
    };
    auto RSignJs = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X86SignBranch.data(), X86SignBranch.size(), 0x184000, 0x184000);
    CHECK(RSignJs.Success && !RSignJs.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_sign_js.wasm", RSignJs.WasmModuleBytes);

    X86SignBranch[2] = 0x79; // jns +7 (taken if SF==0)
    auto RSignJns = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X86SignBranch.data(), X86SignBranch.size(), 0x185000, 0x185000);
    CHECK(RSignJns.Success && !RSignJns.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_sign_jns.wasm", RSignJns.WasmModuleBytes);
    std::printf("[PASS] X86_64 folded OP_SUBNZCV MI/PL branch: js=%zuB jns=%zuB\n",
                RSignJs.WasmModuleBytes.size(), RSignJns.WasmModuleBytes.size());
  }

  // Section 48: i128Bit/i256Bit ContextPair ops (fxsave/fxrstor) must use ContextAccessBytes
  // instead of ScalarSize in IRCompiler pre-scans and liveness checks.
  {
    std::vector<uint8_t> X86Fxsave = {
      0x0f, 0xae, 0x04, 0x24,       // fxsave [rsp]
      0x0f, 0xae, 0x0c, 0x24,       // fxrstor [rsp]
      0x0f, 0x05,                   // syscall
    };
    auto RFxsave = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X86Fxsave.data(), X86Fxsave.size(), 0x186000, 0x186000);
    CHECK(RFxsave.Success && !RFxsave.WasmModuleBytes.empty());
    std::printf("[PASS] X86_64 fxsave/fxrstor ContextPair compilation: wasm=%zuB\n",
                RFxsave.WasmModuleBytes.size());
  }

  // Section 49: Arm64 scalar-SIMD SCVTF/UCVTF and vector UCVTF
  {
    const uint32_t Arm64CvtInsns[] = {
      0x5E21D801u, // scvtf s1, s0
      0x7E61D802u, // ucvtf d2, d0
      0x6E21D863u, // ucvtf v3.4s, v3.4s
      0xD65F03C0u, // ret
    };
    auto RCvt = Compiler.CompileRegion(
        FEXCore::GuestArch::Arm64,
        reinterpret_cast<const uint8_t*>(Arm64CvtInsns), sizeof(Arm64CvtInsns),
        0x187000, 0x187000);
    CHECK(RCvt.Success && !RCvt.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_arm64_scvtf_ucvtf.wasm", RCvt.WasmModuleBytes);
    std::printf("[PASS] ARM64 scalar-SIMD SCVTF/UCVTF + vector UCVTF: wasm=%zuB\n",
                RCvt.WasmModuleBytes.size());
  }

  // Section 50: X86_64 coalesced movntdq run with intermediate LEA across 4 KiB page boundary
  {
    const std::vector<uint8_t> X86NtPageCross = {
      0x66, 0x0F, 0xE7, 0x07,             // movntdq %xmm0, (%rdi)
      0x48, 0x8D, 0x47, 0x10,             // lea 0x10(%rdi), %rax (intermediate ADD)
      0x66, 0x0F, 0xE7, 0x4F, 0x10,       // movntdq %xmm1, 0x10(%rdi)
      0x48, 0x83, 0xC7, 0x20,             // add $0x20, %rdi
      0x48, 0xFF, 0xC9,                   // dec %rcx
      0x75, 0xEC,                         // jne -20 (loop)
      0xC3,                               // ret
    };
    auto RNt = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X86NtPageCross.data(), X86NtPageCross.size(), 0x188000, 0x188000);
    CHECK(RNt.Success && !RNt.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_movntdq_pagecross.wasm", RNt.WasmModuleBytes);
    std::printf("[PASS] X86_64 movntdq coalesced run + intermediate LEA page-cross: wasm=%zuB\n",
                RNt.WasmModuleBytes.size());
  }

  // Section 51: X86_64 MXCSR=0x9FC0 (FTZ+DAZ) native SIMD fast path (addps + addss)
  {
    const std::vector<uint8_t> X86FtzVec = {
      0x0F, 0x58, 0xC1, // addps %xmm1, %xmm0
      0xC3,             // ret
    };
    auto RFtzV = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X86FtzVec.data(), X86FtzVec.size(), 0x189000, 0x189000);
    CHECK(RFtzV.Success && !RFtzV.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_ftz_addps.wasm", RFtzV.WasmModuleBytes);

    const std::vector<uint8_t> X86FtzScalar = {
      0xF3, 0x0F, 0x58, 0xC1, // addss %xmm1, %xmm0
      0xC3,                   // ret
    };
    auto RFtzS = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X86FtzScalar.data(), X86FtzScalar.size(), 0x18A000, 0x18A000);
    CHECK(RFtzS.Success && !RFtzS.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_ftz_addss.wasm", RFtzS.WasmModuleBytes);
    std::printf("[PASS] X86_64 MXCSR=0x9FC0 FTZ/DAZ addps/addss: addps=%zuB addss=%zuB\n",
                RFtzV.WasmModuleBytes.size(), RFtzS.WasmModuleBytes.size());
  }

  // Section 52: X86_64 MXCSR=0x9FC0 (FTZ+DAZ) sqrtps/sqrtss
  {
    const std::vector<uint8_t> X86SqrtVec = {
      0x0F, 0x51, 0xC1, // sqrtps %xmm1, %xmm0
      0xC3,             // ret
    };
    auto RSqrtV = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X86SqrtVec.data(), X86SqrtVec.size(), 0x18B000, 0x18B000);
    CHECK(RSqrtV.Success && !RSqrtV.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_ftz_sqrtps.wasm", RSqrtV.WasmModuleBytes);

    const std::vector<uint8_t> X86SqrtScalar = {
      0xF3, 0x0F, 0x51, 0xC1, // sqrtss %xmm1, %xmm0
      0xC3,                   // ret
    };
    auto RSqrtS = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X86SqrtScalar.data(), X86SqrtScalar.size(), 0x18C000, 0x18C000);
    CHECK(RSqrtS.Success && !RSqrtS.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_ftz_sqrtss.wasm", RSqrtS.WasmModuleBytes);
    std::printf("[PASS] X86_64 MXCSR=0x9FC0 FTZ/DAZ sqrtps/sqrtss: sqrtps=%zuB sqrtss=%zuB\n",
                RSqrtV.WasmModuleBytes.size(), RSqrtS.WasmModuleBytes.size());
  }

  // Section 53: X86_64 MXCSR=0x9FC0 cvtdq2ps/cvttps2dq
  {
    const std::vector<uint8_t> X86CvtDq = {
      0x0F, 0x5B, 0xC1,       // cvtdq2ps %xmm1, %xmm0
      0xF3, 0x0F, 0x5B, 0xD0, // cvttps2dq %xmm0, %xmm2
      0xC3,                   // ret
    };
    auto RCvtDq = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X86CvtDq.data(), X86CvtDq.size(), 0x18D000, 0x18D000);
    CHECK(RCvtDq.Success && !RCvtDq.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_ftz_cvtdq.wasm", RCvtDq.WasmModuleBytes);
    std::printf("[PASS] X86_64 MXCSR=0x9FC0 cvtdq2ps/cvttps2dq: wasm=%zuB\n",
                RCvtDq.WasmModuleBytes.size());
  }

  // Section 54: X86_64 MXCSR=0x9FC0 roundps (ceil)
  {
    const std::vector<uint8_t> X86Roundps = {
      0x66, 0x0F, 0x3A, 0x08, 0xC1, 0x02, // roundps $2 (ceil), %xmm1, %xmm0
      0xC3,                               // ret
    };
    auto RRound = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, X86Roundps.data(), X86Roundps.size(), 0x18E100, 0x18E100);
    CHECK(RRound.Success && !RRound.WasmModuleBytes.empty());
    WriteFile(OutDir + "/fexir_x86_ftz_roundps.wasm", RRound.WasmModuleBytes);

    std::printf("[PASS] X86_64 MXCSR=0x9FC0 roundps: %zuB\n",
                RRound.WasmModuleBytes.size());
  }

  // Section 55: Production CIR3 Real-FEX Cold Path (WAFEX_EXPERIMENTAL_CIR_SIDECAR=1 on TestGuestIR only; global default remains OFF)
  {
    struct CirTestState {
      uint8_t* CodePage {nullptr};
      uint8_t* StackPage {nullptr};
      uint8_t* DataPage {nullptr};
      uint64_t CodeBase {0};
      uint64_t StackBase {0};
      uint64_t DataBase {0};
      uint64_t Asid {1ULL};
      uint64_t CodePfn {0x333ULL};
      uint64_t CodeGen {5ULL};
      uint64_t LinkEpoch {2ULL};
      uint64_t StoreWrites {0};
      bool DataReadOnly {false};
    };

    static CirTestState S {};
    static WafexCirSidecar Sc {};
    static uint8_t Frame[SnapshotFrameSize] {};
    static uint64_t Gpr[16] {};
    static uint64_t Xmm[16][2] {};
    static uint64_t St[8][2] {};
    static volatile uint32_t Irq = 0u;

    auto MapPage = []() -> uint8_t* {
      void* P = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      CHECK(P != MAP_FAILED);
      return static_cast<uint8_t*>(P);
    };
    S.CodePage = MapPage();
    S.StackPage = MapPage();
    S.DataPage = MapPage();
    S.CodeBase = reinterpret_cast<uint64_t>(S.CodePage);
    S.StackBase = reinterpret_cast<uint64_t>(S.StackPage);
    S.DataBase = reinterpret_cast<uint64_t>(S.DataPage);
    const uint64_t StackTop = S.StackBase + 4096ULL;
    const uint64_t DataTop = S.DataBase + 4096ULL;
    const uint64_t RetTarget = S.CodeBase + 0x200ULL;
    const uint64_t UnmappedAddr = 0x700000000000ULL;

    const uint8_t AddRetCode[] = {0x48u, 0x89u, 0xd8u, 0x48u, 0x01u, 0xc8u, 0xc3u};           // mov rax,rbx; add rax,rcx; ret
    const uint8_t CondCode[] = {0x48u, 0x39u, 0xcbu, 0x75u, 0x09u};                          // cmp rbx,rcx; jne +9
    const uint8_t StoreRetCode[] = {0x48u, 0x89u, 0x07u, 0xc3u};                             // mov [rdi],rax; ret
    const uint8_t CqoClobberCode[] = {0x48u, 0x99u, 0x48u, 0x89u, 0xd8u, 0x48u, 0xf7u, 0xf9u, 0xc3u}; // cqo; mov rax,rbx; idiv rcx; ret
    const uint8_t CqoCleanCode[] = {0x48u, 0x99u, 0x48u, 0xf7u, 0xf9u, 0xc3u};               // cqo; idiv rcx; ret
    const uint8_t PushPopCode[] = {0x53u, 0x48u, 0x89u, 0xd8u, 0x48u, 0x83u, 0xc0u, 0x0au, 0x5bu, 0xc3u}; // push rbx; mov rax,rbx; add rax,10; pop rbx; ret
    const uint8_t LeaCode[] = {0x48u, 0x8du, 0x44u, 0xb7u, 0x08u, 0xc3u};                     // lea rax,[rdi+rsi*4+8]; ret
    const uint8_t ShlClCode[] = {0x48u, 0x89u, 0xd8u, 0x48u, 0xd3u, 0xe0u, 0xc3u};           // mov rax,rbx; shl rax,cl; ret
    const uint8_t MultiStoreCode[] = {0x48u, 0x89u, 0x07u, 0x48u, 0x89u, 0x1eu, 0xc3u};      // mov [rdi],rax; mov [rsi],rbx; ret
    const uint8_t CmovCode[] = {0x48u, 0x39u, 0xcbu, 0x48u, 0x0fu, 0x45u, 0xc2u, 0xc3u};     // cmp rbx,rcx; cmovne rax,rdx; ret
    // H3 W392 single-block cold opcodes
    const uint8_t AdcRetCode[] = {0x48u, 0x11u, 0xc8u, 0xc3u};                               // adc rax,rcx; ret
    const uint8_t ImulRetCode[] = {0x48u, 0x0fu, 0xafu, 0xc1u, 0xc3u};                       // imul rax,rcx; ret
    const uint8_t MovsxdRetCode[] = {0x48u, 0x63u, 0xc1u, 0xc3u};                            // movsxd rax,ecx; ret
    const uint8_t NegNotRetCode[] = {0x48u, 0xf7u, 0xd8u, 0x48u, 0xf7u, 0xd0u, 0xc3u};       // neg rax; not rax; ret
    const uint8_t ShrClCode[] = {0x48u, 0x89u, 0xd8u, 0x48u, 0xd3u, 0xe8u, 0xc3u};           // mov rax,rbx; shr rax,cl; ret
    const uint8_t SetneRetCode[] = {0x48u, 0x39u, 0xcbu, 0x0fu, 0x95u, 0xc0u, 0xc3u};        // cmp rbx,rcx; setne al; ret
    // H3 W407 missing integer op real-FEX sequences (objdump-verified)
    const uint8_t TestZSeteCode[] = {0x48u, 0x85u, 0xc8u, 0x0fu, 0x94u, 0xc0u, 0xc3u};       // test rax,rcx; sete al; ret
    const uint8_t AdcSetcCode[] = {0x48u, 0x11u, 0xc8u, 0x0fu, 0x92u, 0xc0u, 0xc3u};         // adc rax,rcx; setb al; ret
    const uint8_t SbbSetbCode[] = {0x48u, 0x19u, 0xc8u, 0x0fu, 0x92u, 0xc0u, 0xc3u};         // sbb rax,rcx; setb al; ret
    const uint8_t OrLshlCode[] = {0x48u, 0xc1u, 0xe6u, 0x04u, 0x48u, 0x09u, 0xf0u, 0xc3u};   // shl rsi,4; or rax,rsi; ret
    const uint8_t OrLshrCode[] = {0x48u, 0xc1u, 0xeeu, 0x04u, 0x48u, 0x09u, 0xf0u, 0xc3u};   // shr rsi,4; or rax,rsi; ret
    const uint8_t BfxilCode[] = {0x48u, 0xc1u, 0xeeu, 0x08u, 0x81u, 0xe6u, 0xffu, 0x00u, 0x00u, 0x00u, 0x25u, 0x00u, 0xffu, 0xffu, 0xffu, 0x09u, 0xf0u, 0xc3u}; // shr rsi,8; and esi,0xff; and eax,0xffffff00; or eax,esi; ret
    // H3 W408 missing integer op batch 2 real-FEX sequences (objdump-verified)
    const uint8_t AdcZeroCode[] = {0x48u, 0x83u, 0xd0u, 0x00u, 0xc3u};                       // adc rax,0; ret
    const uint8_t AndShiftCode[] = {0x48u, 0xc1u, 0xe6u, 0x04u, 0x48u, 0x21u, 0xf0u, 0xc3u}; // shl rsi,4; and rax,rsi; ret
    const uint8_t XorShiftCode[] = {0x48u, 0xc1u, 0xeeu, 0x04u, 0x48u, 0x31u, 0xf0u, 0xc3u}; // shr rsi,4; xor rax,rsi; ret
    const uint8_t XornShiftCode[] = {0x48u, 0xc1u, 0xe6u, 0x04u, 0x48u, 0xf7u, 0xd6u, 0x48u, 0x31u, 0xf0u, 0xc3u}; // shl rsi,4; not rsi; xor rax,rsi; ret
    const uint8_t UMullCode[] = {0x89u, 0xc0u, 0x89u, 0xc9u, 0x48u, 0x0fu, 0xafu, 0xc1u, 0xc3u}; // mov eax,eax; mov ecx,ecx; imul rax,rcx; ret
    const uint8_t SMullCode[] = {0x48u, 0x63u, 0xc0u, 0x48u, 0x63u, 0xc9u, 0x48u, 0x0fu, 0xafu, 0xc1u, 0xc3u}; // movsxd rax,eax; movsxd rcx,ecx; imul rax,rcx; ret
    // H3 W409 real-FEX RotateFlags & LoadMem sequences (objdump-verified)
    const uint8_t RolRax1Code[] = {0x48u, 0xd1u, 0xc0u, 0xc3u};            // rol rax,1; ret
    const uint8_t RorEax5Code[] = {0xc1u, 0xc8u, 0x05u, 0xc3u};            // ror eax,5; ret
    const uint8_t RolRaxClCode[] = {0x48u, 0xd3u, 0xc0u, 0xc3u};           // rol rax,cl; ret
    const uint8_t RorAlClCode[] = {0xd2u, 0xc8u, 0xc3u};                   // ror al,cl; ret
    const uint8_t LoadPlainCode[] = {0x48u, 0x8bu, 0x07u, 0xc3u};          // mov rax,[rdi]; ret
    const uint8_t LoadDispCode[] = {0x8bu, 0x47u, 0x10u, 0xc3u};           // mov eax,[rdi+16]; ret
    // H3 W410 real-FEX Atomic RMW sequences (objdump-verified)
    const uint8_t XchgMemCode[] = {0x48u, 0x87u, 0x06u, 0xc3u};                  // xchg [rsi],rax; ret
    const uint8_t LockXaddCode[] = {0xf0u, 0x48u, 0x0fu, 0xc1u, 0x06u, 0xc3u}; // lock xadd [rsi],rax; ret
    const uint8_t LockCasCode[] = {0xf0u, 0x48u, 0x0fu, 0xb1u, 0x16u, 0xc3u};  // lock cmpxchg [rsi],rdx; ret
    const uint8_t LockAddCode[] = {0xf0u, 0x48u, 0x01u, 0x06u, 0xc3u};         // lock add [rsi],rax; ret
    const uint8_t LockSubCode[] = {0xf0u, 0x29u, 0x06u, 0xc3u};                // lock sub dword [rsi],eax; ret
    const uint8_t LockAndCode[] = {0xf0u, 0x48u, 0x21u, 0x06u, 0xc3u};         // lock and [rsi],rax; ret
    const uint8_t LockOrCode[] = {0xf0u, 0x48u, 0x09u, 0x06u, 0xc3u};          // lock or [rsi],rax; ret
    const uint8_t LockXorCode[] = {0xf0u, 0x48u, 0x31u, 0x06u, 0xc3u};         // lock xor [rsi],rax; ret
    // H3 W411 real-FEX SSE2/SSSE3 integer vector sequences (objdump-verified)
    const uint8_t VecPandnCode[] = {0x66u, 0x0fu, 0xdfu, 0xc1u, 0xc3u};        // pandn xmm0,xmm1; ret
    const uint8_t VecZeroScanCode[] = {0x66u, 0x0fu, 0xefu, 0xc9u, 0x66u, 0x0fu, 0x74u, 0xc1u, 0x66u, 0x0fu, 0xd7u, 0xc0u, 0xc3u}; // pxor; pcmpeqb; pmovmskb; ret
    const uint8_t VecShiftLLCode[] = {0x66u, 0x0fu, 0x72u, 0xf0u, 0x03u, 0x66u, 0x0fu, 0x72u, 0xd0u, 0x01u, 0xc3u}; // pslld 3; psrld 1; ret
    const uint8_t VecPsradCode[] = {0x66u, 0x0fu, 0x72u, 0xe0u, 0x04u, 0xc3u}; // psrad xmm0,4; ret
    const uint8_t VecMinMaxCode[] = {0x66u, 0x0fu, 0xdau, 0xc1u, 0x66u, 0x0fu, 0xdeu, 0xc2u, 0xc3u}; // pminub; pmaxub; ret
    const uint8_t VecPalignrCode[] = {0x66u, 0x0fu, 0x3au, 0x0fu, 0xc1u, 0x05u, 0xc3u}; // palignr xmm0,xmm1,5; ret
    // H3 W412 real-FEX SSE2/SSSE3 vector cmp/unary/shuffle sequences (objdump-verified)
    const uint8_t VecPcmpgtbCode[] = {0x66u, 0x0fu, 0x64u, 0xc1u, 0xc3u}; // pcmpgtb xmm0,xmm1; ret
    const uint8_t VecPcmpgtdCode[] = {0x66u, 0x0fu, 0x66u, 0xc1u, 0xc3u}; // pcmpgtd xmm0,xmm1; ret
    const uint8_t VecPcmpeqdCode[] = {0x66u, 0x0fu, 0x76u, 0xc1u, 0xc3u}; // pcmpeqd xmm0,xmm1; ret
    const uint8_t VecPabsdCode[] = {0x66u, 0x0fu, 0x38u, 0x1eu, 0xc0u, 0xc3u}; // pabsd xmm0,xmm0; ret
    const uint8_t VecPabswCode[] = {0x66u, 0x0fu, 0x38u, 0x1du, 0xc1u, 0xc3u}; // pabsw xmm0,xmm1; ret
    const uint8_t VecPshufdCode[] = {0x66u, 0x0fu, 0x70u, 0xc1u, 0xaau, 0xc3u}; // pshufd xmm0,xmm1,0xaa; ret
    // H3 W413 real-FEX SSE2/SSE4.1 vector mul/sat sequences (objdump-verified)
    const uint8_t VecPmullwCode[] = {0x66u, 0x0fu, 0xd5u, 0xc1u, 0xc3u}; // pmullw xmm0,xmm1; ret
    const uint8_t VecPmulldCode[] = {0x66u, 0x0fu, 0x38u, 0x40u, 0xc1u, 0xc3u}; // pmulld xmm0,xmm1; ret
    const uint8_t VecPaddusbCode[] = {0x66u, 0x0fu, 0xdcu, 0xc1u, 0xc3u}; // paddusb xmm0,xmm1; ret
    const uint8_t VecPsubsbCode[] = {0x66u, 0x0fu, 0xe8u, 0xc1u, 0xc3u}; // psubsb xmm0,xmm1; ret
    const uint8_t VecPaddswCode[] = {0x66u, 0x0fu, 0xedu, 0xc1u, 0xc3u}; // paddsw xmm0,xmm1; ret
    const uint8_t VecPsubuswCode[] = {0x66u, 0x0fu, 0xd9u, 0xc1u, 0xc3u}; // psubusw xmm0,xmm1; ret
    // H3 W414 real-FEX SSE2/SSSE3 vector shuf/shift/pack/mulh/avg sequences (objdump-verified)
    const uint8_t VecPshufbCode[] = {0x66u, 0x0fu, 0x38u, 0x00u, 0xc1u, 0xc3u}; // pshufb xmm0,xmm1; ret
    const uint8_t VecPsllwRCode[] = {0x66u, 0x0fu, 0xf1u, 0xc1u, 0xc3u}; // psllw xmm0,xmm1; ret
    const uint8_t VecPsrlwRCode[] = {0x66u, 0x0fu, 0xd1u, 0xc1u, 0xc3u}; // psrlw xmm0,xmm1; ret
    const uint8_t VecPackuswbCode[] = {0x66u, 0x0fu, 0x67u, 0xc1u, 0xc3u}; // packuswb xmm0,xmm1; ret
    const uint8_t VecPmulhwCode[] = {0x66u, 0x0fu, 0xe5u, 0xc1u, 0xc3u}; // pmulhw xmm0,xmm1; ret
    const uint8_t VecPavgbCode[] = {0x66u, 0x0fu, 0xe0u, 0xc1u, 0xc3u}; // pavgb xmm0,xmm1; ret
    // H3 W415 real-FEX SSE4.1/SSE2 vector widen/mul/sad sequences (objdump-verified)
    const uint8_t VecPmovsxbwCode[] = {0x66u, 0x0fu, 0x38u, 0x20u, 0xc1u, 0xc3u}; // pmovsxbw xmm0,xmm1; ret
    const uint8_t VecPmovzxwdCode[] = {0x66u, 0x0fu, 0x38u, 0x33u, 0xc1u, 0xc3u}; // pmovzxwd xmm0,xmm1; ret
    const uint8_t VecPmovzxbwCode[] = {0x66u, 0x0fu, 0x38u, 0x30u, 0xc1u, 0xc3u}; // pmovzxbw xmm0,xmm1; ret
    const uint8_t VecPmuludqCode[] = {0x66u, 0x0fu, 0xf4u, 0xc1u, 0xc3u}; // pmuludq xmm0,xmm1; ret
    const uint8_t VecPmuldqCode[] = {0x66u, 0x0fu, 0x38u, 0x28u, 0xc1u, 0xc3u}; // pmuldq xmm0,xmm1; ret
    const uint8_t VecPsadbwCode[] = {0x66u, 0x0fu, 0xf6u, 0xc1u, 0xc3u}; // psadbw xmm0,xmm1; ret
    // H3 W416 real-FEX SSE4.2/PCLMUL/SSSE3 sequences (objdump-verified)
    const uint8_t Crc32lCode[] = {0xf2u, 0x0fu, 0x38u, 0xf1u, 0xc2u, 0xc3u}; // crc32 eax,edx; ret
    const uint8_t Crc32qCode[] = {0xf2u, 0x48u, 0x0fu, 0x38u, 0xf1u, 0xc2u, 0xc3u}; // crc32 rax,rdx; ret
    const uint8_t Pclmul00Code[] = {0x66u, 0x0fu, 0x3au, 0x44u, 0xc1u, 0x00u, 0xc3u}; // pclmulqdq xmm0,xmm1,0x00; ret
    const uint8_t Pclmul11Code[] = {0x66u, 0x0fu, 0x3au, 0x44u, 0xc1u, 0x11u, 0xc3u}; // pclmulqdq xmm0,xmm1,0x11; ret
    const uint8_t VecPhaddwCode[] = {0x66u, 0x0fu, 0x38u, 0x01u, 0xc1u, 0xc3u}; // phaddw xmm0,xmm1; ret
    const uint8_t VecPhadddCode[] = {0x66u, 0x0fu, 0x38u, 0x02u, 0xc1u, 0xc3u}; // phaddd xmm0,xmm1; ret
    // H3 W417 real-FEX AES-NI sequences (objdump + Intel silicon verified)
    const uint8_t AesEncCode[] = {0x66u, 0x0fu, 0x38u, 0xdcu, 0xc1u, 0xc3u}; // aesenc xmm0,xmm1; ret
    const uint8_t AesEncLastCode[] = {0x66u, 0x0fu, 0x38u, 0xddu, 0xc1u, 0xc3u}; // aesenclast xmm0,xmm1; ret
    const uint8_t AesDecCode[] = {0x66u, 0x0fu, 0x38u, 0xdeu, 0xc1u, 0xc3u}; // aesdec xmm0,xmm1; ret
    const uint8_t AesDecLastCode[] = {0x66u, 0x0fu, 0x38u, 0xdfu, 0xc1u, 0xc3u}; // aesdeclast xmm0,xmm1; ret
    const uint8_t AesImcCode[] = {0x66u, 0x0fu, 0x38u, 0xdbu, 0xc1u, 0xc3u}; // aesimc xmm0,xmm1; ret
    const uint8_t AesKeyGenCode[] = {0x66u, 0x0fu, 0x3au, 0xdfu, 0xc1u, 0x1bu, 0xc3u}; // aeskeygenassist xmm0,xmm1,0x1b; ret
    // H3 W418 real-FEX SHA-NI sequences (objdump + Intel silicon verified; -> 100 real-FEX exports!)
    const uint8_t Sha1Rnds4Code[] = {0x0fu, 0x3au, 0xccu, 0xc1u, 0x00u, 0xc3u}; // sha1rnds4 xmm0,xmm1,0; ret
    const uint8_t Sha1NextECode[] = {0x0fu, 0x38u, 0xc8u, 0xc1u, 0xc3u}; // sha1nexte xmm0,xmm1; ret
    const uint8_t Sha1Msg1Code[] = {0x0fu, 0x38u, 0xc9u, 0xc1u, 0xc3u}; // sha1msg1 xmm0,xmm1; ret
    const uint8_t Sha1Msg2Code[] = {0x0fu, 0x38u, 0xcau, 0xc1u, 0xc3u}; // sha1msg2 xmm0,xmm1; ret
    const uint8_t Sha256Msg1Code[] = {0x0fu, 0x38u, 0xccu, 0xc1u, 0xc3u}; // sha256msg1 xmm0,xmm1; ret
    const uint8_t Sha256Msg2Code[] = {0x0fu, 0x38u, 0xcdu, 0xc1u, 0xc3u}; // sha256msg2 xmm0,xmm1; ret
    // H3 W419 real-FEX SIMD memory load/store sequences (objdump-verified; -> 106 real-FEX exports!)
    const uint8_t VecDquAddStoreCode[] = {0xf3u, 0x0fu, 0x6fu, 0x07u, 0x66u, 0x0fu, 0xfeu, 0xc1u, 0xf3u, 0x0fu, 0x7fu, 0x06u, 0xc3u}; // movdqu (%rdi),%xmm0; paddd %xmm1,%xmm0; movdqu %xmm0,(%rsi); ret
    const uint8_t VecQXorStoreCode[] = {0xf3u, 0x0fu, 0x7eu, 0x07u, 0x66u, 0x0fu, 0xefu, 0xc1u, 0x66u, 0x0fu, 0xd6u, 0x06u, 0xc3u}; // movq (%rdi),%xmm0; pxor %xmm1,%xmm0; movq %xmm0,(%rsi); ret
    const uint8_t VecDLoadStoreCode[] = {0x66u, 0x0fu, 0x6eu, 0x07u, 0x66u, 0x0fu, 0x7eu, 0x06u, 0xc3u}; // movd (%rdi),%xmm0; movd %xmm0,(%rsi); ret
    const uint8_t VecDquScaledCode[] = {0xf3u, 0x0fu, 0x6fu, 0x44u, 0x87u, 0x10u, 0xc3u}; // movdqu 16(%rdi,%rax,4),%xmm0; ret
    const uint8_t VecUpsCopyCode[] = {0x0fu, 0x10u, 0x07u, 0x0fu, 0x11u, 0x06u, 0xc3u}; // movups (%rdi),%xmm0; movups %xmm0,(%rsi); ret
    const uint8_t VecDquRoundTripCode[] = {0xf3u, 0x0fu, 0x7fu, 0x07u, 0xf3u, 0x0fu, 0x6fu, 0x0fu, 0xc3u}; // movdqu %xmm0,(%rdi); movdqu (%rdi),%xmm1; ret
    // H3 W420 real-FEX SSE/SSE4.1 mask/broadcast/nt/elem sequences (objdump-verified; -> 112 real-FEX exports!)
    const uint8_t VecMovmskpsCode[] = {0x0fu, 0x50u, 0xc0u, 0xc3u}; // movmskps %xmm0,%eax; ret
    const uint8_t VecMovmskpdCode[] = {0x66u, 0x0fu, 0x50u, 0xc0u, 0xc3u}; // movmskpd %xmm0,%eax; ret
    const uint8_t VecMovddupCode[] = {0xf2u, 0x0fu, 0x12u, 0x07u, 0xc3u}; // movddup (%rdi),%xmm0; ret
    const uint8_t VecMovntdqaCode[] = {0x66u, 0x0fu, 0x38u, 0x2au, 0x07u, 0xc3u}; // movntdqa (%rdi),%xmm0; ret
    const uint8_t VecMovlpsLoadCode[] = {0x0fu, 0x12u, 0x07u, 0xc3u}; // movlps (%rdi),%xmm0; ret
    const uint8_t VecMovhpsStoreCode[] = {0x0fu, 0x17u, 0x07u, 0xc3u}; // movhps %xmm0,(%rdi); ret
    // H3 W421 real-FEX non-temporal store & locked CASPair sequences (objdump-verified; -> 118 real-FEX exports!)
    const uint8_t MovntdqCode[] = {0x66u, 0x0fu, 0xe7u, 0x07u, 0xc3u};              // movntdq %xmm0,(%rdi); ret
    const uint8_t MovntpsCode[] = {0x0fu, 0x2bu, 0x07u, 0xc3u};                     // movntps %xmm0,(%rdi); ret
    const uint8_t Movnti64Code[] = {0x48u, 0x0fu, 0xc3u, 0x07u, 0xc3u};             // movnti %rax,(%rdi); ret
    const uint8_t Movnti32Code[] = {0x0fu, 0xc3u, 0x07u, 0xc3u};                    // movnti %eax,(%rdi); ret
    const uint8_t LockCmpxchg8bCode[] = {0xf0u, 0x0fu, 0xc7u, 0x0fu, 0xc3u};        // lock cmpxchg8b (%rdi); ret
    const uint8_t LockCmpxchg16bCode[] = {0xf0u, 0x48u, 0x0fu, 0xc7u, 0x0fu, 0xc3u}; // lock cmpxchg16b (%rdi); ret
    // H3 W422 real-FEX CIR4 SIMD/atomic/store-diamond & SSSE3 sequences (objdump-verified; -> 124 real-FEX exports!)
    const uint8_t Cir4MemchrCode[] = {
        0xf3u, 0x0fu, 0x6fu, 0x07u,             // movdqu (%rdi),%xmm0
        0x66u, 0x0fu, 0x74u, 0xc1u,             // pcmpeqb %xmm1,%xmm0
        0x66u, 0x0fu, 0xd7u, 0xc0u,             // pmovmskb %xmm0,%eax
        0x85u, 0xc0u,                           // test %eax,%eax
        0x75u, 0x05u,                           // jne +5 (.Lfound)
        0x48u, 0x83u, 0xc7u, 0x10u,             // add $16,%rdi
        0xc3u,                                  // ret
        0x0fu, 0xbcu, 0xc0u,                    // .Lfound: bsf %eax,%eax
        0xc3u,                                  // ret
    };
    const uint8_t Cir4CasBranchCode[] = {
        0xf0u, 0x48u, 0x0fu, 0xb1u, 0x16u,      // lock cmpxchg %rdx,(%rsi)
        0x74u, 0x05u,                           // je +5 (.Lok)
        0x48u, 0x83u, 0xc1u, 0x01u,             // add $1,%rcx
        0xc3u,                                  // ret
        0xb8u, 0x01u, 0x00u, 0x00u, 0x00u,      // .Lok: mov $1,%eax
        0xc3u,                                  // ret
    };
    const uint8_t Cir4VecStoreDiamondCode[] = {
        0x85u, 0xffu,                           // test %edi,%edi
        0x74u, 0x04u,                           // je +4 (.Lskip)
        0xf3u, 0x0fu, 0x7fu, 0x06u,             // movdqu %xmm0,(%rsi)
        0xc3u,                                  // .Lskip: ret
    };
    const uint8_t VecPmulhrswCode[] = {0x66u, 0x0fu, 0x38u, 0x0bu, 0xc1u, 0xc3u}; // pmulhrsw %xmm1,%xmm0; ret
    const uint8_t VecPhaddswCode[] = {0x66u, 0x0fu, 0x38u, 0x03u, 0xc1u, 0xc3u};  // phaddsw %xmm1,%xmm0; ret
    const uint8_t VecPhsubswCode[] = {0x66u, 0x0fu, 0x38u, 0x07u, 0xc1u, 0xc3u};  // phsubsw %xmm1,%xmm0; ret
    // H3 W423 real-FEX SSSE3/SSE4.1/SSE2 sequences (objdump + Intel silicon verified; -> 130 real-FEX exports!)
    const uint8_t VecPabsbCode[] = {0x66u, 0x0fu, 0x38u, 0x1cu, 0xc1u, 0xc3u};    // pabsb %xmm1,%xmm0; ret
    const uint8_t VecPabswW423Code[] = {0x66u, 0x0fu, 0x38u, 0x1du, 0xc1u, 0xc3u};    // pabsw %xmm1,%xmm0; ret
    const uint8_t VecPabsdW423Code[] = {0x66u, 0x0fu, 0x38u, 0x1eu, 0xc1u, 0xc3u};    // pabsd %xmm1,%xmm0; ret
    const uint8_t VecPmulldW423Code[] = {0x66u, 0x0fu, 0x38u, 0x40u, 0xc1u, 0xc3u};   // pmulld %xmm1,%xmm0; ret
    const uint8_t VecPmullwW423Code[] = {0x66u, 0x0fu, 0xd5u, 0xc1u, 0xc3u};          // pmullw %xmm1,%xmm0; ret
    const uint8_t VecPunpcklbwCode[] = {0x66u, 0x0fu, 0x60u, 0xc1u, 0xc3u};       // punpcklbw %xmm1,%xmm0; ret
    // H3 W424 real-FEX SSE4.1 min/max & CIR4 memcmp/minmax sequences (objdump + Intel silicon verified; -> 138 real-FEX exports!)
    const uint8_t VecPminsdCode[] = {0x66u, 0x0fu, 0x38u, 0x39u, 0xc1u, 0xc3u};   // pminsd %xmm1,%xmm0; ret
    const uint8_t VecPmaxsdCode[] = {0x66u, 0x0fu, 0x38u, 0x3du, 0xc1u, 0xc3u};   // pmaxsd %xmm1,%xmm0; ret
    const uint8_t VecPminudCode[] = {0x66u, 0x0fu, 0x38u, 0x3bu, 0xc1u, 0xc3u};   // pminud %xmm1,%xmm0; ret
    const uint8_t VecPmaxudCode[] = {0x66u, 0x0fu, 0x38u, 0x3fu, 0xc1u, 0xc3u};   // pmaxud %xmm1,%xmm0; ret
    const uint8_t VecPminuwCode[] = {0x66u, 0x0fu, 0x38u, 0x3au, 0xc1u, 0xc3u};   // pminuw %xmm1,%xmm0; ret
    const uint8_t VecPmaxuwCode[] = {0x66u, 0x0fu, 0x38u, 0x3eu, 0xc1u, 0xc3u};   // pmaxuw %xmm1,%xmm0; ret
    // H3 W425 real-FEX SSE2/SSE4.1 byte/word min/max sequences (objdump + Intel silicon verified; -> 144 real-FEX exports!)
    const uint8_t VecPminsbCode[] = {0x66u, 0x0fu, 0x38u, 0x38u, 0xc1u, 0xc3u};   // pminsb %xmm1,%xmm0; ret
    const uint8_t VecPmaxsbCode[] = {0x66u, 0x0fu, 0x38u, 0x3cu, 0xc1u, 0xc3u};   // pmaxsb %xmm1,%xmm0; ret
    const uint8_t VecPminswCode[] = {0x66u, 0x0fu, 0xeau, 0xc1u, 0xc3u};          // pminsw %xmm1,%xmm0; ret
    const uint8_t VecPmaxswCode[] = {0x66u, 0x0fu, 0xeeu, 0xc1u, 0xc3u};          // pmaxsw %xmm1,%xmm0; ret
    const uint8_t VecPminubCode[] = {0x66u, 0x0fu, 0xdau, 0xc1u, 0xc3u};          // pminub %xmm1,%xmm0; ret
    const uint8_t VecPmaxubCode[] = {0x66u, 0x0fu, 0xdeu, 0xc1u, 0xc3u};          // pmaxub %xmm1,%xmm0; ret
    // H3 W426 real-FEX CIR4 glibc/crypto/clamp idioms (objdump-verified; -> 150 unique real-FEX exports!)
    const uint8_t Cir4Strlen16Code[] = {
        0x66u, 0x0fu, 0xefu, 0xc9u,             // pxor %xmm1,%xmm1
        0xf3u, 0x0fu, 0x6fu, 0x07u,             // movdqu (%rdi),%xmm0
        0x66u, 0x0fu, 0x74u, 0xc1u,             // pcmpeqb %xmm1,%xmm0
        0x66u, 0x0fu, 0xd7u, 0xc0u,             // pmovmskb %xmm0,%eax
        0x85u, 0xc0u,                           // test %eax,%eax
        0x75u, 0x06u,                           // jne +6 (.Lhit)
        0xb8u, 0x10u, 0x00u, 0x00u, 0x00u,      // mov $16,%eax
        0xc3u,                                  // ret
        0x0fu, 0xbcu, 0xc0u,                    // .Lhit: bsf %eax,%eax
        0xc3u,                                  // ret
    };
    const uint8_t Cir4StrcmpByteCode[] = {
        0x0fu, 0xb6u, 0x07u,                    // movzbl (%rdi),%eax
        0x0fu, 0xb6u, 0x0eu,                    // movzbl (%rsi),%ecx
        0x29u, 0xc8u,                           // sub %ecx,%eax
        0x75u, 0x03u,                           // jne +3 (.Lret)
        0x31u, 0xc0u,                           // xor %eax,%eax
        0xc3u,                                  // ret
        0xc3u,                                  // .Lret: ret
    };
    const uint8_t Cir4Clamp3WayCode[] = {
        0x39u, 0xf7u,                           // cmp %esi,%edi
        0x7cu, 0x07u,                           // jl +7 (.Llo)
        0x39u, 0xd7u,                           // cmp %edx,%edi
        0x7fu, 0x06u,                           // jg +6 (.Lhi)
        0x89u, 0xf8u,                           // mov %edi,%eax
        0xc3u,                                  // ret
        0x89u, 0xf0u,                           // .Llo: mov %esi,%eax
        0xc3u,                                  // ret
        0x89u, 0xd0u,                           // .Lhi: mov %edx,%eax
        0xc3u,                                  // ret
    };
    const uint8_t Cir4Memcpy16Or8Code[] = {
        0x48u, 0x83u, 0xfau, 0x10u,             // cmp $16,%rdx
        0x72u, 0x09u,                           // jb +9 (.L8)
        0xf3u, 0x0fu, 0x6fu, 0x06u,             // movdqu (%rsi),%xmm0
        0xf3u, 0x0fu, 0x7fu, 0x07u,             // movdqu %xmm0,(%rdi)
        0xc3u,                                  // ret
        0x48u, 0x8bu, 0x06u,                    // .L8: mov (%rsi),%rax
        0x48u, 0x89u, 0x07u,                    // mov %rax,(%rdi)
        0xc3u,                                  // ret
    };
    const uint8_t Cir4Crc32BranchCode[] = {
        0xf2u, 0x0fu, 0x38u, 0xf1u, 0xc6u,      // crc32 %esi,%eax
        0x39u, 0xd0u,                           // cmp %edx,%eax
        0x74u, 0x03u,                           // je +3 (.Lok)
        0x31u, 0xc0u,                           // xor %eax,%eax
        0xc3u,                                  // ret
        0xb8u, 0x01u, 0x00u, 0x00u, 0x00u,      // .Lok: mov $1,%eax
        0xc3u,                                  // ret
    };
    // H3 W427: objdump-verified alignment-checked vector loads & wide unsigned div (0x360/0x3a0/0x3e0/0x420).
    const uint8_t MovapsLoadCode[] = {0x0fu, 0x28u, 0x07u, 0xc3u};              // movaps (%rdi),%xmm0; ret
    const uint8_t MovdqaLoadCode[] = {0x66u, 0x0fu, 0x6fu, 0x07u, 0xc3u};       // movdqa (%rdi),%xmm0; ret
    const uint8_t Udiv64WideCode[] = {0x48u, 0xf7u, 0xf1u, 0xc3u};              // div %rcx; ret
    const uint8_t Udiv32WideCode[] = {0xf7u, 0xf1u, 0xc3u};                     // div %ecx; ret
    // H3 W428: objdump-verified wide signed IDIV (0x960/0xa60).
    const uint8_t Idiv64WideCode[] = {0x48u, 0xf7u, 0xf9u, 0xc3u};              // idiv %rcx; ret
    const uint8_t Idiv32WideCode[] = {0xf7u, 0xf9u, 0xc3u};                     // idiv %ecx; ret
    // H3 W429: objdump-verified CIR4 store in B0 -> conditional movaps CheckAlign in B1 (0xaa0, 12B).
    const uint8_t Cir4AlignBranchCode[] = {
        0x48u, 0x89u, 0x0eu,                    // mov %rcx,(%rsi)
        0x85u, 0xd2u,                           // test %edx,%edx
        0x74u, 0x04u,                           // je +4 (.Lskip)
        0x0fu, 0x28u, 0x07u,                    // movaps (%rdi),%xmm0
        0xc3u,                                  // ret
        0xc3u,                                  // .Lskip: ret
    };
    const uint8_t Cir4BswapLoadStoreCode[] = {
        0x48u, 0x8bu, 0x07u,                    // mov (%rdi),%rax
        0x85u, 0xd2u,                           // test %edx,%edx
        0x74u, 0x03u,                           // je +3 (.Lskip)
        0x48u, 0x0fu, 0xc8u,                    // bswap %rax
        0x48u, 0x89u, 0x06u,                    // .Lskip: mov %rax,(%rsi)
        0xc3u,                                  // ret
    };
    const uint8_t Cir4MemcmpCode[] = {
        0xf3u, 0x0fu, 0x6fu, 0x07u,             // movdqu (%rdi),%xmm0
        0xf3u, 0x0fu, 0x6fu, 0x0eu,             // movdqu (%rsi),%xmm1
        0x66u, 0x0fu, 0x74u, 0xc1u,             // pcmpeqb %xmm1,%xmm0
        0x66u, 0x0fu, 0xd7u, 0xc0u,             // pmovmskb %xmm0,%eax
        0x3du, 0xffu, 0xffu, 0x00u, 0x00u,      // cmp $0xffff,%eax
        0x75u, 0x03u,                           // jne +3 (.Ldiff)
        0x31u, 0xc0u,                           // xor %eax,%eax
        0xc3u,                                  // ret
        0xb8u, 0x01u, 0x00u, 0x00u, 0x00u,      // .Ldiff: mov $1,%eax
        0xc3u,                                  // ret
    };
    const uint8_t Cir4MinMaxCode[] = {
        0x39u, 0xd1u,                           // cmp %edx,%ecx
        0x7du, 0x06u,                           // jge +6 (.Lmax)
        0x66u, 0x0fu, 0x38u, 0x39u, 0xc1u,      // pminsd %xmm1,%xmm0
        0xc3u,                                  // ret
        0x66u, 0x0fu, 0x38u, 0x3du, 0xc1u,      // .Lmax: pmaxsd %xmm1,%xmm0
        0xc3u,                                  // ret
    };
    // H3 W392 multi-block CIR4 regions (acyclic diamond + 4-iter bounded countdown loop)
    const uint8_t DiamondCode[] = {
        0x48u, 0x39u, 0xf7u,                                                                 // cmp rdi,rsi
        0x7du, 0x06u,                                                                        // jge +6 (.Lelse)
        0x48u, 0x83u, 0xc0u, 0x0au,                                                          // add rax,10
        0xebu, 0x04u,                                                                        // jmp +4 (.Ldone)
        0x48u, 0x83u, 0xe8u, 0x05u,                                                          // .Lelse: sub rax,5
        0xc3u,                                                                               // .Ldone: ret
    };
    const uint8_t LoopCode[] = {
        0x48u, 0x01u, 0xc8u,                                                                 // .Lloop: add rax,rcx
        0x48u, 0xffu, 0xc9u,                                                                 // dec rcx
        0x75u, 0xf8u,                                                                        // jne -8 (.Lloop)
        0xc3u,                                                                               // ret
    };
    // H3 W397 single-block real-FEX cold opcodes (total 26 positive exports: 21 CIR3 + 5 CIR4)
    const uint8_t SbbCode[] = {0x48u, 0x19u, 0xd8u, 0xc3u};                                  // sbb rax,rbx; ret
    const uint8_t IncDecCfCode[] = {0xf9u, 0x48u, 0xffu, 0xc0u, 0x48u, 0xffu, 0xcbu, 0xc3u}; // stc; inc rax; dec rbx; ret
    const uint8_t BswapCode[] = {0x48u, 0x0fu, 0xc8u, 0xc3u};                                // bswap rax; ret
    const uint8_t BtImmCode[] = {0x48u, 0x0fu, 0xbau, 0xe0u, 0x05u, 0xc3u};                  // bt rax,5; ret
    const uint8_t Div64Code[] = {0x31u, 0xd2u, 0x48u, 0xf7u, 0xf1u, 0xc3u};                  // xor edx,edx; div rcx; ret
    // H3 W397 multi-block CIR4 regions
    const uint8_t Cir4ImmCmpCode[] = {
        0x48u, 0x83u, 0xf8u, 0x10u,                                                          // cmp rax,0x10
        0x74u, 0x05u,                                                                        // je +5 (.Lhit)
        0x48u, 0x83u, 0xc3u, 0x01u,                                                          // add rbx,1
        0xc3u,                                                                               // ret
        0x48u, 0x83u, 0xc3u, 0x07u,                                                          // .Lhit: add rbx,7
        0xc3u,                                                                               // ret
    };
    const uint8_t Cir4MemDiamondCode[] = {
        0x48u, 0x39u, 0xf7u,                                                                 // cmp rdi,rsi
        0x74u, 0x04u,                                                                        // je +4 (.Lload)
        0x48u, 0x89u, 0x02u,                                                                 // mov [rdx],rax
        0xc3u,                                                                               // ret
        0x48u, 0x8bu, 0x02u,                                                                 // .Lload: mov rax,[rdx]
        0x48u, 0x83u, 0xc0u, 0x05u,                                                          // add rax,5
        0xc3u,                                                                               // ret
    };
    const uint8_t Cir4JrcxzCode[] = {
        0xe3u, 0x08u,                                                                        // jrcxz +8 (.Lzero)
        0x48u, 0xffu, 0xc9u,                                                                 // dec rcx
        0x48u, 0x83u, 0xc0u, 0x0au,                                                          // add rax,10
        0xc3u,                                                                               // ret
        0x48u, 0x83u, 0xc0u, 0x63u,                                                          // .Lzero: add rax,99
        0xc3u,                                                                               // ret
    };

    const uint64_t EntryAdd = S.CodeBase + 0x00u;
    const uint64_t EntryCond = S.CodeBase + 0x40u;
    const uint64_t EntryStore = S.CodeBase + 0x80u;
    const uint64_t EntryCqoClobber = S.CodeBase + 0xc0u;
    const uint64_t EntryCqoClean = S.CodeBase + 0x100u;
    const uint64_t EntryInval = S.CodeBase + 0x140u;
    const uint64_t EntryPushPop = S.CodeBase + 0x180u;
    const uint64_t EntryLea = S.CodeBase + 0x1c0u;
    const uint64_t EntryShlCl = S.CodeBase + 0x240u;
    const uint64_t EntryMultiStore = S.CodeBase + 0x280u;
    const uint64_t EntryCmov = S.CodeBase + 0x2c0u;
    const uint64_t EntryAdc = S.CodeBase + 0x300u;
    const uint64_t EntryImul = S.CodeBase + 0x340u;
    const uint64_t EntryMovsxd = S.CodeBase + 0x380u;
    const uint64_t EntryNegNot = S.CodeBase + 0x3c0u;
    const uint64_t EntryShrCl = S.CodeBase + 0x400u;
    const uint64_t EntrySetne = S.CodeBase + 0x440u;
    const uint64_t EntryDiamond = S.CodeBase + 0x500u;
    const uint64_t EntryLoop = S.CodeBase + 0x540u;
    const uint64_t EntrySbb = S.CodeBase + 0x580u;
    const uint64_t EntryIncDecCf = S.CodeBase + 0x5c0u;
    const uint64_t EntryBswap = S.CodeBase + 0x600u;
    const uint64_t EntryBtImm = S.CodeBase + 0x640u;
    const uint64_t EntryDiv64 = S.CodeBase + 0x680u;
    const uint64_t EntryCir4ImmCmp = S.CodeBase + 0x700u;
    const uint64_t EntryCir4MemDiamond = S.CodeBase + 0x740u;
    const uint64_t EntryCir4Jrcxz = S.CodeBase + 0x780u;
    const uint64_t EntryTestZSete = S.CodeBase + 0x7c0u;
    const uint64_t EntryAdcSetc = S.CodeBase + 0x800u;
    const uint64_t EntrySbbSetb = S.CodeBase + 0x840u;
    const uint64_t EntryOrLshl = S.CodeBase + 0x880u;
    const uint64_t EntryOrLshr = S.CodeBase + 0x8c0u;
    const uint64_t EntryBfxil = S.CodeBase + 0x900u;
    const uint64_t EntryAdcZero = S.CodeBase + 0x940u;
    const uint64_t EntryAndShift = S.CodeBase + 0x980u;
    const uint64_t EntryXorShift = S.CodeBase + 0x9c0u;
    const uint64_t EntryXornShift = S.CodeBase + 0xa00u;
    const uint64_t EntryUMull = S.CodeBase + 0xa40u;
    const uint64_t EntrySMull = S.CodeBase + 0xa80u;
    const uint64_t EntryRolRax1 = S.CodeBase + 0xac0u;
    const uint64_t EntryRorEax5 = S.CodeBase + 0xb00u;
    const uint64_t EntryRolRaxCl = S.CodeBase + 0xb40u;
    const uint64_t EntryRorAlCl = S.CodeBase + 0xb80u;
    const uint64_t EntryLoadPlain = S.CodeBase + 0xbc0u;
    const uint64_t EntryLoadDisp = S.CodeBase + 0xc00u;
    const uint64_t EntryXchgMem = S.CodeBase + 0xc40u;
    const uint64_t EntryLockXadd = S.CodeBase + 0xc80u;
    const uint64_t EntryLockCas = S.CodeBase + 0xcc0u;
    const uint64_t EntryLockAdd = S.CodeBase + 0xd00u;
    const uint64_t EntryLockSub = S.CodeBase + 0xd40u;
    const uint64_t EntryLockAnd = S.CodeBase + 0xd80u;
    const uint64_t EntryLockOr = S.CodeBase + 0xdc0u;
    const uint64_t EntryLockXor = S.CodeBase + 0xe00u;
    const uint64_t EntryVecPandn = S.CodeBase + 0xe40u;
    const uint64_t EntryVecZeroScan = S.CodeBase + 0xe80u;
    const uint64_t EntryVecShiftLL = S.CodeBase + 0xec0u;
    const uint64_t EntryVecPsrad = S.CodeBase + 0xf00u;
    const uint64_t EntryVecMinMax = S.CodeBase + 0xf40u;
    const uint64_t EntryVecPalignr = S.CodeBase + 0xf80u;
    const uint64_t EntryVecPcmpgtb = S.CodeBase + 0x480u;
    const uint64_t EntryVecPcmpgtd = S.CodeBase + 0x490u;
    const uint64_t EntryVecPcmpeqd = S.CodeBase + 0x4a0u;
    const uint64_t EntryVecPabsd = S.CodeBase + 0x4b0u;
    const uint64_t EntryVecPabsw = S.CodeBase + 0x4c0u;
    const uint64_t EntryVecPshufd = S.CodeBase + 0xfc0u;
    const uint64_t EntryVecPmullw = S.CodeBase + 0x200u;
    const uint64_t EntryVecPmulld = S.CodeBase + 0x210u;
    const uint64_t EntryVecPaddusb = S.CodeBase + 0x220u;
    const uint64_t EntryVecPsubsb = S.CodeBase + 0x230u;
    const uint64_t EntryVecPaddsw = S.CodeBase + 0x4d0u;
    const uint64_t EntryVecPsubusw = S.CodeBase + 0x4e0u;
    const uint64_t EntryVecPshufb = S.CodeBase + 0x10u;
    const uint64_t EntryVecPsllwR = S.CodeBase + 0x50u;
    const uint64_t EntryVecPsrlwR = S.CodeBase + 0x90u;
    const uint64_t EntryVecPackuswb = S.CodeBase + 0xd0u;
    const uint64_t EntryVecPmulhw = S.CodeBase + 0x110u;
    const uint64_t EntryVecPavgb = S.CodeBase + 0x150u;
    const uint64_t EntryVecPmovsxbw = S.CodeBase + 0x190u;
    const uint64_t EntryVecPmovzxwd = S.CodeBase + 0x1d0u;
    const uint64_t EntryVecPmovzxbw = S.CodeBase + 0x250u;
    const uint64_t EntryVecPmuludq = S.CodeBase + 0x290u;
    const uint64_t EntryVecPmuldq = S.CodeBase + 0x2d0u;
    const uint64_t EntryVecPsadbw = S.CodeBase + 0x310u;
    const uint64_t EntryCrc32l = S.CodeBase + 0x350u;
    const uint64_t EntryCrc32q = S.CodeBase + 0x390u;
    const uint64_t EntryPclmul00 = S.CodeBase + 0x3d0u;
    const uint64_t EntryPclmul11 = S.CodeBase + 0x410u;
    const uint64_t EntryVecPhaddw = S.CodeBase + 0x450u;
    const uint64_t EntryVecPhaddd = S.CodeBase + 0x590u;
    const uint64_t EntryAesEnc = S.CodeBase + 0x5d0u;
    const uint64_t EntryAesEncLast = S.CodeBase + 0x610u;
    const uint64_t EntryAesDec = S.CodeBase + 0x650u;
    const uint64_t EntryAesDecLast = S.CodeBase + 0x690u;
    const uint64_t EntryAesImc = S.CodeBase + 0x6a0u;
    const uint64_t EntryAesKeyGen = S.CodeBase + 0x6b0u;
    const uint64_t EntrySha1Rnds4 = S.CodeBase + 0x4f0u;
    const uint64_t EntrySha1NextE = S.CodeBase + 0x5a0u;
    const uint64_t EntrySha1Msg1 = S.CodeBase + 0x6c0u;
    const uint64_t EntrySha1Msg2 = S.CodeBase + 0x6d0u;
    const uint64_t EntrySha256Msg1 = S.CodeBase + 0x6e0u;
    const uint64_t EntrySha256Msg2 = S.CodeBase + 0x6f0u;
    const uint64_t EntryVecDquAddStore = S.CodeBase + 0x7d0u;
    const uint64_t EntryVecQXorStore = S.CodeBase + 0x810u;
    const uint64_t EntryVecDLoadStore = S.CodeBase + 0x850u;
    const uint64_t EntryVecDquScaled = S.CodeBase + 0x890u;
    const uint64_t EntryVecUpsCopy = S.CodeBase + 0x8d0u;
    const uint64_t EntryVecDquRoundTrip = S.CodeBase + 0x920u;
    const uint64_t EntryVecMovmskps = S.CodeBase + 0x950u;
    const uint64_t EntryVecMovmskpd = S.CodeBase + 0x990u;
    const uint64_t EntryVecMovddup = S.CodeBase + 0x9d0u;
    const uint64_t EntryVecMovntdqa = S.CodeBase + 0xa10u;
    const uint64_t EntryVecMovlpsLoad = S.CodeBase + 0xa50u;
    const uint64_t EntryVecMovhpsStore = S.CodeBase + 0xa90u;
    const uint64_t EntryMovntdq = S.CodeBase + 0xad0u;
    const uint64_t EntryMovntps = S.CodeBase + 0xb10u;
    const uint64_t EntryMovnti64 = S.CodeBase + 0xb50u;
    const uint64_t EntryMovnti32 = S.CodeBase + 0xb90u;
    const uint64_t EntryLockCmpxchg8b = S.CodeBase + 0xbd0u;
    const uint64_t EntryLockCmpxchg16b = S.CodeBase + 0xc10u;
    const uint64_t EntryCir4Memchr = S.CodeBase + 0xc50u;
    const uint64_t EntryCir4CasBranch = S.CodeBase + 0xc90u;
    const uint64_t EntryCir4VecStoreDiamond = S.CodeBase + 0xcd0u;
    const uint64_t EntryVecPmulhrsw = S.CodeBase + 0xd10u;
    const uint64_t EntryVecPhaddsw = S.CodeBase + 0xd50u;
    const uint64_t EntryVecPhsubsw = S.CodeBase + 0xd90u;
    const uint64_t EntryVecPabsb = S.CodeBase + 0xdd0u;
    const uint64_t EntryVecPabswW423 = S.CodeBase + 0xe10u;
    const uint64_t EntryVecPabsdW423 = S.CodeBase + 0xe50u;
    const uint64_t EntryVecPmulldW423 = S.CodeBase + 0xe90u;
    const uint64_t EntryVecPmullwW423 = S.CodeBase + 0xed0u;
    const uint64_t EntryVecPunpcklbw = S.CodeBase + 0xf10u;
    const uint64_t EntryVecPminsd = S.CodeBase + 0xf50u;
    const uint64_t EntryVecPmaxsd = S.CodeBase + 0xf90u;
    const uint64_t EntryVecPminud = S.CodeBase + 0xfd0u;
    const uint64_t EntryVecPmaxud = S.CodeBase + 0x710u;
    const uint64_t EntryVecPminuw = S.CodeBase + 0x760u;
    const uint64_t EntryVecPmaxuw = S.CodeBase + 0x790u;
    const uint64_t EntryCir4Memcmp = S.CodeBase + 0x510u;
    const uint64_t EntryCir4MinMax = S.CodeBase + 0x550u;
    const uint64_t EntryVecPminsb = S.CodeBase + 0x020u;
    const uint64_t EntryVecPmaxsb = S.CodeBase + 0x060u;
    const uint64_t EntryVecPminsw = S.CodeBase + 0x0a0u;
    const uint64_t EntryVecPmaxsw = S.CodeBase + 0x0e0u;
    const uint64_t EntryVecPminub = S.CodeBase + 0x120u;
    const uint64_t EntryVecPmaxub = S.CodeBase + 0x160u;
    const uint64_t EntryCir4Strlen16 = S.CodeBase + 0x198u;
    const uint64_t EntryCir4StrcmpByte = S.CodeBase + 0x1d8u;
    const uint64_t EntryCir4Clamp3Way = S.CodeBase + 0x258u;
    const uint64_t EntryCir4Memcpy16Or8 = S.CodeBase + 0x298u;
    const uint64_t EntryCir4Crc32Branch = S.CodeBase + 0x2d8u;
    const uint64_t EntryCir4BswapLoadStore = S.CodeBase + 0x318u;
    const uint64_t EntryMovapsLoad = S.CodeBase + 0x360u;
    const uint64_t EntryMovdqaLoad = S.CodeBase + 0x3a0u;
    const uint64_t EntryUdiv64Wide = S.CodeBase + 0x3e0u;
    const uint64_t EntryUdiv32Wide = S.CodeBase + 0x420u;
    const uint64_t EntryIdiv64Wide = S.CodeBase + 0x960u;
    const uint64_t EntryIdiv32Wide = S.CodeBase + 0xa60u;
    const uint64_t EntryCir4AlignBranch = S.CodeBase + 0xaa0u;
    std::memcpy(S.CodePage + 0x00u, AddRetCode, sizeof(AddRetCode));
    std::memcpy(S.CodePage + 0x40u, CondCode, sizeof(CondCode));
    std::memcpy(S.CodePage + 0x80u, StoreRetCode, sizeof(StoreRetCode));
    std::memcpy(S.CodePage + 0xc0u, CqoClobberCode, sizeof(CqoClobberCode));
    std::memcpy(S.CodePage + 0x100u, CqoCleanCode, sizeof(CqoCleanCode));
    std::memcpy(S.CodePage + 0x140u, AddRetCode, sizeof(AddRetCode));
    std::memcpy(S.CodePage + 0x180u, PushPopCode, sizeof(PushPopCode));
    std::memcpy(S.CodePage + 0x1c0u, LeaCode, sizeof(LeaCode));
    std::memcpy(S.CodePage + 0x240u, ShlClCode, sizeof(ShlClCode));
    std::memcpy(S.CodePage + 0x280u, MultiStoreCode, sizeof(MultiStoreCode));
    std::memcpy(S.CodePage + 0x2c0u, CmovCode, sizeof(CmovCode));
    std::memcpy(S.CodePage + 0x300u, AdcRetCode, sizeof(AdcRetCode));
    std::memcpy(S.CodePage + 0x340u, ImulRetCode, sizeof(ImulRetCode));
    std::memcpy(S.CodePage + 0x380u, MovsxdRetCode, sizeof(MovsxdRetCode));
    std::memcpy(S.CodePage + 0x3c0u, NegNotRetCode, sizeof(NegNotRetCode));
    std::memcpy(S.CodePage + 0x400u, ShrClCode, sizeof(ShrClCode));
    std::memcpy(S.CodePage + 0x440u, SetneRetCode, sizeof(SetneRetCode));
    std::memcpy(S.CodePage + 0x500u, DiamondCode, sizeof(DiamondCode));
    std::memcpy(S.CodePage + 0x540u, LoopCode, sizeof(LoopCode));
    std::memcpy(S.CodePage + 0x580u, SbbCode, sizeof(SbbCode));
    std::memcpy(S.CodePage + 0x5c0u, IncDecCfCode, sizeof(IncDecCfCode));
    std::memcpy(S.CodePage + 0x600u, BswapCode, sizeof(BswapCode));
    std::memcpy(S.CodePage + 0x640u, BtImmCode, sizeof(BtImmCode));
    std::memcpy(S.CodePage + 0x680u, Div64Code, sizeof(Div64Code));
    std::memcpy(S.CodePage + 0x700u, Cir4ImmCmpCode, sizeof(Cir4ImmCmpCode));
    std::memcpy(S.CodePage + 0x740u, Cir4MemDiamondCode, sizeof(Cir4MemDiamondCode));
    std::memcpy(S.CodePage + 0x780u, Cir4JrcxzCode, sizeof(Cir4JrcxzCode));
    std::memcpy(S.CodePage + 0x7c0u, TestZSeteCode, sizeof(TestZSeteCode));
    std::memcpy(S.CodePage + 0x800u, AdcSetcCode, sizeof(AdcSetcCode));
    std::memcpy(S.CodePage + 0x840u, SbbSetbCode, sizeof(SbbSetbCode));
    std::memcpy(S.CodePage + 0x880u, OrLshlCode, sizeof(OrLshlCode));
    std::memcpy(S.CodePage + 0x8c0u, OrLshrCode, sizeof(OrLshrCode));
    std::memcpy(S.CodePage + 0x900u, BfxilCode, sizeof(BfxilCode));
    std::memcpy(S.CodePage + 0x940u, AdcZeroCode, sizeof(AdcZeroCode));
    std::memcpy(S.CodePage + 0x980u, AndShiftCode, sizeof(AndShiftCode));
    std::memcpy(S.CodePage + 0x9c0u, XorShiftCode, sizeof(XorShiftCode));
    std::memcpy(S.CodePage + 0xa00u, XornShiftCode, sizeof(XornShiftCode));
    std::memcpy(S.CodePage + 0xa40u, UMullCode, sizeof(UMullCode));
    std::memcpy(S.CodePage + 0xa80u, SMullCode, sizeof(SMullCode));
    std::memcpy(S.CodePage + 0xac0u, RolRax1Code, sizeof(RolRax1Code));
    std::memcpy(S.CodePage + 0xb00u, RorEax5Code, sizeof(RorEax5Code));
    std::memcpy(S.CodePage + 0xb40u, RolRaxClCode, sizeof(RolRaxClCode));
    std::memcpy(S.CodePage + 0xb80u, RorAlClCode, sizeof(RorAlClCode));
    std::memcpy(S.CodePage + 0xbc0u, LoadPlainCode, sizeof(LoadPlainCode));
    std::memcpy(S.CodePage + 0xc00u, LoadDispCode, sizeof(LoadDispCode));
    std::memcpy(S.CodePage + 0xc40u, XchgMemCode, sizeof(XchgMemCode));
    std::memcpy(S.CodePage + 0xc80u, LockXaddCode, sizeof(LockXaddCode));
    std::memcpy(S.CodePage + 0xcc0u, LockCasCode, sizeof(LockCasCode));
    std::memcpy(S.CodePage + 0xd00u, LockAddCode, sizeof(LockAddCode));
    std::memcpy(S.CodePage + 0xd40u, LockSubCode, sizeof(LockSubCode));
    std::memcpy(S.CodePage + 0xd80u, LockAndCode, sizeof(LockAndCode));
    std::memcpy(S.CodePage + 0xdc0u, LockOrCode, sizeof(LockOrCode));
    std::memcpy(S.CodePage + 0xe00u, LockXorCode, sizeof(LockXorCode));
    std::memcpy(S.CodePage + 0xe40u, VecPandnCode, sizeof(VecPandnCode));
    std::memcpy(S.CodePage + 0xe80u, VecZeroScanCode, sizeof(VecZeroScanCode));
    std::memcpy(S.CodePage + 0xec0u, VecShiftLLCode, sizeof(VecShiftLLCode));
    std::memcpy(S.CodePage + 0xf00u, VecPsradCode, sizeof(VecPsradCode));
    std::memcpy(S.CodePage + 0xf40u, VecMinMaxCode, sizeof(VecMinMaxCode));
    std::memcpy(S.CodePage + 0xf80u, VecPalignrCode, sizeof(VecPalignrCode));
    std::memcpy(S.CodePage + 0x480u, VecPcmpgtbCode, sizeof(VecPcmpgtbCode));
    std::memcpy(S.CodePage + 0x490u, VecPcmpgtdCode, sizeof(VecPcmpgtdCode));
    std::memcpy(S.CodePage + 0x4a0u, VecPcmpeqdCode, sizeof(VecPcmpeqdCode));
    std::memcpy(S.CodePage + 0x4b0u, VecPabsdCode, sizeof(VecPabsdCode));
    std::memcpy(S.CodePage + 0x4c0u, VecPabswCode, sizeof(VecPabswCode));
    std::memcpy(S.CodePage + 0xfc0u, VecPshufdCode, sizeof(VecPshufdCode));
    std::memcpy(S.CodePage + 0x200u, VecPmullwCode, sizeof(VecPmullwCode));
    std::memcpy(S.CodePage + 0x210u, VecPmulldCode, sizeof(VecPmulldCode));
    std::memcpy(S.CodePage + 0x220u, VecPaddusbCode, sizeof(VecPaddusbCode));
    std::memcpy(S.CodePage + 0x230u, VecPsubsbCode, sizeof(VecPsubsbCode));
    std::memcpy(S.CodePage + 0x4d0u, VecPaddswCode, sizeof(VecPaddswCode));
    std::memcpy(S.CodePage + 0x4e0u, VecPsubuswCode, sizeof(VecPsubuswCode));
    std::memcpy(S.CodePage + 0x10u, VecPshufbCode, sizeof(VecPshufbCode));
    std::memcpy(S.CodePage + 0x50u, VecPsllwRCode, sizeof(VecPsllwRCode));
    std::memcpy(S.CodePage + 0x90u, VecPsrlwRCode, sizeof(VecPsrlwRCode));
    std::memcpy(S.CodePage + 0xd0u, VecPackuswbCode, sizeof(VecPackuswbCode));
    std::memcpy(S.CodePage + 0x110u, VecPmulhwCode, sizeof(VecPmulhwCode));
    std::memcpy(S.CodePage + 0x150u, VecPavgbCode, sizeof(VecPavgbCode));
    std::memcpy(S.CodePage + 0x190u, VecPmovsxbwCode, sizeof(VecPmovsxbwCode));
    std::memcpy(S.CodePage + 0x1d0u, VecPmovzxwdCode, sizeof(VecPmovzxwdCode));
    std::memcpy(S.CodePage + 0x250u, VecPmovzxbwCode, sizeof(VecPmovzxbwCode));
    std::memcpy(S.CodePage + 0x290u, VecPmuludqCode, sizeof(VecPmuludqCode));
    std::memcpy(S.CodePage + 0x2d0u, VecPmuldqCode, sizeof(VecPmuldqCode));
    std::memcpy(S.CodePage + 0x310u, VecPsadbwCode, sizeof(VecPsadbwCode));
    std::memcpy(S.CodePage + 0x350u, Crc32lCode, sizeof(Crc32lCode));
    std::memcpy(S.CodePage + 0x390u, Crc32qCode, sizeof(Crc32qCode));
    std::memcpy(S.CodePage + 0x3d0u, Pclmul00Code, sizeof(Pclmul00Code));
    std::memcpy(S.CodePage + 0x410u, Pclmul11Code, sizeof(Pclmul11Code));
    std::memcpy(S.CodePage + 0x450u, VecPhaddwCode, sizeof(VecPhaddwCode));
    std::memcpy(S.CodePage + 0x590u, VecPhadddCode, sizeof(VecPhadddCode));
    std::memcpy(S.CodePage + 0x5d0u, AesEncCode, sizeof(AesEncCode));
    std::memcpy(S.CodePage + 0x610u, AesEncLastCode, sizeof(AesEncLastCode));
    std::memcpy(S.CodePage + 0x650u, AesDecCode, sizeof(AesDecCode));
    std::memcpy(S.CodePage + 0x690u, AesDecLastCode, sizeof(AesDecLastCode));
    std::memcpy(S.CodePage + 0x6a0u, AesImcCode, sizeof(AesImcCode));
    std::memcpy(S.CodePage + 0x6b0u, AesKeyGenCode, sizeof(AesKeyGenCode));
    std::memcpy(S.CodePage + 0x4f0u, Sha1Rnds4Code, sizeof(Sha1Rnds4Code));
    std::memcpy(S.CodePage + 0x5a0u, Sha1NextECode, sizeof(Sha1NextECode));
    std::memcpy(S.CodePage + 0x6c0u, Sha1Msg1Code, sizeof(Sha1Msg1Code));
    std::memcpy(S.CodePage + 0x6d0u, Sha1Msg2Code, sizeof(Sha1Msg2Code));
    std::memcpy(S.CodePage + 0x6e0u, Sha256Msg1Code, sizeof(Sha256Msg1Code));
    std::memcpy(S.CodePage + 0x6f0u, Sha256Msg2Code, sizeof(Sha256Msg2Code));
    std::memcpy(S.CodePage + 0x7d0u, VecDquAddStoreCode, sizeof(VecDquAddStoreCode));
    std::memcpy(S.CodePage + 0x810u, VecQXorStoreCode, sizeof(VecQXorStoreCode));
    std::memcpy(S.CodePage + 0x850u, VecDLoadStoreCode, sizeof(VecDLoadStoreCode));
    std::memcpy(S.CodePage + 0x890u, VecDquScaledCode, sizeof(VecDquScaledCode));
    std::memcpy(S.CodePage + 0x8d0u, VecUpsCopyCode, sizeof(VecUpsCopyCode));
    std::memcpy(S.CodePage + 0x920u, VecDquRoundTripCode, sizeof(VecDquRoundTripCode));
    std::memcpy(S.CodePage + 0x950u, VecMovmskpsCode, sizeof(VecMovmskpsCode));
    std::memcpy(S.CodePage + 0x990u, VecMovmskpdCode, sizeof(VecMovmskpdCode));
    std::memcpy(S.CodePage + 0x9d0u, VecMovddupCode, sizeof(VecMovddupCode));
    std::memcpy(S.CodePage + 0xa10u, VecMovntdqaCode, sizeof(VecMovntdqaCode));
    std::memcpy(S.CodePage + 0xa50u, VecMovlpsLoadCode, sizeof(VecMovlpsLoadCode));
    std::memcpy(S.CodePage + 0xa90u, VecMovhpsStoreCode, sizeof(VecMovhpsStoreCode));
    std::memcpy(S.CodePage + 0xad0u, MovntdqCode, sizeof(MovntdqCode));
    std::memcpy(S.CodePage + 0xb10u, MovntpsCode, sizeof(MovntpsCode));
    std::memcpy(S.CodePage + 0xb50u, Movnti64Code, sizeof(Movnti64Code));
    std::memcpy(S.CodePage + 0xb90u, Movnti32Code, sizeof(Movnti32Code));
    std::memcpy(S.CodePage + 0xbd0u, LockCmpxchg8bCode, sizeof(LockCmpxchg8bCode));
    std::memcpy(S.CodePage + 0xc10u, LockCmpxchg16bCode, sizeof(LockCmpxchg16bCode));
    std::memcpy(S.CodePage + 0xc50u, Cir4MemchrCode, sizeof(Cir4MemchrCode));
    std::memcpy(S.CodePage + 0xc90u, Cir4CasBranchCode, sizeof(Cir4CasBranchCode));
    std::memcpy(S.CodePage + 0xcd0u, Cir4VecStoreDiamondCode, sizeof(Cir4VecStoreDiamondCode));
    std::memcpy(S.CodePage + 0xd10u, VecPmulhrswCode, sizeof(VecPmulhrswCode));
    std::memcpy(S.CodePage + 0xd50u, VecPhaddswCode, sizeof(VecPhaddswCode));
    std::memcpy(S.CodePage + 0xd90u, VecPhsubswCode, sizeof(VecPhsubswCode));
    std::memcpy(S.CodePage + 0xdd0u, VecPabsbCode, sizeof(VecPabsbCode));
    std::memcpy(S.CodePage + 0xe10u, VecPabswW423Code, sizeof(VecPabswW423Code));
    std::memcpy(S.CodePage + 0xe50u, VecPabsdW423Code, sizeof(VecPabsdW423Code));
    std::memcpy(S.CodePage + 0xe90u, VecPmulldW423Code, sizeof(VecPmulldW423Code));
    std::memcpy(S.CodePage + 0xed0u, VecPmullwW423Code, sizeof(VecPmullwW423Code));
    std::memcpy(S.CodePage + 0xf10u, VecPunpcklbwCode, sizeof(VecPunpcklbwCode));
    std::memcpy(S.CodePage + 0xf50u, VecPminsdCode, sizeof(VecPminsdCode));
    std::memcpy(S.CodePage + 0xf90u, VecPmaxsdCode, sizeof(VecPmaxsdCode));
    std::memcpy(S.CodePage + 0xfd0u, VecPminudCode, sizeof(VecPminudCode));
    std::memcpy(S.CodePage + 0x710u, VecPmaxudCode, sizeof(VecPmaxudCode));
    std::memcpy(S.CodePage + 0x760u, VecPminuwCode, sizeof(VecPminuwCode));
    std::memcpy(S.CodePage + 0x790u, VecPmaxuwCode, sizeof(VecPmaxuwCode));
    std::memcpy(S.CodePage + 0x510u, Cir4MemcmpCode, sizeof(Cir4MemcmpCode));
    std::memcpy(S.CodePage + 0x550u, Cir4MinMaxCode, sizeof(Cir4MinMaxCode));
    std::memcpy(S.CodePage + 0x020u, VecPminsbCode, sizeof(VecPminsbCode));
    std::memcpy(S.CodePage + 0x060u, VecPmaxsbCode, sizeof(VecPmaxsbCode));
    std::memcpy(S.CodePage + 0x0a0u, VecPminswCode, sizeof(VecPminswCode));
    std::memcpy(S.CodePage + 0x0e0u, VecPmaxswCode, sizeof(VecPmaxswCode));
    std::memcpy(S.CodePage + 0x120u, VecPminubCode, sizeof(VecPminubCode));
    std::memcpy(S.CodePage + 0x160u, VecPmaxubCode, sizeof(VecPmaxubCode));
    std::memcpy(S.CodePage + 0x198u, Cir4Strlen16Code, sizeof(Cir4Strlen16Code));
    std::memcpy(S.CodePage + 0x1d8u, Cir4StrcmpByteCode, sizeof(Cir4StrcmpByteCode));
    std::memcpy(S.CodePage + 0x258u, Cir4Clamp3WayCode, sizeof(Cir4Clamp3WayCode));
    std::memcpy(S.CodePage + 0x298u, Cir4Memcpy16Or8Code, sizeof(Cir4Memcpy16Or8Code));
    std::memcpy(S.CodePage + 0x2d8u, Cir4Crc32BranchCode, sizeof(Cir4Crc32BranchCode));
    std::memcpy(S.CodePage + 0x318u, Cir4BswapLoadStoreCode, sizeof(Cir4BswapLoadStoreCode));
    std::memcpy(S.CodePage + 0x360u, MovapsLoadCode, sizeof(MovapsLoadCode));
    std::memcpy(S.CodePage + 0x3a0u, MovdqaLoadCode, sizeof(MovdqaLoadCode));
    std::memcpy(S.CodePage + 0x3e0u, Udiv64WideCode, sizeof(Udiv64WideCode));
    std::memcpy(S.CodePage + 0x420u, Udiv32WideCode, sizeof(Udiv32WideCode));
    std::memcpy(S.CodePage + 0x960u, Idiv64WideCode, sizeof(Idiv64WideCode));
    std::memcpy(S.CodePage + 0xa60u, Idiv32WideCode, sizeof(Idiv32WideCode));
    std::memcpy(S.CodePage + 0xaa0u, Cir4AlignBranchCode, sizeof(Cir4AlignBranchCode));

    struct LocalSigDelegator final : public FEXCore::SignalDelegator {};
    struct LocalSysHandler final : public FEXCore::HLE::SyscallHandler {
      uint64_t Base {0};
      void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
      FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
          FEXCore::Core::InternalThreadState*, uint64_t Address) override {
        if (Address >= Base && Address - Base < 4096ULL) {
          return {Base, 4096ULL, false};
        }
        return {0, 0, false};
      }
      std::optional<FEXCore::ExecutableFileSectionInfo>
      LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t) override {
        return std::nullopt;
      }
    };

    LocalSigDelegator SigDel;
    LocalSysHandler SysH;
    SysH.Base = S.CodeBase;
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    FEXCore::HostFeatures HF = FEX::FetchHostFeatures();
    FEX::ApplyWasmHostFeatures(HF);
    HF.SupportsCodeByteValidation = false;
    auto CirCtx = FEXCore::Context::Context::CreateNewContext(HF);
    CirCtx->SetSignalDelegator(&SigDel);
    CirCtx->SetSyscallHandler(&SysH);
    CHECK(CirCtx->InitCore());
    auto* CirCtxImpl = static_cast<FEXCore::Context::ContextImpl*>(CirCtx.get());
    auto* CirThread = CirCtx->CreateThread();
    CHECK(CirThread && CirThread->PassManager && CirThread->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*CirThread->PassManager);
    static FEXCore::Core::CPUState::gdt_segment CirGdt[32] {};
    {
      auto* TF = CirThread->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = CirGdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = CirGdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      auto* CS = FEXCore::Core::CPUState::GetSegmentFromIndex(TF->State, TF->State.cs_idx);
      FEXCore::Core::CPUState::SetGDTBase(CS, 0);
      FEXCore::Core::CPUState::SetGDTLimit(CS, 0xfffffu);
      TF->State.cs_cached = FEXCore::Core::CPUState::CalculateGDTBase(*CS);
      CS->L = 1;
      CS->D = 0;
    }

    auto ExportFn = [&](uint64_t EntryPC, uint32_t CodeLen) -> Wafex::ColdIR::ColdIR2BExportResult {
      CirThread->CurrentFrame->State.rip = EntryPC;
      CirThread->FrontendDecoder->SetupDecodeInstructionsAtEntry(CirThread, EntryPC, 8u);
      auto Gen = CirCtxImpl->GenerateIR(CirThread, EntryPC, false, 8u);
      CHECK(Gen.IRView && Gen.IRView->PostRA());
      Wafex::ColdIR::ColdIR2BExportInput In;
      In.EntryRIP = EntryPC;
      In.GuestCodeBytes = CodeLen;
      In.ExpectedGuestInsns = static_cast<uint32_t>(Gen.TotalInstructions);
      In.CodePageWritable = false;
      In.HasTrapFlag = false;
      In.NamedVectorConstants = CirThread->CurrentFrame->Pointers.NamedVectorConstants;
      return Wafex::ColdIR::ExportPostRAToCIR2B(*Gen.IRView, In);
    };

    bool AllExportsOk = true;
    auto CheckExp = [&](const char* Name, const Wafex::ColdIR::ColdIR2BExportResult& Exp) {
      if (!Exp.Success || Exp.Cir3Bytes.size() < WAFEX_CIR_SIDECAR_MIN_BLOB) {
        std::fprintf(stderr, "[FAIL] CIR export %s rejected: reason=%s op=%s bytes=%zu\n",
                     Name, Exp.RejectReason.c_str(), Exp.RejectOpName.c_str(), Exp.Cir3Bytes.size());
        AllExportsOk = false;
      }
    };
    const auto AddExp = ExportFn(EntryAdd, sizeof(AddRetCode));
    CheckExp("Add", AddExp);
    const auto CondExp = ExportFn(EntryCond, sizeof(CondCode));
    CheckExp("Cond", CondExp);
    const auto StoreExp = ExportFn(EntryStore, sizeof(StoreRetCode));
    CheckExp("Store", StoreExp);
    const auto CqoClobberExp = ExportFn(EntryCqoClobber, sizeof(CqoClobberCode));
    CheckExp("CqoClobber", CqoClobberExp);
    const auto CqoCleanExp = ExportFn(EntryCqoClean, sizeof(CqoCleanCode));
    CheckExp("CqoClean", CqoCleanExp);
    const auto InvalExp = ExportFn(EntryInval, sizeof(AddRetCode));
    CheckExp("Inval", InvalExp);
    const auto PushPopExp = ExportFn(EntryPushPop, sizeof(PushPopCode));
    CheckExp("PushPop", PushPopExp);
    const auto LeaExp = ExportFn(EntryLea, sizeof(LeaCode));
    CheckExp("Lea", LeaExp);
    const auto ShlClExp = ExportFn(EntryShlCl, sizeof(ShlClCode));
    CheckExp("ShlCl", ShlClExp);
    const auto MultiStoreExp = ExportFn(EntryMultiStore, sizeof(MultiStoreCode));
    CheckExp("MultiStore", MultiStoreExp);
    const auto CmovExp = ExportFn(EntryCmov, sizeof(CmovCode));
    CheckExp("Cmov", CmovExp);
    const auto AdcExp = ExportFn(EntryAdc, sizeof(AdcRetCode));
    CheckExp("Adc", AdcExp);
    const auto ImulExp = ExportFn(EntryImul, sizeof(ImulRetCode));
    CheckExp("Imul", ImulExp);
    const auto MovsxdExp = ExportFn(EntryMovsxd, sizeof(MovsxdRetCode));
    CheckExp("Movsxd", MovsxdExp);
    const auto NegNotExp = ExportFn(EntryNegNot, sizeof(NegNotRetCode));
    CheckExp("NegNot", NegNotExp);
    const auto ShrClExp = ExportFn(EntryShrCl, sizeof(ShrClCode));
    CheckExp("ShrCl", ShrClExp);
    const auto SetneExp = ExportFn(EntrySetne, sizeof(SetneRetCode));
    CheckExp("Setne", SetneExp);
    const auto SbbExp = ExportFn(EntrySbb, sizeof(SbbCode));
    CheckExp("Sbb", SbbExp);
    const auto IncDecCfExp = ExportFn(EntryIncDecCf, sizeof(IncDecCfCode));
    CheckExp("IncDecCf", IncDecCfExp);
    const auto BswapExp = ExportFn(EntryBswap, sizeof(BswapCode));
    CheckExp("Bswap", BswapExp);
    const auto BtImmExp = ExportFn(EntryBtImm, sizeof(BtImmCode));
    CheckExp("BtImm", BtImmExp);
    const auto Div64Exp = ExportFn(EntryDiv64, sizeof(Div64Code));
    CheckExp("Div64", Div64Exp);
    const auto TestZSeteExp = ExportFn(EntryTestZSete, sizeof(TestZSeteCode));
    CheckExp("TestZSete", TestZSeteExp);
    const auto AdcSetcExp = ExportFn(EntryAdcSetc, sizeof(AdcSetcCode));
    CheckExp("AdcSetc", AdcSetcExp);
    const auto SbbSetbExp = ExportFn(EntrySbbSetb, sizeof(SbbSetbCode));
    CheckExp("SbbSetb", SbbSetbExp);
    const auto OrLshlExp = ExportFn(EntryOrLshl, sizeof(OrLshlCode));
    CheckExp("OrLshl", OrLshlExp);
    const auto OrLshrExp = ExportFn(EntryOrLshr, sizeof(OrLshrCode));
    CheckExp("OrLshr", OrLshrExp);
    const auto BfxilExp = ExportFn(EntryBfxil, sizeof(BfxilCode));
    CheckExp("Bfxil", BfxilExp);
    const auto AdcZeroExp = ExportFn(EntryAdcZero, sizeof(AdcZeroCode));
    CheckExp("AdcZero", AdcZeroExp);
    const auto AndShiftExp = ExportFn(EntryAndShift, sizeof(AndShiftCode));
    CheckExp("AndShift", AndShiftExp);
    const auto XorShiftExp = ExportFn(EntryXorShift, sizeof(XorShiftCode));
    CheckExp("XorShift", XorShiftExp);
    const auto XornShiftExp = ExportFn(EntryXornShift, sizeof(XornShiftCode));
    CheckExp("XornShift", XornShiftExp);
    const auto UMullExp = ExportFn(EntryUMull, sizeof(UMullCode));
    CheckExp("UMull", UMullExp);
    const auto SMullExp = ExportFn(EntrySMull, sizeof(SMullCode));
    CheckExp("SMull", SMullExp);
    const auto RolRax1Exp = ExportFn(EntryRolRax1, sizeof(RolRax1Code));
    CheckExp("RolRax1", RolRax1Exp);
    const auto RorEax5Exp = ExportFn(EntryRorEax5, sizeof(RorEax5Code));
    CheckExp("RorEax5", RorEax5Exp);
    const auto RolRaxClExp = ExportFn(EntryRolRaxCl, sizeof(RolRaxClCode));
    CheckExp("RolRaxCl", RolRaxClExp);
    const auto RorAlClExp = ExportFn(EntryRorAlCl, sizeof(RorAlClCode));
    CheckExp("RorAlCl", RorAlClExp);
    const auto LoadPlainExp = ExportFn(EntryLoadPlain, sizeof(LoadPlainCode));
    CheckExp("LoadPlain", LoadPlainExp);
    const auto LoadDispExp = ExportFn(EntryLoadDisp, sizeof(LoadDispCode));
    CheckExp("LoadDisp", LoadDispExp);
    const auto XchgMemExp = ExportFn(EntryXchgMem, sizeof(XchgMemCode));
    CheckExp("XchgMem", XchgMemExp);
    const auto LockXaddExp = ExportFn(EntryLockXadd, sizeof(LockXaddCode));
    CheckExp("LockXadd", LockXaddExp);
    const auto LockCasExp = ExportFn(EntryLockCas, sizeof(LockCasCode));
    CheckExp("LockCas", LockCasExp);
    const auto LockAddExp = ExportFn(EntryLockAdd, sizeof(LockAddCode));
    CheckExp("LockAdd", LockAddExp);
    const auto LockSubExp = ExportFn(EntryLockSub, sizeof(LockSubCode));
    CheckExp("LockSub", LockSubExp);
    const auto LockAndExp = ExportFn(EntryLockAnd, sizeof(LockAndCode));
    CheckExp("LockAnd", LockAndExp);
    const auto LockOrExp = ExportFn(EntryLockOr, sizeof(LockOrCode));
    CheckExp("LockOr", LockOrExp);
    const auto LockXorExp = ExportFn(EntryLockXor, sizeof(LockXorCode));
    CheckExp("LockXor", LockXorExp);
    const auto VecPandnExp = ExportFn(EntryVecPandn, sizeof(VecPandnCode));
    CheckExp("VecPandn", VecPandnExp);
    const auto VecZeroScanExp = ExportFn(EntryVecZeroScan, sizeof(VecZeroScanCode));
    CheckExp("VecZeroScan", VecZeroScanExp);
    const auto VecShiftLLExp = ExportFn(EntryVecShiftLL, sizeof(VecShiftLLCode));
    CheckExp("VecShiftLL", VecShiftLLExp);
    const auto VecPsradExp = ExportFn(EntryVecPsrad, sizeof(VecPsradCode));
    CheckExp("VecPsrad", VecPsradExp);
    const auto VecMinMaxExp = ExportFn(EntryVecMinMax, sizeof(VecMinMaxCode));
    CheckExp("VecMinMax", VecMinMaxExp);
    const auto VecPalignrExp = ExportFn(EntryVecPalignr, sizeof(VecPalignrCode));
    CheckExp("VecPalignr", VecPalignrExp);
    const auto VecPcmpgtbExp = ExportFn(EntryVecPcmpgtb, sizeof(VecPcmpgtbCode));
    CheckExp("VecPcmpgtb", VecPcmpgtbExp);
    const auto VecPcmpgtdExp = ExportFn(EntryVecPcmpgtd, sizeof(VecPcmpgtdCode));
    CheckExp("VecPcmpgtd", VecPcmpgtdExp);
    const auto VecPcmpeqdExp = ExportFn(EntryVecPcmpeqd, sizeof(VecPcmpeqdCode));
    CheckExp("VecPcmpeqd", VecPcmpeqdExp);
    const auto VecPabsdExp = ExportFn(EntryVecPabsd, sizeof(VecPabsdCode));
    CheckExp("VecPabsd", VecPabsdExp);
    const auto VecPabswExp = ExportFn(EntryVecPabsw, sizeof(VecPabswCode));
    CheckExp("VecPabsw", VecPabswExp);
    const auto VecPshufdExp = ExportFn(EntryVecPshufd, sizeof(VecPshufdCode));
    CheckExp("VecPshufd", VecPshufdExp);
    const auto VecPmullwExp = ExportFn(EntryVecPmullw, sizeof(VecPmullwCode));
    CheckExp("VecPmullw", VecPmullwExp);
    const auto VecPmulldExp = ExportFn(EntryVecPmulld, sizeof(VecPmulldCode));
    CheckExp("VecPmulld", VecPmulldExp);
    const auto VecPaddusbExp = ExportFn(EntryVecPaddusb, sizeof(VecPaddusbCode));
    CheckExp("VecPaddusb", VecPaddusbExp);
    const auto VecPsubsbExp = ExportFn(EntryVecPsubsb, sizeof(VecPsubsbCode));
    CheckExp("VecPsubsb", VecPsubsbExp);
    const auto VecPaddswExp = ExportFn(EntryVecPaddsw, sizeof(VecPaddswCode));
    CheckExp("VecPaddsw", VecPaddswExp);
    const auto VecPsubuswExp = ExportFn(EntryVecPsubusw, sizeof(VecPsubuswCode));
    CheckExp("VecPsubusw", VecPsubuswExp);
    const auto VecPshufbExp = ExportFn(EntryVecPshufb, sizeof(VecPshufbCode));
    CheckExp("VecPshufb", VecPshufbExp);
    const auto VecPsllwRExp = ExportFn(EntryVecPsllwR, sizeof(VecPsllwRCode));
    CheckExp("VecPsllwR", VecPsllwRExp);
    const auto VecPsrlwRExp = ExportFn(EntryVecPsrlwR, sizeof(VecPsrlwRCode));
    CheckExp("VecPsrlwR", VecPsrlwRExp);
    const auto VecPackuswbExp = ExportFn(EntryVecPackuswb, sizeof(VecPackuswbCode));
    CheckExp("VecPackuswb", VecPackuswbExp);
    const auto VecPmulhwExp = ExportFn(EntryVecPmulhw, sizeof(VecPmulhwCode));
    CheckExp("VecPmulhw", VecPmulhwExp);
    const auto VecPavgbExp = ExportFn(EntryVecPavgb, sizeof(VecPavgbCode));
    CheckExp("VecPavgb", VecPavgbExp);
    const auto VecPmovsxbwExp = ExportFn(EntryVecPmovsxbw, sizeof(VecPmovsxbwCode));
    CheckExp("VecPmovsxbw", VecPmovsxbwExp);
    const auto VecPmovzxwdExp = ExportFn(EntryVecPmovzxwd, sizeof(VecPmovzxwdCode));
    CheckExp("VecPmovzxwd", VecPmovzxwdExp);
    const auto VecPmovzxbwExp = ExportFn(EntryVecPmovzxbw, sizeof(VecPmovzxbwCode));
    CheckExp("VecPmovzxbw", VecPmovzxbwExp);
    const auto VecPmuludqExp = ExportFn(EntryVecPmuludq, sizeof(VecPmuludqCode));
    CheckExp("VecPmuludq", VecPmuludqExp);
    const auto VecPmuldqExp = ExportFn(EntryVecPmuldq, sizeof(VecPmuldqCode));
    CheckExp("VecPmuldq", VecPmuldqExp);
    const auto VecPsadbwExp = ExportFn(EntryVecPsadbw, sizeof(VecPsadbwCode));
    CheckExp("VecPsadbw", VecPsadbwExp);
    const auto Crc32lExp = ExportFn(EntryCrc32l, sizeof(Crc32lCode));
    CheckExp("Crc32l", Crc32lExp);
    const auto Crc32qExp = ExportFn(EntryCrc32q, sizeof(Crc32qCode));
    CheckExp("Crc32q", Crc32qExp);
    const auto Pclmul00Exp = ExportFn(EntryPclmul00, sizeof(Pclmul00Code));
    CheckExp("Pclmul00", Pclmul00Exp);
    const auto Pclmul11Exp = ExportFn(EntryPclmul11, sizeof(Pclmul11Code));
    CheckExp("Pclmul11", Pclmul11Exp);
    const auto VecPhaddwExp = ExportFn(EntryVecPhaddw, sizeof(VecPhaddwCode));
    CheckExp("VecPhaddw", VecPhaddwExp);
    const auto VecPhadddExp = ExportFn(EntryVecPhaddd, sizeof(VecPhadddCode));
    CheckExp("VecPhaddd", VecPhadddExp);
    const auto AesEncExp = ExportFn(EntryAesEnc, sizeof(AesEncCode));
    CheckExp("AesEnc", AesEncExp);
    const auto AesEncLastExp = ExportFn(EntryAesEncLast, sizeof(AesEncLastCode));
    CheckExp("AesEncLast", AesEncLastExp);
    const auto AesDecExp = ExportFn(EntryAesDec, sizeof(AesDecCode));
    CheckExp("AesDec", AesDecExp);
    const auto AesDecLastExp = ExportFn(EntryAesDecLast, sizeof(AesDecLastCode));
    CheckExp("AesDecLast", AesDecLastExp);
    const auto AesImcExp = ExportFn(EntryAesImc, sizeof(AesImcCode));
    CheckExp("AesImc", AesImcExp);
    const auto AesKeyGenExp = ExportFn(EntryAesKeyGen, sizeof(AesKeyGenCode));
    CheckExp("AesKeyGen", AesKeyGenExp);
    const auto Sha1Rnds4Exp = ExportFn(EntrySha1Rnds4, sizeof(Sha1Rnds4Code));
    CheckExp("Sha1Rnds4", Sha1Rnds4Exp);
    const auto Sha1NextEExp = ExportFn(EntrySha1NextE, sizeof(Sha1NextECode));
    CheckExp("Sha1NextE", Sha1NextEExp);
    const auto Sha1Msg1Exp = ExportFn(EntrySha1Msg1, sizeof(Sha1Msg1Code));
    CheckExp("Sha1Msg1", Sha1Msg1Exp);
    const auto Sha1Msg2Exp = ExportFn(EntrySha1Msg2, sizeof(Sha1Msg2Code));
    CheckExp("Sha1Msg2", Sha1Msg2Exp);
    const auto Sha256Msg1Exp = ExportFn(EntrySha256Msg1, sizeof(Sha256Msg1Code));
    CheckExp("Sha256Msg1", Sha256Msg1Exp);
    const auto Sha256Msg2Exp = ExportFn(EntrySha256Msg2, sizeof(Sha256Msg2Code));
    CheckExp("Sha256Msg2", Sha256Msg2Exp);
    const auto VecDquAddStoreExp = ExportFn(EntryVecDquAddStore, sizeof(VecDquAddStoreCode));
    CheckExp("VecDquAddStore", VecDquAddStoreExp);
    const auto VecQXorStoreExp = ExportFn(EntryVecQXorStore, sizeof(VecQXorStoreCode));
    CheckExp("VecQXorStore", VecQXorStoreExp);
    const auto VecDLoadStoreExp = ExportFn(EntryVecDLoadStore, sizeof(VecDLoadStoreCode));
    CheckExp("VecDLoadStore", VecDLoadStoreExp);
    const auto VecDquScaledExp = ExportFn(EntryVecDquScaled, sizeof(VecDquScaledCode));
    CheckExp("VecDquScaled", VecDquScaledExp);
    const auto VecUpsCopyExp = ExportFn(EntryVecUpsCopy, sizeof(VecUpsCopyCode));
    CheckExp("VecUpsCopy", VecUpsCopyExp);
    const auto VecDquRoundTripExp = ExportFn(EntryVecDquRoundTrip, sizeof(VecDquRoundTripCode));
    CheckExp("VecDquRoundTrip", VecDquRoundTripExp);
    const auto VecMovmskpsExp = ExportFn(EntryVecMovmskps, sizeof(VecMovmskpsCode));
    CheckExp("VecMovmskps", VecMovmskpsExp);
    const auto VecMovmskpdExp = ExportFn(EntryVecMovmskpd, sizeof(VecMovmskpdCode));
    CheckExp("VecMovmskpd", VecMovmskpdExp);
    const auto VecMovddupExp = ExportFn(EntryVecMovddup, sizeof(VecMovddupCode));
    CheckExp("VecMovddup", VecMovddupExp);
    const auto VecMovntdqaExp = ExportFn(EntryVecMovntdqa, sizeof(VecMovntdqaCode));
    CheckExp("VecMovntdqa", VecMovntdqaExp);
    const auto VecMovlpsLoadExp = ExportFn(EntryVecMovlpsLoad, sizeof(VecMovlpsLoadCode));
    CheckExp("VecMovlpsLoad", VecMovlpsLoadExp);
    const auto VecMovhpsStoreExp = ExportFn(EntryVecMovhpsStore, sizeof(VecMovhpsStoreCode));
    CheckExp("VecMovhpsStore", VecMovhpsStoreExp);
    const auto MovntdqExp = ExportFn(EntryMovntdq, sizeof(MovntdqCode));
    CheckExp("Movntdq", MovntdqExp);
    const auto MovntpsExp = ExportFn(EntryMovntps, sizeof(MovntpsCode));
    CheckExp("Movntps", MovntpsExp);
    const auto Movnti64Exp = ExportFn(EntryMovnti64, sizeof(Movnti64Code));
    CheckExp("Movnti64", Movnti64Exp);
    const auto Movnti32Exp = ExportFn(EntryMovnti32, sizeof(Movnti32Code));
    CheckExp("Movnti32", Movnti32Exp);
    const auto LockCmpxchg8bExp = ExportFn(EntryLockCmpxchg8b, sizeof(LockCmpxchg8bCode));
    CheckExp("LockCmpxchg8b", LockCmpxchg8bExp);
    const auto LockCmpxchg16bExp = ExportFn(EntryLockCmpxchg16b, sizeof(LockCmpxchg16bCode));
    CheckExp("LockCmpxchg16b", LockCmpxchg16bExp);
    const auto VecPmulhrswExp = ExportFn(EntryVecPmulhrsw, sizeof(VecPmulhrswCode));
    CheckExp("VecPmulhrsw", VecPmulhrswExp);
    const auto VecPhaddswExp = ExportFn(EntryVecPhaddsw, sizeof(VecPhaddswCode));
    CheckExp("VecPhaddsw", VecPhaddswExp);
    const auto VecPhsubswExp = ExportFn(EntryVecPhsubsw, sizeof(VecPhsubswCode));
    CheckExp("VecPhsubsw", VecPhsubswExp);
    const auto VecPabsbExp = ExportFn(EntryVecPabsb, sizeof(VecPabsbCode));
    CheckExp("VecPabsb", VecPabsbExp);
    const auto VecPabswW423Exp = ExportFn(EntryVecPabswW423, sizeof(VecPabswW423Code));
    CheckExp("VecPabswW423", VecPabswW423Exp);
    const auto VecPabsdW423Exp = ExportFn(EntryVecPabsdW423, sizeof(VecPabsdW423Code));
    CheckExp("VecPabsdW423", VecPabsdW423Exp);
    const auto VecPmulldW423Exp = ExportFn(EntryVecPmulldW423, sizeof(VecPmulldW423Code));
    CheckExp("VecPmulldW423", VecPmulldW423Exp);
    const auto VecPmullwW423Exp = ExportFn(EntryVecPmullwW423, sizeof(VecPmullwW423Code));
    CheckExp("VecPmullwW423", VecPmullwW423Exp);
    const auto VecPunpcklbwExp = ExportFn(EntryVecPunpcklbw, sizeof(VecPunpcklbwCode));
    CheckExp("VecPunpcklbw", VecPunpcklbwExp);
    const auto VecPminsdExp = ExportFn(EntryVecPminsd, sizeof(VecPminsdCode));
    CheckExp("VecPminsd", VecPminsdExp);
    const auto VecPmaxsdExp = ExportFn(EntryVecPmaxsd, sizeof(VecPmaxsdCode));
    CheckExp("VecPmaxsd", VecPmaxsdExp);
    const auto VecPminudExp = ExportFn(EntryVecPminud, sizeof(VecPminudCode));
    CheckExp("VecPminud", VecPminudExp);
    const auto VecPmaxudExp = ExportFn(EntryVecPmaxud, sizeof(VecPmaxudCode));
    CheckExp("VecPmaxud", VecPmaxudExp);
    const auto VecPminuwExp = ExportFn(EntryVecPminuw, sizeof(VecPminuwCode));
    CheckExp("VecPminuw", VecPminuwExp);
    const auto VecPmaxuwExp = ExportFn(EntryVecPmaxuw, sizeof(VecPmaxuwCode));
    CheckExp("VecPmaxuw", VecPmaxuwExp);
    const auto VecPminsbExp = ExportFn(EntryVecPminsb, sizeof(VecPminsbCode));
    CheckExp("VecPminsb", VecPminsbExp);
    const auto VecPmaxsbExp = ExportFn(EntryVecPmaxsb, sizeof(VecPmaxsbCode));
    CheckExp("VecPmaxsb", VecPmaxsbExp);
    const auto VecPminswExp = ExportFn(EntryVecPminsw, sizeof(VecPminswCode));
    CheckExp("VecPminsw", VecPminswExp);
    const auto VecPmaxswExp = ExportFn(EntryVecPmaxsw, sizeof(VecPmaxswCode));
    CheckExp("VecPmaxsw", VecPmaxswExp);
    const auto VecPminubExp = ExportFn(EntryVecPminub, sizeof(VecPminubCode));
    CheckExp("VecPminub", VecPminubExp);
    const auto VecPmaxubExp = ExportFn(EntryVecPmaxub, sizeof(VecPmaxubCode));
    CheckExp("VecPmaxub", VecPmaxubExp);
    const auto MovapsLoadExp = ExportFn(EntryMovapsLoad, sizeof(MovapsLoadCode));
    CheckExp("MovapsLoad", MovapsLoadExp);
    const auto MovdqaLoadExp = ExportFn(EntryMovdqaLoad, sizeof(MovdqaLoadCode));
    CheckExp("MovdqaLoad", MovdqaLoadExp);
    const auto Udiv64WideExp = ExportFn(EntryUdiv64Wide, sizeof(Udiv64WideCode));
    CheckExp("Udiv64Wide", Udiv64WideExp);
    const auto Udiv32WideExp = ExportFn(EntryUdiv32Wide, sizeof(Udiv32WideCode));
    CheckExp("Udiv32Wide", Udiv32WideExp);
    const auto Idiv64WideExp = ExportFn(EntryIdiv64Wide, sizeof(Idiv64WideCode));
    CheckExp("Idiv64Wide", Idiv64WideExp);
    const auto Idiv32WideExp = ExportFn(EntryIdiv32Wide, sizeof(Idiv32WideCode));
    CheckExp("Idiv32Wide", Idiv32WideExp);

    // Multi-block CIR4 export context (CONFIG_MULTIBLOCK="1", restored to "0" immediately after).
    Wafex::ColdIR::ColdIR2BExportResult DiamondExp {};
    Wafex::ColdIR::ColdIR2BExportResult LoopExp {};
    Wafex::ColdIR::ColdIR2BExportResult Cir4ImmCmpExp {};
    Wafex::ColdIR::ColdIR2BExportResult Cir4MemDiamondExp {};
    Wafex::ColdIR::ColdIR2BExportResult Cir4JrcxzExp {};
    Wafex::ColdIR::ColdIR2BExportResult Cir4MemchrExp {};
    Wafex::ColdIR::ColdIR2BExportResult Cir4CasBranchExp {};
    Wafex::ColdIR::ColdIR2BExportResult Cir4VecStoreDiamondExp {};
    Wafex::ColdIR::ColdIR2BExportResult Cir4MemcmpExp {};
    Wafex::ColdIR::ColdIR2BExportResult Cir4MinMaxExp {};
    Wafex::ColdIR::ColdIR2BExportResult Cir4Strlen16Exp {};
    Wafex::ColdIR::ColdIR2BExportResult Cir4StrcmpByteExp {};
    Wafex::ColdIR::ColdIR2BExportResult Cir4Clamp3WayExp {};
    Wafex::ColdIR::ColdIR2BExportResult Cir4Memcpy16Or8Exp {};
    Wafex::ColdIR::ColdIR2BExportResult Cir4Crc32BranchExp {};
    Wafex::ColdIR::ColdIR2BExportResult Cir4BswapLoadStoreExp {};
    Wafex::ColdIR::ColdIR2BExportResult Cir4AlignBranchExp {};
    {
      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
      FEXCore::HostFeatures HF4 = FEX::FetchHostFeatures();
      FEX::ApplyWasmHostFeatures(HF4);
      HF4.SupportsCodeByteValidation = false;
      auto Cir4Ctx = FEXCore::Context::Context::CreateNewContext(HF4);
      Cir4Ctx->SetSignalDelegator(&SigDel);
      Cir4Ctx->SetSyscallHandler(&SysH);
      CHECK(Cir4Ctx->InitCore());
      auto* Cir4Impl = static_cast<FEXCore::Context::ContextImpl*>(Cir4Ctx.get());
      auto* Cir4Thread = Cir4Ctx->CreateThread();
      CHECK(Cir4Thread && Cir4Thread->PassManager && Cir4Thread->CurrentFrame);
      FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Cir4Thread->PassManager);
      {
        auto* TF = Cir4Thread->CurrentFrame;
        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = CirGdt;
        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = CirGdt;
        TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
        auto* CS = FEXCore::Core::CPUState::GetSegmentFromIndex(TF->State, TF->State.cs_idx);
        FEXCore::Core::CPUState::SetGDTBase(CS, 0);
        FEXCore::Core::CPUState::SetGDTLimit(CS, 0xfffffu);
        TF->State.cs_cached = FEXCore::Core::CPUState::CalculateGDTBase(*CS);
        CS->L = 1;
        CS->D = 0;
      }
      auto ExportCir4 = [&](uint64_t EntryPC, uint32_t CodeLen) -> Wafex::ColdIR::ColdIR2BExportResult {
        Cir4Thread->CurrentFrame->State.rip = EntryPC;
        Cir4Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Cir4Thread, EntryPC, 16u);
        auto Gen = Cir4Impl->GenerateIR(Cir4Thread, EntryPC, false, 16u);
        CHECK(Gen.IRView && Gen.IRView->PostRA());
        Wafex::ColdIR::ColdIR2BExportInput In;
        In.EntryRIP = EntryPC;
        In.GuestCodeBytes = CodeLen;
        In.ExpectedGuestInsns = static_cast<uint32_t>(Gen.TotalInstructions);
        In.CodePageWritable = false;
        In.HasTrapFlag = false;
        if (const auto* DecInfo = Cir4Thread->FrontendDecoder->GetDecodedBlockInfo()) {
          for (const auto& DB : DecInfo->Blocks) {
            if (DB.NumInstructions > 0u) {
              In.BlockGuestInsns.emplace_back(DB.Entry, DB.NumInstructions);
            }
          }
        }
        In.NamedVectorConstants = Cir4Thread->CurrentFrame->Pointers.NamedVectorConstants;
        return Wafex::ColdIR::ExportPostRAToCIR2B(*Gen.IRView, In);
      };
      DiamondExp = ExportCir4(EntryDiamond, sizeof(DiamondCode));
      CheckExp("DiamondCir4", DiamondExp);
      LoopExp = ExportCir4(EntryLoop, sizeof(LoopCode));
      CheckExp("LoopCir4", LoopExp);
      Cir4ImmCmpExp = ExportCir4(EntryCir4ImmCmp, sizeof(Cir4ImmCmpCode));
      CheckExp("Cir4ImmCmp", Cir4ImmCmpExp);
      Cir4MemDiamondExp = ExportCir4(EntryCir4MemDiamond, sizeof(Cir4MemDiamondCode));
      CheckExp("Cir4MemDiamond", Cir4MemDiamondExp);
      Cir4JrcxzExp = ExportCir4(EntryCir4Jrcxz, sizeof(Cir4JrcxzCode));
      CheckExp("Cir4Jrcxz", Cir4JrcxzExp);
      Cir4MemchrExp = ExportCir4(EntryCir4Memchr, sizeof(Cir4MemchrCode));
      CheckExp("Cir4Memchr", Cir4MemchrExp);
      Cir4CasBranchExp = ExportCir4(EntryCir4CasBranch, sizeof(Cir4CasBranchCode));
      CheckExp("Cir4CasBranch", Cir4CasBranchExp);
      Cir4VecStoreDiamondExp = ExportCir4(EntryCir4VecStoreDiamond, sizeof(Cir4VecStoreDiamondCode));
      CheckExp("Cir4VecStoreDiamond", Cir4VecStoreDiamondExp);
      Cir4MemcmpExp = ExportCir4(EntryCir4Memcmp, sizeof(Cir4MemcmpCode));
      CheckExp("Cir4Memcmp", Cir4MemcmpExp);
      Cir4MinMaxExp = ExportCir4(EntryCir4MinMax, sizeof(Cir4MinMaxCode));
      CheckExp("Cir4MinMax", Cir4MinMaxExp);
      Cir4Strlen16Exp = ExportCir4(EntryCir4Strlen16, sizeof(Cir4Strlen16Code));
      CheckExp("Cir4Strlen16", Cir4Strlen16Exp);
      Cir4StrcmpByteExp = ExportCir4(EntryCir4StrcmpByte, sizeof(Cir4StrcmpByteCode));
      CheckExp("Cir4StrcmpByte", Cir4StrcmpByteExp);
      Cir4Clamp3WayExp = ExportCir4(EntryCir4Clamp3Way, sizeof(Cir4Clamp3WayCode));
      CheckExp("Cir4Clamp3Way", Cir4Clamp3WayExp);
      Cir4Memcpy16Or8Exp = ExportCir4(EntryCir4Memcpy16Or8, sizeof(Cir4Memcpy16Or8Code));
      CheckExp("Cir4Memcpy16Or8", Cir4Memcpy16Or8Exp);
      Cir4Crc32BranchExp = ExportCir4(EntryCir4Crc32Branch, sizeof(Cir4Crc32BranchCode));
      CheckExp("Cir4Crc32Branch", Cir4Crc32BranchExp);
      Cir4BswapLoadStoreExp = ExportCir4(EntryCir4BswapLoadStore, sizeof(Cir4BswapLoadStoreCode));
      CheckExp("Cir4BswapLoadStore", Cir4BswapLoadStoreExp);
      Cir4AlignBranchExp = ExportCir4(EntryCir4AlignBranch, sizeof(Cir4AlignBranchCode));
      CheckExp("Cir4AlignBranch", Cir4AlignBranchExp);
      Cir4Ctx->DestroyThread(Cir4Thread);
      Cir4Ctx.reset();
      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    }
    CHECK(AllExportsOk);

    WafexCirPageAuthOps Auth {};
    Auth.ctx = &S;
    Auth.sync_and_get_epoch = [](void* Ctx, uint64_t* OA, uint64_t* OG, uint64_t* OE) -> int {
      auto* StPtr = static_cast<CirTestState*>(Ctx);
      *OA = StPtr->Asid;
      *OG = StPtr->CodeGen;
      *OE = StPtr->LinkEpoch;
      return 1;
    };
    Auth.authorize_exec_block = [](void* Ctx, uint64_t PC, uint32_t GLen, const uint8_t* EB,
                                   uint64_t EP0, uint64_t, uint64_t* OP0, uint64_t* OP1) -> int {
      auto* StPtr = static_cast<CirTestState*>(Ctx);
      if (!EB || GLen == 0u) return 0;
      if ((PC & ~0xfffULL) != StPtr->CodeBase) return 0;
      if (((PC + GLen - 1u) & ~0xfffULL) != StPtr->CodeBase) return 0;
      if (EP0 != 0ULL && EP0 != StPtr->CodePfn) return 0;
      if (std::memcmp(StPtr->CodePage + (PC & 0xfffULL), EB, GLen) != 0) return 0;
      *OP0 = StPtr->CodePfn;
      *OP1 = 0xffffffffffffffffULL;
      return 1;
    };
    Auth.mem_ops.ctx = &S;
    Auth.mem_ops.read = [](void* Ctx, uint64_t Addr, uint8_t W, uint64_t* OutVal) -> int {
      auto* StPtr = static_cast<CirTestState*>(Ctx);
      if (!OutVal || (W != 1u && W != 2u && W != 4u && W != 8u)) return -1;
      uint64_t V = 0ULL;
      if (Addr >= StPtr->StackBase && Addr <= StPtr->StackBase + 4096ULL - W) {
        std::memcpy(&V, StPtr->StackPage + (Addr - StPtr->StackBase), W);
        *OutVal = V;
        return 0;
      }
      if (Addr >= StPtr->DataBase && Addr <= StPtr->DataBase + 4096ULL - W) {
        std::memcpy(&V, StPtr->DataPage + (Addr - StPtr->DataBase), W);
        *OutVal = V;
        return 0;
      }
      return -1;
    };
    Auth.mem_ops.probe_write = [](void* Ctx, uint64_t Addr, uint8_t W) -> int {
      auto* StPtr = static_cast<CirTestState*>(Ctx);
      if (W != 1u && W != 2u && W != 4u && W != 8u) return -1;
      if (Addr >= StPtr->StackBase && Addr <= StPtr->StackBase + 4096ULL - W) return 0;
      if (Addr >= StPtr->DataBase && Addr <= StPtr->DataBase + 4096ULL - W) return StPtr->DataReadOnly ? -1 : 0;
      return -1;
    };
    Auth.mem_ops.write = [](void* Ctx, uint64_t Addr, uint8_t W, uint64_t Val) -> int {
      auto* StPtr = static_cast<CirTestState*>(Ctx);
      if (W != 1u && W != 2u && W != 4u && W != 8u) return -1;
      if (Addr >= StPtr->StackBase && Addr <= StPtr->StackBase + 4096ULL - W) {
        std::memcpy(StPtr->StackPage + (Addr - StPtr->StackBase), &Val, W);
      } else if (Addr >= StPtr->DataBase && Addr <= StPtr->DataBase + 4096ULL - W) {
        std::memcpy(StPtr->DataPage + (Addr - StPtr->DataBase), &Val, W);
      } else {
        return -1;
      }
      ++StPtr->StoreWrites;
      return 0;
    };
    Auth.exec_fn = nullptr; // Calls production WafexColdIR2BExecute directly.
    WafexCirSidecarInit(&Sc, &Auth, /*enabled=*/1u, /*promote_threshold=*/2u);

    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryAdd, AddRetCode, sizeof(AddRetCode),
                                          AddExp.Cir3Bytes.data(), static_cast<uint32_t>(AddExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryCond, CondCode, sizeof(CondCode),
                                          CondExp.Cir3Bytes.data(), static_cast<uint32_t>(CondExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryStore, StoreRetCode, sizeof(StoreRetCode),
                                          StoreExp.Cir3Bytes.data(), static_cast<uint32_t>(StoreExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryCqoClean, CqoCleanCode, sizeof(CqoCleanCode),
                                          CqoCleanExp.Cir3Bytes.data(), static_cast<uint32_t>(CqoCleanExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);

    auto SeedFrame = [&](const WafexRun& R) {
      std::memset(Frame, 0, sizeof(Frame));
      wafex_cir_wr64(Frame + SnapshotRip, R.pc);
      for (size_t I = 0; I < 16u; ++I) {
        wafex_cir_wr64(Frame + SnapshotGpr + I * 8u, R.gpr[I]);
        if (R.xmm) {
          wafex_cir_wr64(Frame + SnapshotXmm + I * 16u, R.xmm[I][0]);
          wafex_cir_wr64(Frame + SnapshotXmm + I * 16u + 8u, R.xmm[I][1]);
        }
      }
      const uint8_t Sf = static_cast<uint8_t>((R.flags >> 7) & 1u);
      const uint8_t Zf = static_cast<uint8_t>((R.flags >> 6) & 1u);
      const uint8_t Cf = static_cast<uint8_t>(R.flags & 1u);
      const uint8_t Of = static_cast<uint8_t>((R.flags >> 11) & 1u);
      Frame[SnapshotFlags + 27u] = static_cast<uint8_t>((Sf << 7) | (Zf << 6) | ((Cf ^ 1u) << 5) | (Of << 4));
      wafex_cir_wr32(Frame + SnapshotParity, (R.flags & 4u) ? 0u : 1u);
      wafex_cir_wr32(Frame + SnapshotAux, static_cast<uint32_t>(R.flags & 16u));
    };

    WafexRun Run {};
    Run.gpr = Gpr;
    Run.xmm = Xmm;
    Run.x87.st = St;
    Run.irq = &Irq;
    WafexStop Stop = WafexSlice;
    const uint64_t Rsp0 = StackTop - 8ULL;

    // (i) ALU + flags + ret (40 + 2 = 42, then 0 + 0 = 0 w/ ZF=1)
    Gpr[3] = 40ULL; Gpr[1] = 2ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryAdd; Run.budget = 16u; Run.retired = 0u; Run.flags = 0u;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, AddRetCode, sizeof(AddRetCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 42ULL && Run.pc == RetTarget && Gpr[4] == StackTop && ((Run.flags >> 6) & 1u) == 0u && Run.retired == AddExp.GuestInsns);

    Gpr[3] = 0ULL; Gpr[1] = 0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryAdd; Run.budget = 16u;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, AddRetCode, sizeof(AddRetCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0ULL && Run.pc == RetTarget && Gpr[4] == StackTop && ((Run.flags >> 6) & 1u) == 1u);

    // (v) Promotion-to-JIT handoff at threshold=2
    Run.pc = EntryAdd; Run.budget = 16u;
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, AddRetCode, sizeof(AddRetCode), &Stop) == WAFEX_CIR_STEP_FALLBACK_JIT);
    CHECK(WafexCirSidecarShouldBypassCold(&Sc, EntryAdd) == 1);
    CHECK(WafexCirSidecarNoteJitInstalled(&Sc, EntryAdd) == 1);
    CHECK(Sc.stats.promoted_entries == 1u && WafexCirSidecarShouldBypassCold(&Sc, EntryAdd) == 0);

    // (ii) Conditional branch (taken & not-taken)
    Gpr[3] = 10ULL; Gpr[1] = 20ULL;
    Run.pc = EntryCond; Run.budget = 16u;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, CondCode, sizeof(CondCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Run.pc == EntryCond + 5ULL + 9ULL && ((Run.flags >> 6) & 1u) == 0u);

    Gpr[3] = 20ULL; Gpr[1] = 20ULL;
    Run.pc = EntryCond; Run.budget = 16u;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, CondCode, sizeof(CondCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Run.pc == EntryCond + 5ULL && ((Run.flags >> 6) & 1u) == 1u);

    // (iii) Memory store + unmapped rollback fallback (zero partial side effect)
    const uint64_t StoreVal = 0xdeadbeefcafebabeULL;
    Gpr[7] = S.DataBase; Gpr[0] = StoreVal; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryStore; Run.budget = 16u;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, StoreRetCode, sizeof(StoreRetCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    uint64_t GotMem = 0ULL;
    std::memcpy(&GotMem, S.DataPage, sizeof(GotMem));
    CHECK(GotMem == StoreVal && S.StoreWrites == 1u && Run.pc == RetTarget && Gpr[4] == StackTop);

    Gpr[7] = UnmappedAddr; Gpr[0] = 0x1122334455667788ULL; Gpr[4] = Rsp0;
    Run.pc = EntryStore; Run.budget = 16u;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, StoreRetCode, sizeof(StoreRetCode), &Stop) == WAFEX_CIR_STEP_FALLBACK_JIT);
    CHECK(S.StoreWrites == 1u);

    // (iv) CQO; IDIV clean (-10 / 3 == -3 rem -1); stale-slot clobber already rejected above
    Gpr[0] = static_cast<uint64_t>(-10LL); Gpr[1] = 3ULL; Gpr[2] = 0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCqoClean; Run.budget = 16u;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, CqoCleanCode, sizeof(CqoCleanCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == static_cast<uint64_t>(-3LL) && Gpr[2] == static_cast<uint64_t>(-1LL));
    CHECK(Run.pc == RetTarget && Gpr[4] == StackTop && Run.retired > 0u && Sc.stats.blocks_executed >= 6u);

    // (vi) push rbx; mov rax, rbx; add rax, 10; pop rbx; ret (real-FEX prologue/epilogue)
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryPushPop, PushPopCode, sizeof(PushPopCode),
                                          PushPopExp.Cir3Bytes.data(), static_cast<uint32_t>(PushPopExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[3] = 42ULL; Gpr[0] = 0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryPushPop; Run.budget = 16u;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, PushPopCode, sizeof(PushPopCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 52ULL && Gpr[3] == 42ULL && Run.pc == RetTarget && Gpr[4] == StackTop);

    // (vii) Real invalidation gates: PFN invalidate, CodeGen bump, ASID switch, and modified guest bytes
    auto ReRegisterInval = [&]() {
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryInval, S.CodePage + 0x140u, sizeof(AddRetCode),
                                            InvalExp.Cir3Bytes.data(), static_cast<uint32_t>(InvalExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    };
    auto ExecInvalLive = [&](uint64_t ExpectExecDelta, WafexCirStepResult ExpectRc) {
      const uint64_t ExecBefore = Sc.stats.blocks_executed;
      Gpr[3] = 15ULL; Gpr[1] = 27ULL; Gpr[4] = Rsp0;
      std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryInval; Run.budget = 16u;
      SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, S.CodePage + 0x140u, sizeof(AddRetCode), &Stop) == ExpectRc);
      CHECK(Sc.stats.blocks_executed == ExecBefore + ExpectExecDelta);
      if (ExpectExecDelta == 1u) {
        CHECK(Gpr[0] == 42ULL && Run.pc == RetTarget && Gpr[4] == StackTop);
      }
    };

    // (vii-a) PFN invalidation evicts entry with zero stale exec
    ReRegisterInval();
    ExecInvalLive(1u, WAFEX_CIR_STEP_EXECUTED);
    CHECK(WafexCirSidecarInvalidatePfn(&Sc, S.CodePfn) >= 1u);
    ExecInvalLive(0u, WAFEX_CIR_STEP_FALLBACK_JIT);

    // (vii-b) CodeGen bump invalidates before exec
    const uint64_t InvBeforeGen = Sc.stats.invalidated_before_exec;
    ReRegisterInval();
    S.CodeGen += 1ULL;
    ExecInvalLive(0u, WAFEX_CIR_STEP_FALLBACK_JIT);
    CHECK(Sc.stats.invalidated_before_exec == InvBeforeGen + 1u);

    // (vii-c) ASID switch isolates ASID 1 entry from ASID 2
    ReRegisterInval();
    S.Asid = 2ULL;
    ExecInvalLive(0u, WAFEX_CIR_STEP_FALLBACK_JIT);
    S.Asid = 1ULL;

    // (vii-d) Modified guest code byte at same PC fails closed (add -> sub)
    const uint64_t AuthRejBefore = Sc.stats.auth_rejects;
    S.CodePage[0x140u + 4u] = 0x29u; // sub rax, rcx instead of add rax, rcx
    ExecInvalLive(0u, WAFEX_CIR_STEP_FALLBACK_JIT);
    CHECK(Sc.stats.auth_rejects >= AuthRejBefore + 1u);

    // (viii) Complex LEA: lea rax, [rdi+rsi*4+8]; ret
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryLea, LeaCode, sizeof(LeaCode),
                                          LeaExp.Cir3Bytes.data(), static_cast<uint32_t>(LeaExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[7] = 0x1000ULL; Gpr[6] = 0x20ULL; Gpr[0] = 0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryLea; Run.budget = 16u;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, LeaCode, sizeof(LeaCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x1088ULL && Run.pc == RetTarget && Gpr[4] == StackTop);

    // (ix) Variable shift by CL: cl==0 and cl==64 (masked 0) preserve SF/ZF/AF/PF/CF/OF; cl==1 updates flags
    Sc.promote_threshold = 6u; // Case (v) already verified promotion at threshold=2u
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryShlCl, ShlClCode, sizeof(ShlClCode),
                                          ShlClExp.Cir3Bytes.data(), static_cast<uint32_t>(ShlClExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    // cl == 0: SF=1, ZF=1, AF=1, PF=1, CF=1, OF=1 preserved bit-for-bit
    Gpr[3] = 0x55ULL; Gpr[1] = 0ULL; Gpr[0] = 0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryShlCl; Run.budget = 16u;
    Run.flags = (1ULL << 11) | (1ULL << 7) | (1ULL << 6) | (1ULL << 4) | (1ULL << 2) | 1ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, ShlClCode, sizeof(ShlClCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x55ULL && ((Run.flags >> 11) & 1u) == 1u && ((Run.flags >> 7) & 1u) == 1u &&
          ((Run.flags >> 6) & 1u) == 1u && ((Run.flags >> 4) & 1u) == 1u &&
          ((Run.flags >> 2) & 1u) == 1u && (Run.flags & 1u) == 1u && Run.pc == RetTarget);

    // cl == 64 (masked count 0): SF=0, ZF=1, AF=1, PF=0, CF=1, OF=1 preserved bit-for-bit
    Gpr[3] = 0x55ULL; Gpr[1] = 64ULL; Gpr[0] = 0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryShlCl; Run.budget = 16u;
    Run.flags = (1ULL << 11) | (1ULL << 6) | (1ULL << 4) | 1ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, ShlClCode, sizeof(ShlClCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x55ULL && ((Run.flags >> 11) & 1u) == 1u && ((Run.flags >> 7) & 1u) == 0u &&
          ((Run.flags >> 6) & 1u) == 1u && ((Run.flags >> 4) & 1u) == 1u &&
          ((Run.flags >> 2) & 1u) == 0u && (Run.flags & 1u) == 1u && Run.pc == RetTarget);

    // cl == 1: 0x55 << 1 == 0xaa (even parity -> PF=1, SF=0, ZF=0, CF=0, OF=0)
    Gpr[3] = 0x55ULL; Gpr[1] = 1ULL; Gpr[0] = 0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryShlCl; Run.budget = 16u; Run.flags = (1ULL << 11) | (1ULL << 6) | (1ULL << 4) | 1ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, ShlClCode, sizeof(ShlClCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0xaaULL && ((Run.flags >> 11) & 1u) == 0u && ((Run.flags >> 7) & 1u) == 0u &&
          ((Run.flags >> 6) & 1u) == 0u && ((Run.flags >> 2) & 1u) == 1u && (Run.flags & 1u) == 0u && Run.pc == RetTarget);

    // cl == 1: 0x8000... << 1 == 0 (ZF=1, SF=0, CF=1, OF=1, PF=1)
    Gpr[3] = 0x8000000000000000ULL; Gpr[1] = 1ULL; Gpr[0] = 0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryShlCl; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, ShlClCode, sizeof(ShlClCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0ULL && ((Run.flags >> 11) & 1u) == 1u && ((Run.flags >> 7) & 1u) == 0u &&
          ((Run.flags >> 6) & 1u) == 1u && ((Run.flags >> 2) & 1u) == 1u && (Run.flags & 1u) == 1u && Run.pc == RetTarget);

    // (x) Multi-store: mapped commits both; fault on 2nd store leaves 1st address untouched
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryMultiStore, MultiStoreCode, sizeof(MultiStoreCode),
                                          MultiStoreExp.Cir3Bytes.data(), static_cast<uint32_t>(MultiStoreExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    const uint64_t MsWritesBefore = S.StoreWrites;
    Gpr[7] = S.DataBase + 0x100u; Gpr[6] = S.DataBase + 0x108u;
    Gpr[0] = 0xaaaa111122223333ULL; Gpr[3] = 0xbbbb444455556666ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryMultiStore; Run.budget = 16u;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, MultiStoreCode, sizeof(MultiStoreCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    uint64_t GotM0 = 0ULL, GotM1 = 0ULL;
    std::memcpy(&GotM0, S.DataPage + 0x100u, sizeof(GotM0));
    std::memcpy(&GotM1, S.DataPage + 0x108u, sizeof(GotM1));
    CHECK(GotM0 == 0xaaaa111122223333ULL && GotM1 == 0xbbbb444455556666ULL && S.StoreWrites == MsWritesBefore + 2u);

    const uint64_t GuardVal = 0x123456789abcdef0ULL;
    std::memcpy(S.DataPage + 0x110u, &GuardVal, sizeof(GuardVal));
    Gpr[7] = S.DataBase + 0x110u; Gpr[6] = UnmappedAddr;
    Gpr[0] = 0xdead000000000001ULL; Gpr[3] = 0xdead000000000002ULL; Gpr[4] = Rsp0;
    Run.pc = EntryMultiStore; Run.budget = 16u;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, MultiStoreCode, sizeof(MultiStoreCode), &Stop) == WAFEX_CIR_STEP_FALLBACK_JIT);
    uint64_t GotGuard = 0ULL;
    std::memcpy(&GotGuard, S.DataPage + 0x110u, sizeof(GotGuard));
    CHECK(GotGuard == GuardVal && S.StoreWrites == MsWritesBefore + 2u);

    // (xi) Conditional move: cmp rbx, rcx; cmovne rax, rdx; ret
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryCmov, CmovCode, sizeof(CmovCode),
                                          CmovExp.Cir3Bytes.data(), static_cast<uint32_t>(CmovExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 111ULL; Gpr[2] = 999ULL; Gpr[3] = 10ULL; Gpr[1] = 20ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCmov; Run.budget = 16u;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, CmovCode, sizeof(CmovCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 999ULL && Run.pc == RetTarget && Gpr[4] == StackTop);

    Gpr[0] = 111ULL; Gpr[2] = 999ULL; Gpr[3] = 20ULL; Gpr[1] = 20ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCmov; Run.budget = 16u;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, CmovCode, sizeof(CmovCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 111ULL && Run.pc == RetTarget && Gpr[4] == StackTop);

    // (xii) ADC carry chain (CF=0 and CF=1; verifies AF/PF updates)
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryAdc, AdcRetCode, sizeof(AdcRetCode),
                                          AdcExp.Cir3Bytes.data(), static_cast<uint32_t>(AdcExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 10ULL; Gpr[1] = 5ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryAdc; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, AdcRetCode, sizeof(AdcRetCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 15ULL && ((Run.flags >> 4) & 1u) == 0u && (Run.flags & 1u) == 0u && Run.pc == RetTarget);

    Gpr[0] = 10ULL; Gpr[1] = 5ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryAdc; Run.budget = 16u; Run.flags = 1ULL; // CF=1 -> 10+5+1=16 (AF=1, PF=0)
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, AdcRetCode, sizeof(AdcRetCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 16ULL && ((Run.flags >> 4) & 1u) == 1u && ((Run.flags >> 2) & 1u) == 0u && (Run.flags & 1u) == 0u && Run.pc == RetTarget);

    // (xiii) IMUL r64, r64: -7 * 6 == -42
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryImul, ImulRetCode, sizeof(ImulRetCode),
                                          ImulExp.Cir3Bytes.data(), static_cast<uint32_t>(ImulExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = static_cast<uint64_t>(-7LL); Gpr[1] = 6ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryImul; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, ImulRetCode, sizeof(ImulRetCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == static_cast<uint64_t>(-42LL) && Run.pc == RetTarget);

    // (xiv) MOVSXD r64, r32: 0x80000001 -> 0xffffffff80000001
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryMovsxd, MovsxdRetCode, sizeof(MovsxdRetCode),
                                          MovsxdExp.Cir3Bytes.data(), static_cast<uint32_t>(MovsxdExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0ULL; Gpr[1] = 0x1234567880000001ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryMovsxd; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, MovsxdRetCode, sizeof(MovsxdRetCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0xffffffff80000001ULL && Run.pc == RetTarget);

    // (xv) NEG; NOT chain: ~(-x) == x - 1
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryNegNot, NegNotRetCode, sizeof(NegNotRetCode),
                                          NegNotExp.Cir3Bytes.data(), static_cast<uint32_t>(NegNotExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 42ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryNegNot; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, NegNotRetCode, sizeof(NegNotRetCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 41ULL && Run.pc == RetTarget);

    // (xvi) SHR rax, cl (cl=0, cl=64 masked zero preserve flags; cl=1 shifts and updates flags)
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryShrCl, ShrClCode, sizeof(ShrClCode),
                                          ShrClExp.Cir3Bytes.data(), static_cast<uint32_t>(ShrClExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    const uint64_t KeepFlags = (1ULL << 11) | (1ULL << 7) | (1ULL << 6) | (1ULL << 4) | (1ULL << 2) | 1ULL;
    const uint64_t ShrZeros[2] = {0ULL, 64ULL};
    for (uint64_t cnt : ShrZeros) {
      Gpr[3] = 0x55ULL; Gpr[1] = cnt; Gpr[0] = 0ULL; Gpr[4] = Rsp0;
      std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryShrCl; Run.budget = 16u; Run.flags = KeepFlags;
      SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, ShrClCode, sizeof(ShrClCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[0] == 0x55ULL && (Run.flags & KeepFlags) == KeepFlags && Run.pc == RetTarget);
    }
    Gpr[3] = 0x55ULL; Gpr[1] = 1ULL; Gpr[0] = 0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryShrCl; Run.budget = 16u; Run.flags = KeepFlags;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, ShrClCode, sizeof(ShrClCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x2aULL && ((Run.flags >> 11) & 1u) == 0u && ((Run.flags >> 7) & 1u) == 0u &&
          ((Run.flags >> 6) & 1u) == 0u && ((Run.flags >> 2) & 1u) == 0u && (Run.flags & 1u) == 1u && Run.pc == RetTarget);

    // (xvii) CMP; SETNE al (preserves upper bytes of rax)
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntrySetne, SetneRetCode, sizeof(SetneRetCode),
                                          SetneExp.Cir3Bytes.data(), static_cast<uint32_t>(SetneExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0xaa00ULL; Gpr[3] = 10ULL; Gpr[1] = 20ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntrySetne; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, SetneRetCode, sizeof(SetneRetCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0xaa01ULL && Run.pc == RetTarget);
    Gpr[0] = 0xaa01ULL; Gpr[3] = 20ULL; Gpr[1] = 20ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntrySetne; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, SetneRetCode, sizeof(SetneRetCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0xaa00ULL && Run.pc == RetTarget);

    // (xviii) Real-FEX multi-block CIR4 acyclic diamond (cmp rdi,rsi; jge; add; jmp; sub; ret)
    CHECK(DiamondExp.Cir3Bytes.size() >= 4u && std::memcmp(DiamondExp.Cir3Bytes.data(), "CIR4", 4u) == 0);
    CHECK(!DiamondExp.IsCyclic);
    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryDiamond, DiamondCode, sizeof(DiamondCode),
                                        DiamondExp.Cir3Bytes.data(), static_cast<uint32_t>(DiamondExp.Cir3Bytes.size()),
                                        DiamondExp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[7] = 3ULL; Gpr[6] = 5ULL; Gpr[0] = 100ULL; Gpr[4] = Rsp0; // rdi < rsi -> +10
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryDiamond; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, DiamondCode, sizeof(DiamondCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 110ULL && Run.pc == RetTarget && Gpr[4] == StackTop);

    Gpr[7] = 5ULL; Gpr[6] = 5ULL; Gpr[0] = 100ULL; Gpr[4] = Rsp0; // rdi >= rsi -> -5
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryDiamond; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, DiamondCode, sizeof(DiamondCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 95ULL && Run.pc == RetTarget && Gpr[4] == StackTop);

    // (xix) Real-FEX multi-block CIR4 bounded 4-iter countdown loop (add rax,rcx; dec rcx; jne; ret)
    CHECK(LoopExp.Cir3Bytes.size() >= 4u && std::memcmp(LoopExp.Cir3Bytes.data(), "CIR4", 4u) == 0);
    CHECK(LoopExp.IsCyclic);
    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryLoop, LoopCode, sizeof(LoopCode),
                                        LoopExp.Cir3Bytes.data(), static_cast<uint32_t>(LoopExp.Cir3Bytes.size()),
                                        LoopExp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0ULL; Gpr[1] = 4ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryLoop; Run.budget = 32u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, LoopCode, sizeof(LoopCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 10ULL && Gpr[1] == 0ULL && Run.pc == RetTarget && Gpr[4] == StackTop);

    // (xx) SBB r64, r64 (CF=0, CF=1, and borrow-out CF=1; checks exact NZCV/PF/AF)
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntrySbb, SbbCode, sizeof(SbbCode),
                                          SbbExp.Cir3Bytes.data(), static_cast<uint32_t>(SbbExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 10ULL; Gpr[3] = 3ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntrySbb; Run.budget = 16u; Run.flags = 0ULL; // CF=0 -> 7 (PF=0, AF=0, SF=0, ZF=0, CF=0, OF=0)
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, SbbCode, sizeof(SbbCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 7ULL && ((Run.flags >> 11) & 1u) == 0u && ((Run.flags >> 7) & 1u) == 0u &&
          ((Run.flags >> 6) & 1u) == 0u && ((Run.flags >> 4) & 1u) == 0u &&
          ((Run.flags >> 2) & 1u) == 0u && (Run.flags & 1u) == 0u && Run.pc == RetTarget && Gpr[4] == StackTop);

    Gpr[0] = 10ULL; Gpr[3] = 3ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntrySbb; Run.budget = 16u; Run.flags = 1ULL; // CF=1 -> 6 (PF=1, AF=0, SF=0, ZF=0, CF=0, OF=0)
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, SbbCode, sizeof(SbbCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 6ULL && ((Run.flags >> 11) & 1u) == 0u && ((Run.flags >> 7) & 1u) == 0u &&
          ((Run.flags >> 6) & 1u) == 0u && ((Run.flags >> 4) & 1u) == 0u &&
          ((Run.flags >> 2) & 1u) == 1u && (Run.flags & 1u) == 0u && Run.pc == RetTarget && Gpr[4] == StackTop);

    Gpr[0] = 3ULL; Gpr[3] = 3ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntrySbb; Run.budget = 16u; Run.flags = 1ULL; // CF=1 -> -1 (SF=1, CF=1, AF=1, PF=1, ZF=0, OF=0)
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, SbbCode, sizeof(SbbCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0xffffffffffffffffULL && ((Run.flags >> 11) & 1u) == 0u && ((Run.flags >> 7) & 1u) == 1u &&
          ((Run.flags >> 6) & 1u) == 0u && ((Run.flags >> 4) & 1u) == 1u &&
          ((Run.flags >> 2) & 1u) == 1u && (Run.flags & 1u) == 1u && Run.pc == RetTarget && Gpr[4] == StackTop);

    // (xxi) STC; INC rax; DEC rbx; ret (proves CF=1 survives INC/DEC while NZCV/PF/AF update)
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryIncDecCf, IncDecCfCode, sizeof(IncDecCfCode),
                                          IncDecCfExp.Cir3Bytes.data(), static_cast<uint32_t>(IncDecCfExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0x10ULL; Gpr[3] = 0x20ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryIncDecCf; Run.budget = 16u;
    Run.flags = (1ULL << 11) | (1ULL << 7) | (1ULL << 6) | (1ULL << 4) | (1ULL << 2); // CF=0 -> STC sets CF=1
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, IncDecCfCode, sizeof(IncDecCfCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x11ULL && Gpr[3] == 0x1fULL &&
          ((Run.flags >> 11) & 1u) == 0u && ((Run.flags >> 7) & 1u) == 0u &&
          ((Run.flags >> 6) & 1u) == 0u && ((Run.flags >> 4) & 1u) == 1u &&
          ((Run.flags >> 2) & 1u) == 0u && (Run.flags & 1u) == 1u && Run.pc == RetTarget && Gpr[4] == StackTop);

    Gpr[0] = 0xffffffffffffffffULL; Gpr[3] = 1ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryIncDecCf; Run.budget = 16u; Run.flags = 0ULL; // ZF=1, PF=1, AF=0, CF=1 preserved
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, IncDecCfCode, sizeof(IncDecCfCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0ULL && Gpr[3] == 0ULL &&
          ((Run.flags >> 11) & 1u) == 0u && ((Run.flags >> 7) & 1u) == 0u &&
          ((Run.flags >> 6) & 1u) == 1u && ((Run.flags >> 4) & 1u) == 0u &&
          ((Run.flags >> 2) & 1u) == 1u && (Run.flags & 1u) == 1u && Run.pc == RetTarget && Gpr[4] == StackTop);

    // (xxii) BSWAP r64 (OP_REV; preserves all NZCV/PF/AF flags bit-for-bit)
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryBswap, BswapCode, sizeof(BswapCode),
                                          BswapExp.Cir3Bytes.data(), static_cast<uint32_t>(BswapExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0x0102030405060708ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryBswap; Run.budget = 16u; Run.flags = KeepFlags;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, BswapCode, sizeof(BswapCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x0807060504030201ULL && (Run.flags & KeepFlags) == KeepFlags && Run.pc == RetTarget && Gpr[4] == StackTop);

    // (xxiii) BT rax, 5 (bit 5 = 0 clears CF; bit 5 = 1 sets CF; leaves rax unchanged)
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryBtImm, BtImmCode, sizeof(BtImmCode),
                                          BtImmExp.Cir3Bytes.data(), static_cast<uint32_t>(BtImmExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0x1fULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryBtImm; Run.budget = 16u; Run.flags = 1ULL; // bit 5 == 0 -> CF=0
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, BtImmCode, sizeof(BtImmCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x1fULL && (Run.flags & 1ULL) == 0ULL && Run.pc == RetTarget && Gpr[4] == StackTop);

    Gpr[0] = 0x20ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryBtImm; Run.budget = 16u; Run.flags = 0ULL; // bit 5 == 1 -> CF=1
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, BtImmCode, sizeof(BtImmCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x20ULL && (Run.flags & 1ULL) == 1ULL && Run.pc == RetTarget && Gpr[4] == StackTop);

    // (xxiv) DIV64: xor edx, edx; div rcx; ret (20 / 6 == 3 rem 2; div-by-zero traps -> FALLBACK_JIT with zero partial writes)
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryDiv64, Div64Code, sizeof(Div64Code),
                                          Div64Exp.Cir3Bytes.data(), static_cast<uint32_t>(Div64Exp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 20ULL; Gpr[1] = 6ULL; Gpr[2] = 0xdeadbeefULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryDiv64; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Div64Code, sizeof(Div64Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 3ULL && Gpr[2] == 2ULL && Run.pc == RetTarget && Gpr[4] == StackTop);

    const uint64_t DivWritesBefore = S.StoreWrites;
    Gpr[0] = 20ULL; Gpr[1] = 0ULL; Gpr[2] = 0xdeadbeefULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryDiv64; Run.budget = 16u; Run.flags = KeepFlags;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Div64Code, sizeof(Div64Code), &Stop) == WAFEX_CIR_STEP_FALLBACK_JIT);
    CHECK(Gpr[0] == 20ULL && Gpr[1] == 0ULL && Gpr[2] == 0xdeadbeefULL &&
          (Run.flags & KeepFlags) == KeepFlags && Run.pc == EntryDiv64 && Gpr[4] == Rsp0 &&
          S.StoreWrites == DivWritesBefore);

    // (xxiv-b) H3 W407 real-FEX TestZ/AdcSetc/SbbSetb/OrLshl/OrLshr/Bfxil execution & flags checks
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryTestZSete, TestZSeteCode, sizeof(TestZSeteCode),
                                          TestZSeteExp.Cir3Bytes.data(), static_cast<uint32_t>(TestZSeteExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0x5500ULL; Gpr[1] = 0x00ffULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryTestZSete; Run.budget = 16u; Run.flags = (1ULL << 11) | 1ULL; // OF=1, CF=1 -> cleared
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, TestZSeteCode, sizeof(TestZSeteCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x5501ULL && ((Run.flags >> 6) & 1u) == 1u && ((Run.flags >> 11) & 1u) == 0u &&
          (Run.flags & 1u) == 0u && Run.pc == RetTarget && Gpr[4] == StackTop);

    Gpr[0] = 0x8000000000000000ULL; Gpr[1] = 0x8000000000000000ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryTestZSete; Run.budget = 16u; Run.flags = (1ULL << 11) | (1ULL << 6) | 1ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, TestZSeteCode, sizeof(TestZSeteCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x8000000000000000ULL && ((Run.flags >> 6) & 1u) == 0u && ((Run.flags >> 11) & 1u) == 0u &&
          (Run.flags & 1u) == 0u && Run.pc == RetTarget && Gpr[4] == StackTop);

    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryAdcSetc, AdcSetcCode, sizeof(AdcSetcCode),
                                          AdcSetcExp.Cir3Bytes.data(), static_cast<uint32_t>(AdcSetcExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0xffffffffffffffffULL; Gpr[1] = 0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryAdcSetc; Run.budget = 16u; Run.flags = 1ULL; // CF=1 -> wrap with carry=1 -> setb sets al=1
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, AdcSetcCode, sizeof(AdcSetcCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 1ULL && (Run.flags & 1u) == 1u && ((Run.flags >> 6) & 1u) == 1u &&
          ((Run.flags >> 11) & 1u) == 0u && Run.pc == RetTarget && Gpr[4] == StackTop);

    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntrySbbSetb, SbbSetbCode, sizeof(SbbSetbCode),
                                          SbbSetbExp.Cir3Bytes.data(), static_cast<uint32_t>(SbbSetbExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0ULL; Gpr[1] = 0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntrySbbSetb; Run.budget = 16u; Run.flags = 1ULL; // 0 - 0 - 1 = ~0, borrow=1 -> al=1
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, SbbSetbCode, sizeof(SbbSetbCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0xffffffffffffff01ULL && (Run.flags & 1u) == 1u && ((Run.flags >> 7) & 1u) == 1u &&
          ((Run.flags >> 6) & 1u) == 0u && ((Run.flags >> 11) & 1u) == 0u && Run.pc == RetTarget && Gpr[4] == StackTop);

    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryOrLshl, OrLshlCode, sizeof(OrLshlCode),
                                          OrLshlExp.Cir3Bytes.data(), static_cast<uint32_t>(OrLshlExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0x1005ULL; Gpr[6] = 0x0abcULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryOrLshl; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, OrLshlCode, sizeof(OrLshlCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == (0x1005ULL | (0x0abcULL << 4)) && Run.pc == RetTarget && Gpr[4] == StackTop);

    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryOrLshr, OrLshrCode, sizeof(OrLshrCode),
                                          OrLshrExp.Cir3Bytes.data(), static_cast<uint32_t>(OrLshrExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0x1005ULL; Gpr[6] = 0x0ab0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryOrLshr; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, OrLshrCode, sizeof(OrLshrCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == (0x1005ULL | (0x0ab0ULL >> 4)) && Run.pc == RetTarget && Gpr[4] == StackTop);

    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryBfxil, BfxilCode, sizeof(BfxilCode),
                                          BfxilExp.Cir3Bytes.data(), static_cast<uint32_t>(BfxilExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0xdeadbeef123456ffULL; Gpr[6] = 0x000000000000a500ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryBfxil; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, BfxilCode, sizeof(BfxilCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x00000000123456a5ULL && Run.pc == RetTarget && Gpr[4] == StackTop);

    // (xxiv-c) H3 W408 real-FEX AdcZero/AndShift/XorShift/XornShift/UMull/SMull execution & flags checks
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryAdcZero, AdcZeroCode, sizeof(AdcZeroCode),
                                          AdcZeroExp.Cir3Bytes.data(), static_cast<uint32_t>(AdcZeroExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0xffffffffffffffffULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryAdcZero; Run.budget = 16u; Run.flags = 1ULL; // CF=1 -> 0, ZF=1, CF=1, AF=1, PF=1, OF=0, SF=0
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, AdcZeroCode, sizeof(AdcZeroCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0ULL && (Run.flags & 1u) == 1u && ((Run.flags >> 6) & 1u) == 1u &&
          ((Run.flags >> 7) & 1u) == 0u && ((Run.flags >> 11) & 1u) == 0u && Run.pc == RetTarget && Gpr[4] == StackTop);

    Gpr[0] = 0x7fffffffffffffffULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryAdcZero; Run.budget = 16u; Run.flags = 1ULL; // signed overflow -> OF=1, SF=1, CF=0, ZF=0
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, AdcZeroCode, sizeof(AdcZeroCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x8000000000000000ULL && (Run.flags & 1u) == 0u && ((Run.flags >> 6) & 1u) == 0u &&
          ((Run.flags >> 7) & 1u) == 1u && ((Run.flags >> 11) & 1u) == 1u && Run.pc == RetTarget && Gpr[4] == StackTop);

    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryAndShift, AndShiftCode, sizeof(AndShiftCode),
                                          AndShiftExp.Cir3Bytes.data(), static_cast<uint32_t>(AndShiftExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0x0ff0ULL; Gpr[6] = 0x00abULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryAndShift; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, AndShiftCode, sizeof(AndShiftCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == (0x0ff0ULL & (0x00abULL << 4)) && Run.pc == RetTarget && Gpr[4] == StackTop);

    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryXorShift, XorShiftCode, sizeof(XorShiftCode),
                                          XorShiftExp.Cir3Bytes.data(), static_cast<uint32_t>(XorShiftExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0x00ffULL; Gpr[6] = 0x0ab0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryXorShift; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, XorShiftCode, sizeof(XorShiftCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == (0x00ffULL ^ (0x0ab0ULL >> 4)) && Run.pc == RetTarget && Gpr[4] == StackTop);

    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryXornShift, XornShiftCode, sizeof(XornShiftCode),
                                          XornShiftExp.Cir3Bytes.data(), static_cast<uint32_t>(XornShiftExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0x1234ULL; Gpr[6] = 0x00f0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryXornShift; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, XornShiftCode, sizeof(XornShiftCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == (0x1234ULL ^ ~(0x00f0ULL << 4)) && Run.pc == RetTarget && Gpr[4] == StackTop);

    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryUMull, UMullCode, sizeof(UMullCode),
                                          UMullExp.Cir3Bytes.data(), static_cast<uint32_t>(UMullExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0xdeadbeef80000000ULL; Gpr[1] = 0xcafebabe00000004ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryUMull; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, UMullCode, sizeof(UMullCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x0000000200000000ULL && Run.pc == RetTarget && Gpr[4] == StackTop);

    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntrySMull, SMullCode, sizeof(SMullCode),
                                          SMullExp.Cir3Bytes.data(), static_cast<uint32_t>(SMullExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0x00000000fffffffcULL; Gpr[1] = 0x0000000000000005ULL; Gpr[4] = Rsp0; // -4 * 5 = -20
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntrySMull; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, SMullCode, sizeof(SMullCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == static_cast<uint64_t>(-20LL) && Run.pc == RetTarget && Gpr[4] == StackTop);

    // (xxiv-d) H3 W409 real-FEX RotateFlags & LoadMem execution & flags checks
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryRolRax1, RolRax1Code, sizeof(RolRax1Code),
                                          RolRax1Exp.Cir3Bytes.data(), static_cast<uint32_t>(RolRax1Exp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0x8000000000000001ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    const uint64_t PreserveSZPA = (1ULL << 7) | (1ULL << 6) | (1ULL << 4) | (1ULL << 2);
    Run.pc = EntryRolRax1; Run.budget = 16u; Run.flags = PreserveSZPA; // res=0x03 -> CF=1, OF=0^1=1, SZPA preserved
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, RolRax1Code, sizeof(RolRax1Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x0000000000000003ULL && (Run.flags & 1u) == 1u && ((Run.flags >> 11) & 1u) == 1u &&
          (Run.flags & PreserveSZPA) == PreserveSZPA && Run.pc == RetTarget && Gpr[4] == StackTop);

    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryRorEax5, RorEax5Code, sizeof(RorEax5Code),
                                          RorEax5Exp.Cir3Bytes.data(), static_cast<uint32_t>(RorEax5Exp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0xffff000000000010ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryRorEax5; Run.budget = 16u; Run.flags = PreserveSZPA | 1ULL; // res=0x80000000 -> CF=1
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, RorEax5Code, sizeof(RorEax5Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x0000000080000000ULL && (Run.flags & 1u) == 1u &&
          (Run.flags & PreserveSZPA) == PreserveSZPA && Run.pc == RetTarget && Gpr[4] == StackTop);

    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryRolRaxCl, RolRaxClCode, sizeof(RolRaxClCode),
                                          RolRaxClExp.Cir3Bytes.data(), static_cast<uint32_t>(RolRaxClExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0x1234ULL; Gpr[1] = 0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryRolRaxCl; Run.budget = 16u; Run.flags = KeepFlags;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, RolRaxClCode, sizeof(RolRaxClCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x1234ULL && (Run.flags & KeepFlags) == KeepFlags && Run.pc == RetTarget && Gpr[4] == StackTop);

    Gpr[0] = 0x8000000000000000ULL; Gpr[1] = 1ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryRolRaxCl; Run.budget = 16u; Run.flags = PreserveSZPA; // res=1 -> CF=1, OF=0^1=1
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, RolRaxClCode, sizeof(RolRaxClCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 1ULL && (Run.flags & 1u) == 1u && ((Run.flags >> 11) & 1u) == 1u &&
          (Run.flags & PreserveSZPA) == PreserveSZPA && Run.pc == RetTarget && Gpr[4] == StackTop);

    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryRorAlCl, RorAlClCode, sizeof(RorAlClCode),
                                          RorAlClExp.Cir3Bytes.data(), static_cast<uint32_t>(RorAlClExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0xdead000000000001ULL; Gpr[1] = 1ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryRorAlCl; Run.budget = 16u; Run.flags = PreserveSZPA; // al: 0x01 ror 1 = 0x80 -> CF=1, OF=1^0=1
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, RorAlClCode, sizeof(RorAlClCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0xdead000000000080ULL && (Run.flags & 1u) == 1u && ((Run.flags >> 11) & 1u) == 1u &&
          (Run.flags & PreserveSZPA) == PreserveSZPA && Run.pc == RetTarget && Gpr[4] == StackTop);

    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryLoadPlain, LoadPlainCode, sizeof(LoadPlainCode),
                                          LoadPlainExp.Cir3Bytes.data(), static_cast<uint32_t>(LoadPlainExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryLoadDisp, LoadDispCode, sizeof(LoadDispCode),
                                          LoadDispExp.Cir3Bytes.data(), static_cast<uint32_t>(LoadDispExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    const uint64_t LoadVal = 0x0123456789abcdefULL;
    const uint32_t LoadVal32 = 0x89abcdefu;
    std::memcpy(S.DataPage + 0u, &LoadVal, sizeof(LoadVal));
    std::memcpy(S.DataPage + 16u, &LoadVal32, sizeof(LoadVal32));
    Gpr[7] = S.DataBase; Gpr[0] = 0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryLoadPlain; Run.budget = 16u; Run.flags = KeepFlags;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, LoadPlainCode, sizeof(LoadPlainCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == LoadVal && (Run.flags & KeepFlags) == KeepFlags && Run.pc == RetTarget && Gpr[4] == StackTop);

    Gpr[7] = S.DataBase; Gpr[0] = ~0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryLoadDisp; Run.budget = 16u; Run.flags = KeepFlags;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, LoadDispCode, sizeof(LoadDispCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == static_cast<uint64_t>(LoadVal32) && (Run.flags & KeepFlags) == KeepFlags && Run.pc == RetTarget && Gpr[4] == StackTop);

    // (xxiv-e) H3 W410 real-FEX Atomic RMW execution, flags, and RO-page fault checks
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryXchgMem, XchgMemCode, sizeof(XchgMemCode),
                                          XchgMemExp.Cir3Bytes.data(), static_cast<uint32_t>(XchgMemExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    {
      uint64_t MemV = 0x1111222233334444ULL, GotV = 0ULL;
      std::memcpy(S.DataPage + 0x40u, &MemV, sizeof(MemV));
      Gpr[6] = S.DataBase + 0x40u; Gpr[0] = 0x5555666677778888ULL; Gpr[4] = Rsp0;
      std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryXchgMem; Run.budget = 16u; Run.flags = KeepFlags;
      SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, XchgMemCode, sizeof(XchgMemCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(&GotV, S.DataPage + 0x40u, sizeof(GotV));
      CHECK(Gpr[0] == 0x1111222233334444ULL && GotV == 0x5555666677778888ULL &&
            (Run.flags & KeepFlags) == KeepFlags && Run.pc == RetTarget && Gpr[4] == StackTop);
    }
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryLockXadd, LockXaddCode, sizeof(LockXaddCode),
                                          LockXaddExp.Cir3Bytes.data(), static_cast<uint32_t>(LockXaddExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    {
      uint64_t MemV = 100ULL, GotV = 0ULL;
      std::memcpy(S.DataPage + 0x48u, &MemV, sizeof(MemV));
      Gpr[6] = S.DataBase + 0x48u; Gpr[0] = 23ULL; Gpr[4] = Rsp0;
      std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryLockXadd; Run.budget = 16u; Run.flags = 0x001u;
      SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, LockXaddCode, sizeof(LockXaddCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(&GotV, S.DataPage + 0x48u, sizeof(GotV));
      CHECK(Gpr[0] == 100ULL && GotV == 123ULL && (Run.flags & 0x45u) == 0x04u && Run.pc == RetTarget && Gpr[4] == StackTop);
    }
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryLockCas, LockCasCode, sizeof(LockCasCode),
                                          LockCasExp.Cir3Bytes.data(), static_cast<uint32_t>(LockCasExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    {
      uint64_t MemV = 0x42ULL, GotV = 0ULL;
      std::memcpy(S.DataPage + 0x50u, &MemV, sizeof(MemV));
      Gpr[6] = S.DataBase + 0x50u; Gpr[0] = 0x42ULL; Gpr[2] = 0x99ULL; Gpr[4] = Rsp0;
      std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryLockCas; Run.budget = 16u; Run.flags = 0u;
      SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, LockCasCode, sizeof(LockCasCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(&GotV, S.DataPage + 0x50u, sizeof(GotV));
      CHECK(Gpr[0] == 0x42ULL && GotV == 0x99ULL && ((Run.flags >> 6) & 1u) == 1u && Run.pc == RetTarget && Gpr[4] == StackTop);
      Gpr[6] = S.DataBase + 0x50u; Gpr[0] = 0x11ULL; Gpr[2] = 0x77ULL; Gpr[4] = Rsp0;
      std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryLockCas; Run.budget = 16u; Run.flags = 0x40u;
      SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, LockCasCode, sizeof(LockCasCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(&GotV, S.DataPage + 0x50u, sizeof(GotV));
      CHECK(Gpr[0] == 0x99ULL && GotV == 0x99ULL && ((Run.flags >> 6) & 1u) == 0u && Run.pc == RetTarget && Gpr[4] == StackTop);
      const uint64_t WritesBefore = S.StoreWrites;
      S.DataReadOnly = true;
      Gpr[6] = S.DataBase + 0x50u; Gpr[0] = 0x11ULL; Gpr[2] = 0x77ULL; Gpr[4] = Rsp0;
      std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryLockCas; Run.budget = 16u; Run.flags = 0x40u;
      SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, LockCasCode, sizeof(LockCasCode), &Stop) != WAFEX_CIR_STEP_EXECUTED);
      S.DataReadOnly = false;
      std::memcpy(&GotV, S.DataPage + 0x50u, sizeof(GotV));
      CHECK(S.StoreWrites == WritesBefore && GotV == 0x99ULL);
    }
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryLockAdd, LockAddCode, sizeof(LockAddCode),
                                          LockAddExp.Cir3Bytes.data(), static_cast<uint32_t>(LockAddExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryLockSub, LockSubCode, sizeof(LockSubCode),
                                          LockSubExp.Cir3Bytes.data(), static_cast<uint32_t>(LockSubExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryLockAnd, LockAndCode, sizeof(LockAndCode),
                                          LockAndExp.Cir3Bytes.data(), static_cast<uint32_t>(LockAndExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryLockOr, LockOrCode, sizeof(LockOrCode),
                                          LockOrExp.Cir3Bytes.data(), static_cast<uint32_t>(LockOrExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryLockXor, LockXorCode, sizeof(LockXorCode),
                                          LockXorExp.Cir3Bytes.data(), static_cast<uint32_t>(LockXorExp.Cir3Bytes.size()),
                                          WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    {
      uint64_t M = 0x10ULL, Got = 0ULL;
      std::memcpy(S.DataPage + 0x58u, &M, sizeof(M));
      Gpr[6] = S.DataBase + 0x58u; Gpr[0] = 0x05ULL; Gpr[4] = Rsp0;
      std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryLockAdd; Run.budget = 16u; Run.flags = 0u; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, LockAddCode, sizeof(LockAddCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(&Got, S.DataPage + 0x58u, sizeof(Got)); CHECK(Got == 0x15ULL);
      uint32_t M32 = 0x15u, Got32 = 0u;
      std::memcpy(S.DataPage + 0x5cu, &M32, sizeof(M32));
      Gpr[6] = S.DataBase + 0x5cu; Gpr[0] = 0x15u; Gpr[4] = Rsp0;
      std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryLockSub; Run.budget = 16u; Run.flags = 0u; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, LockSubCode, sizeof(LockSubCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(&Got32, S.DataPage + 0x5cu, sizeof(Got32)); CHECK(Got32 == 0u && ((Run.flags >> 6) & 1u) == 1u);
      M = 0xf0f0ULL; std::memcpy(S.DataPage + 0x60u, &M, sizeof(M));
      Gpr[6] = S.DataBase + 0x60u; Gpr[0] = 0x0ff0ULL; Gpr[4] = Rsp0;
      std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryLockAnd; Run.budget = 16u; Run.flags = 0u; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, LockAndCode, sizeof(LockAndCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(&Got, S.DataPage + 0x60u, sizeof(Got)); CHECK(Got == 0x00f0ULL);
      Gpr[6] = S.DataBase + 0x60u; Gpr[0] = 0x0f00ULL; Gpr[4] = Rsp0;
      std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryLockOr; Run.budget = 16u; Run.flags = 0u; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, LockOrCode, sizeof(LockOrCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(&Got, S.DataPage + 0x60u, sizeof(Got)); CHECK(Got == 0x0ff0ULL);
      Gpr[6] = S.DataBase + 0x60u; Gpr[0] = 0x0ff0ULL; Gpr[4] = Rsp0;
      std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryLockXor; Run.budget = 16u; Run.flags = 0u; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, LockXorCode, sizeof(LockXorCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(&Got, S.DataPage + 0x60u, sizeof(Got)); CHECK(Got == 0ULL && ((Run.flags >> 6) & 1u) == 1u);
    }

    // (xxiv-f) H3 W411 real-FEX SSE2/SSSE3 integer vector checks (zero flags clobbered)
    {
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPandn, VecPandnCode, sizeof(VecPandnCode),
                                            VecPandnExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPandnExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x0f0f0f0f0f0f0f0fULL; Xmm[0][1] = 0x00ff00ff00ff00ffULL;
      Xmm[1][0] = 0x00ff00ff00ff00ffULL; Xmm[1][1] = 0xffffffffffffffffULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPandn; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPandnCode, sizeof(VecPandnCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x00f000f000f000f0ULL && Xmm[0][1] == 0xff00ff00ff00ff00ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecZeroScan, VecZeroScanCode, sizeof(VecZeroScanCode),
                                            VecZeroScanExp.Cir3Bytes.data(), static_cast<uint32_t>(VecZeroScanExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x4142004445464748ULL; Xmm[0][1] = 0x0051525354555657ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecZeroScan; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecZeroScanCode, sizeof(VecZeroScanCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[0] == 0x8020ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecShiftLL, VecShiftLLCode, sizeof(VecShiftLLCode),
                                            VecShiftLLExp.Cir3Bytes.data(), static_cast<uint32_t>(VecShiftLLExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x4000000100000003ULL; Xmm[0][1] = 0xffffffff00000000ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecShiftLL; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecShiftLLCode, sizeof(VecShiftLLCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x000000040000000cULL && Xmm[0][1] == 0x7ffffffc00000000ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPsrad, VecPsradCode, sizeof(VecPsradCode),
                                            VecPsradExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPsradExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x00000080ffffff00ULL; Xmm[0][1] = 0x8000000000000010ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPsrad; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPsradCode, sizeof(VecPsradCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x00000008fffffff0ULL && Xmm[0][1] == 0xf800000000000001ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecMinMax, VecMinMaxCode, sizeof(VecMinMaxCode),
                                            VecMinMaxExp.Cir3Bytes.data(), static_cast<uint32_t>(VecMinMaxExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x01020304ff807f00ULL; Xmm[0][1] = 0x1020304050607080ULL;
      Xmm[1][0] = 0x05010302008001ffULL; Xmm[1][1] = 0x111f313f515f717fULL;
      Xmm[2][0] = 0x0202020202020202ULL; Xmm[2][1] = 0x4040404040404040ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecMinMax; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecMinMaxCode, sizeof(VecMinMaxCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x0202030202800202ULL && Xmm[0][1] == 0x40404040505f707fULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPalignr, VecPalignrCode, sizeof(VecPalignrCode),
                                            VecPalignrExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPalignrExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x1716151413121110ULL; Xmm[0][1] = 0x1f1e1d1c1b1a1918ULL;
      Xmm[1][0] = 0x0706050403020100ULL; Xmm[1][1] = 0x0f0e0d0c0b0a0908ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPalignr; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPalignrCode, sizeof(VecPalignrCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x0c0b0a0908070605ULL && Xmm[0][1] == 0x14131211100f0e0dULL && (Run.flags & KeepFlags) == KeepFlags);
    }

    // (xxiv-g) H3 W412 real-FEX SSE2/SSSE3 vector cmp/unary/shuffle checks (zero flags clobbered)
    {
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPcmpgtb, VecPcmpgtbCode, sizeof(VecPcmpgtbCode),
                                            VecPcmpgtbExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPcmpgtbExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x007f80ff01fe40c0ULL; Xmm[0][1] = 0x05f511ee7e8100ffULL;
      Xmm[1][0] = 0x01807f00fe01c040ULL; Xmm[1][1] = 0xf505ee11817e807fULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPcmpgtb; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPcmpgtbCode, sizeof(VecPcmpgtbCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x00ff0000ff00ff00ULL && Xmm[0][1] == 0xff00ff00ff00ff00ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPcmpgtd, VecPcmpgtdCode, sizeof(VecPcmpgtdCode),
                                            VecPcmpgtdExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPcmpgtdExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x00000001ffffffffULL; Xmm[0][1] = 0x800000007fffffffULL;
      Xmm[1][0] = 0x0000000100000000ULL; Xmm[1][1] = 0x7fffffff80000000ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPcmpgtd; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPcmpgtdCode, sizeof(VecPcmpgtdCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x0000000000000000ULL && Xmm[0][1] == 0x00000000ffffffffULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPcmpeqd, VecPcmpeqdCode, sizeof(VecPcmpeqdCode),
                                            VecPcmpeqdExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPcmpeqdExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x1234567800000000ULL; Xmm[0][1] = 0xffffffffdeadbeefULL;
      Xmm[1][0] = 0x1234567900000000ULL; Xmm[1][1] = 0xfffffffffeedfaceULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPcmpeqd; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPcmpeqdCode, sizeof(VecPcmpeqdCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x00000000ffffffffULL && Xmm[0][1] == 0xffffffff00000000ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPabsd, VecPabsdCode, sizeof(VecPabsdCode),
                                            VecPabsdExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPabsdExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0xfffffffe80000000ULL; Xmm[0][1] = 0x00000005ffffffffULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPabsd; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPabsdCode, sizeof(VecPabsdCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x0000000280000000ULL && Xmm[0][1] == 0x0000000500000001ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPabsw, VecPabswCode, sizeof(VecPabswCode),
                                            VecPabswExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPabswExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[1][0] = 0x8000ffff00017fffULL; Xmm[1][1] = 0xff8000008001fffeULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPabsw; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPabswCode, sizeof(VecPabswCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x8000000100017fffULL && Xmm[0][1] == 0x008000007fff0002ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPshufd, VecPshufdCode, sizeof(VecPshufdCode),
                                            VecPshufdExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPshufdExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[1][0] = 0x1111111100000000ULL; Xmm[1][1] = 0x3333333322222222ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPshufd; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPshufdCode, sizeof(VecPshufdCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x2222222222222222ULL && Xmm[0][1] == 0x2222222222222222ULL && (Run.flags & KeepFlags) == KeepFlags);
    }

    // (xxiv-h) H3 W413 real-FEX SSE2/SSE4.1 vector mul/sat checks (zero flags clobbered)
    {
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPmullw, VecPmullwCode, sizeof(VecPmullwCode),
                                            VecPmullwExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPmullwExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x000300020001ffffULL; Xmm[0][1] = 0x80007fff00050004ULL;
      Xmm[1][0] = 0x0004000500060002ULL; Xmm[1][1] = 0x0002000300070008ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPmullw; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPmullwCode, sizeof(VecPmullwCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x000c000a0006fffeULL && Xmm[0][1] == 0x00007ffd00230020ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPmulld, VecPmulldCode, sizeof(VecPmulldCode),
                                            VecPmulldExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPmulldExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x00000003fffffffeULL; Xmm[0][1] = 0x0001000000000007ULL;
      Xmm[1][0] = 0x0000000500000004ULL; Xmm[1][1] = 0x00010000fffffffdULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPmulld; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPmulldCode, sizeof(VecPmulldCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x0000000ffffffff8ULL && Xmm[0][1] == 0x00000000ffffffebULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPaddusb, VecPaddusbCode, sizeof(VecPaddusbCode),
                                            VecPaddusbExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPaddusbExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0xf0807f0100fffe10ULL; Xmm[0][1] = 0x55aa00ff12345678ULL;
      Xmm[1][0] = 0x2090010200010510ULL; Xmm[1][1] = 0x55aa0100eef0dc88ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPaddusb; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPaddusbCode, sizeof(VecPaddusbCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0xffff800300ffff20ULL && Xmm[0][1] == 0xaaff01ffffffffffULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPsubsb, VecPsubsbCode, sizeof(VecPsubsbCode),
                                            VecPsubsbExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPsubsbExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x807f0001fffe7081ULL; Xmm[0][1] = 0x102030405060707fULL;
      Xmm[1][0] = 0x01ff0102027f7f05ULL; Xmm[1][1] = 0x8080808080808080ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPsubsb; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPsubsbCode, sizeof(VecPsubsbCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x807ffffffd80f180ULL && Xmm[0][1] == 0x7f7f7f7f7f7f7f7fULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPaddsw, VecPaddswCode, sizeof(VecPaddswCode),
                                            VecPaddswExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPaddswExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x7fff80000005fffaULL; Xmm[0][1] = 0x4000c0007ff08010ULL;
      Xmm[1][0] = 0x0002ffff00060007ULL; Xmm[1][1] = 0x4001c0000020ffe0ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPaddsw; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPaddswCode, sizeof(VecPaddswCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x7fff8000000b0001ULL && Xmm[0][1] == 0x7fff80007fff8000ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPsubusw, VecPsubuswCode, sizeof(VecPsubuswCode),
                                            VecPsubuswExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPsubuswExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x00050000ffff8000ULL; Xmm[0][1] = 0x123456789abcdef0ULL;
      Xmm[1][0] = 0x0006000100018001ULL; Xmm[1][1] = 0x123456790000ffffULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPsubusw; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPsubuswCode, sizeof(VecPsubuswCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x00000000fffe0000ULL && Xmm[0][1] == 0x000000009abc0000ULL && (Run.flags & KeepFlags) == KeepFlags);
    }

    // (xxiv-i) H3 W414 real-FEX SSE2/SSSE3 vector shuf/shift/pack/mulh/avg checks (zero flags clobbered)
    {
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPshufb, VecPshufbCode, sizeof(VecPshufbCode),
                                            VecPshufbExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPshufbExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x1716151413121110ULL; Xmm[0][1] = 0x1f1e1d1c1b1a1918ULL;
      Xmm[1][0] = 0x800f00ff07031201ULL; Xmm[1][1] = 0x900a05020e08810cULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPshufb; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPshufbCode, sizeof(VecPshufbCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x001f100017131211ULL && Xmm[0][1] == 0x001a15121e18001cULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPsllwR, VecPsllwRCode, sizeof(VecPsllwRCode),
                                            VecPsllwRExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPsllwRExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x800140020003ffffULL; Xmm[0][1] = 0x123456789abcdef0ULL;
      Xmm[1][0] = 3ULL; Xmm[1][1] = 0ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPsllwR; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPsllwRCode, sizeof(VecPsllwRCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x000800100018fff8ULL && Xmm[0][1] == 0x91a0b3c0d5e0f780ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPsrlwR, VecPsrlwRCode, sizeof(VecPsrlwRCode),
                                            VecPsrlwRExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPsrlwRExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x800140020003ffffULL; Xmm[0][1] = 0x123456789abcdef0ULL;
      Xmm[1][0] = 20ULL; Xmm[1][1] = 0ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPsrlwR; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPsrlwRCode, sizeof(VecPsrlwRCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x0ULL && Xmm[0][1] == 0x0ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPackuswb, VecPackuswbCode, sizeof(VecPackuswbCode),
                                            VecPackuswbExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPackuswbExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x010000ff00800000ULL; Xmm[0][1] = 0xffff80007fff0001ULL;
      Xmm[1][0] = 0x007f00fe0200fff0ULL; Xmm[1][1] = 0x000000010040fffeULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPackuswb; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPackuswbCode, sizeof(VecPackuswbCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x0000ff01ffff8000ULL && Xmm[0][1] == 0x000140007ffeff00ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPmulhw, VecPmulhwCode, sizeof(VecPmulhwCode),
                                            VecPmulhwExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPmulhwExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x400080007fff0003ULL; Xmm[0][1] = 0xc0002000fffe0005ULL;
      Xmm[1][0] = 0x400080007fff4000ULL; Xmm[1][1] = 0x4000001080000002ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPmulhw; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPmulhwCode, sizeof(VecPmulhwCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x100040003fff0000ULL && Xmm[0][1] == 0xf000000200010000ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPavgb, VecPavgbCode, sizeof(VecPavgbCode),
                                            VecPavgbExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPavgbExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x000102fffe807f55ULL; Xmm[0][1] = 0x123456789abcdef0ULL;
      Xmm[1][0] = 0x000103ffff807e54ULL; Xmm[1][1] = 0xfedcba9876543210ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPavgb; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPavgbCode, sizeof(VecPavgbCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x000103ffff807f55ULL && Xmm[0][1] == 0x8888888888888880ULL && (Run.flags & KeepFlags) == KeepFlags);
    }

    // (xxiv-j) H3 W415 real-FEX SSE4.1/SSE2 vector widen/mul/sad checks (zero flags clobbered)
    {
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPmovsxbw, VecPmovsxbwCode, sizeof(VecPmovsxbwCode),
                                            VecPmovsxbwExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPmovsxbwExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[1][0] = 0x807fff01007e81feULL; Xmm[1][1] = 0ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPmovsxbw; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPmovsxbwCode, sizeof(VecPmovsxbwCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x0000007eff81fffeULL && Xmm[0][1] == 0xff80007fffff0001ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPmovzxwd, VecPmovzxwdCode, sizeof(VecPmovzxwdCode),
                                            VecPmovzxwdExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPmovzxwdExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[1][0] = 0x80017fff0001ffffULL; Xmm[1][1] = 0ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPmovzxwd; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPmovzxwdCode, sizeof(VecPmovzxwdCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x000000010000ffffULL && Xmm[0][1] == 0x0000800100007fffULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPmovzxbw, VecPmovzxbwCode, sizeof(VecPmovzxbwCode),
                                            VecPmovzxbwExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPmovzxbwExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[1][0] = 0x807fff01007e81feULL; Xmm[1][1] = 0ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPmovzxbw; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPmovzxbwCode, sizeof(VecPmovzxbwCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x0000007e008100feULL && Xmm[0][1] == 0x0080007f00ff0001ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPmuludq, VecPmuludqCode, sizeof(VecPmuludqCode),
                                            VecPmuludqExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPmuludqExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0xdeadbeef00000003ULL; Xmm[0][1] = 0xfeedfaceffffffffULL;
      Xmm[1][0] = 0x1111111100000007ULL; Xmm[1][1] = 0x2222222200000002ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPmuludq; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPmuludqCode, sizeof(VecPmuludqCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x15ULL && Xmm[0][1] == 0x1fffffffeULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPmuldq, VecPmuldqCode, sizeof(VecPmuldqCode),
                                            VecPmuldqExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPmuldqExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0xdeadbeeffffffffdULL; Xmm[0][1] = 0xfeedface80000000ULL;
      Xmm[1][0] = 0x1111111100000007ULL; Xmm[1][1] = 0x2222222200000002ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPmuldq; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPmuldqCode, sizeof(VecPmuldqCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0xffffffffffffffebULL && Xmm[0][1] == 0xffffffff00000000ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPsadbw, VecPsadbwCode, sizeof(VecPsadbwCode),
                                            VecPsadbwExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPsadbwExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x01020304ff807f00ULL; Xmm[0][1] = 0x1020304050607080ULL;
      Xmm[1][0] = 0x0101010100800105ULL; Xmm[1][1] = 0x1120304050607082ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPsadbw; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPsadbwCode, sizeof(VecPsadbwCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x188ULL && Xmm[0][1] == 0x3ULL && (Run.flags & KeepFlags) == KeepFlags);
    }

    // (xxiv-k) H3 W416 real-FEX SSE4.2/PCLMUL/SSSE3 crc32/pclmulqdq/phadd checks (zero flags clobbered)
    {
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryCrc32l, Crc32lCode, sizeof(Crc32lCode),
                                            Crc32lExp.Cir3Bytes.data(), static_cast<uint32_t>(Crc32lExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Gpr[0] = 0xdeadbeef12345678ULL; Gpr[2] = 0xfeedface01020304ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryCrc32l; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Crc32lCode, sizeof(Crc32lCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[0] == 0x00000000be561459ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryCrc32q, Crc32qCode, sizeof(Crc32qCode),
                                            Crc32qExp.Cir3Bytes.data(), static_cast<uint32_t>(Crc32qExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Gpr[0] = 0xdeadbeef12345678ULL; Gpr[2] = 0x0123456789abcdefULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryCrc32q; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Crc32qCode, sizeof(Crc32qCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[0] == 0x00000000a3d207beULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryPclmul00, Pclmul00Code, sizeof(Pclmul00Code),
                                            Pclmul00Exp.Cir3Bytes.data(), static_cast<uint32_t>(Pclmul00Exp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x123456789abcdef1ULL; Xmm[0][1] = 0xaaaaaaaaaaaaaaaaULL;
      Xmm[1][0] = 0x0f1e2d3c4b5a6978ULL; Xmm[1][1] = 0xbbbbbbbbbbbbbbbbULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryPclmul00; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Pclmul00Code, sizeof(Pclmul00Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x0df2dcfeb2f663f8ULL && Xmm[0][1] == 0x00eef3c0fbae0882ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryPclmul11, Pclmul11Code, sizeof(Pclmul11Code),
                                            Pclmul11Exp.Cir3Bytes.data(), static_cast<uint32_t>(Pclmul11Exp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x1111111111111111ULL; Xmm[0][1] = 0xfedcba9876543211ULL;
      Xmm[1][0] = 0x2222222222222222ULL; Xmm[1][1] = 0x8000000000000003ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryPclmul11; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Pclmul11Code, sizeof(Pclmul11Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x8365cfa89afc5633ULL && Xmm[0][1] == 0x7f6e5d4c3b2a1909ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPhaddw, VecPhaddwCode, sizeof(VecPhaddwCode),
                                            VecPhaddwExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPhaddwExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x7fff00028000ffffULL; Xmm[0][1] = 0x0001000200030004ULL;
      Xmm[1][0] = 0xffff000112345678ULL; Xmm[1][1] = 0x800080000005000aULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPhaddw; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPhaddwCode, sizeof(VecPhaddwCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x0003000780017fffULL && Xmm[0][1] == 0x0000000f000068acULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPhaddd, VecPhadddCode, sizeof(VecPhadddCode),
                                            VecPhadddExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPhadddExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0xffffffff00000003ULL; Xmm[0][1] = 0x7fffffff00000001ULL;
      Xmm[1][0] = 0x8000000080000000ULL; Xmm[1][1] = 0x0000001000000020ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPhaddd; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPhadddCode, sizeof(VecPhadddCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x8000000000000002ULL && Xmm[0][1] == 0x0000003000000000ULL && (Run.flags & KeepFlags) == KeepFlags);
    }

    // (xxiv-l) H3 W417 real-FEX AES-NI checks (objdump + Intel silicon verified, zero flags clobbered)
    {
      const uint64_t AesS0 = 0x3322110077665544ULL, AesS1 = 0xbbaa9988ffeeddccULL;
      const uint64_t AesK0 = 0x0706050403020100ULL, AesK1 = 0x0f0e0d0c0b0a0908ULL;
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryAesEnc, AesEncCode, sizeof(AesEncCode),
                                            AesEncExp.Cir3Bytes.data(), static_cast<uint32_t>(AesEncExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = AesS0; Xmm[0][1] = AesS1; Xmm[1][0] = AesK0; Xmm[1][1] = AesK1;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryAesEnc; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, AesEncCode, sizeof(AesEncCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x3ee3e5c34bee9769ULL && Xmm[0][1] == 0x1b31920596971347ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryAesEncLast, AesEncLastCode, sizeof(AesEncLastCode),
                                            AesEncLastExp.Cir3Bytes.data(), static_cast<uint32_t>(AesEncLastExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = AesS0; Xmm[0][1] = AesS1; Xmm[1][0] = AesK0; Xmm[1][1] = AesK1;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryAesEncLast; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, AesEncLastCode, sizeof(AesEncLastCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0xf2aac467e92a831bULL && Xmm[0][1] == 0x199df1c8c839e743ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryAesDec, AesDecCode, sizeof(AesDecCode),
                                            AesDecExp.Cir3Bytes.data(), static_cast<uint32_t>(AesDecExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = AesS0; Xmm[0][1] = AesS1; Xmm[1][0] = AesK0; Xmm[1][1] = AesK1;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryAesDec; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, AesDecCode, sizeof(AesDecCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x854d4c2418ee9ee8ULL && Xmm[0][1] == 0xef73adf9c89e1ea1ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryAesDecLast, AesDecLastCode, sizeof(AesDecLastCode),
                                            AesDecLastExp.Cir3Bytes.data(), static_cast<uint32_t>(AesDecLastExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = AesS0; Xmm[0][1] = AesS1; Xmm[1][0] = AesK0; Xmm[1][1] = AesK1;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryAesDecLast; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, AesDecLastCode, sizeof(AesDecLastCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x7a64e856659bf886ULL && Xmm[0][1] == 0x0d9ac49bf5d9ea2fULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryAesImc, AesImcCode, sizeof(AesImcCode),
                                            AesImcExp.Cir3Bytes.data(), static_cast<uint32_t>(AesImcExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[1][0] = AesS0; Xmm[1][1] = AesS1;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryAesImc; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, AesImcCode, sizeof(AesImcCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0xdd88ffaa99ccbbeeULL && Xmm[0][1] == 0x5500772211443366ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryAesKeyGen, AesKeyGenCode, sizeof(AesKeyGenCode),
                                            AesKeyGenExp.Cir3Bytes.data(), static_cast<uint32_t>(AesKeyGenExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[1][0] = AesS0; Xmm[1][1] = AesS1;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryAesKeyGen; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, AesKeyGenCode, sizeof(AesKeyGenCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x63c39399c3938263ULL && Xmm[0][1] == 0xc4eaacf5eaaceec4ULL && (Run.flags & KeepFlags) == KeepFlags);
    }

    // (xxiv-m) H3 W418 real-FEX SHA-NI checks (objdump + Intel silicon verified, zero flags clobbered)
    {
      const uint64_t ShaA0 = 0x67452301efcdab89ULL, ShaA1 = 0x98badcfe10325476ULL;
      const uint64_t ShaB0 = 0xc3d2e1f001234567ULL, ShaB1 = 0x89abcdefdeadbeefULL;
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntrySha1Rnds4, Sha1Rnds4Code, sizeof(Sha1Rnds4Code),
                                            Sha1Rnds4Exp.Cir3Bytes.data(), static_cast<uint32_t>(Sha1Rnds4Exp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = ShaA0; Xmm[0][1] = ShaA1; Xmm[1][0] = ShaB0; Xmm[1][1] = ShaB1;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntrySha1Rnds4; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Sha1Rnds4Code, sizeof(Sha1Rnds4Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0xdecf7df23ad5e4b9ULL && Xmm[0][1] == 0x0acc1fac93680f36ULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntrySha1NextE, Sha1NextECode, sizeof(Sha1NextECode),
                                            Sha1NextEExp.Cir3Bytes.data(), static_cast<uint32_t>(Sha1NextEExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = ShaA0; Xmm[0][1] = ShaA1; Xmm[1][0] = ShaB0; Xmm[1][1] = ShaB1;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntrySha1NextE; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Sha1NextECode, sizeof(Sha1NextECode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0xc3d2e1f001234567ULL && Xmm[0][1] == 0x2fda852edeadbeefULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntrySha1Msg1, Sha1Msg1Code, sizeof(Sha1Msg1Code),
                                            Sha1Msg1Exp.Cir3Bytes.data(), static_cast<uint32_t>(Sha1Msg1Exp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = ShaA0; Xmm[0][1] = ShaA1; Xmm[1][0] = ShaB0; Xmm[1][1] = ShaB1;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntrySha1Msg1; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Sha1Msg1Code, sizeof(Sha1Msg1Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0xeeeeeeee31601566ULL && Xmm[0][1] == 0xffffffffffffffffULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntrySha1Msg2, Sha1Msg2Code, sizeof(Sha1Msg2Code),
                                            Sha1Msg2Exp.Cir3Bytes.data(), static_cast<uint32_t>(Sha1Msg2Exp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = ShaA0; Xmm[0][1] = ShaA1; Xmm[1][0] = ShaB0; Xmm[1][1] = ShaB1;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntrySha1Msg2; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Sha1Msg2Code, sizeof(Sha1Msg2Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0xccccccccc7c6df56ULL && Xmm[0][1] == 0x8c2ec422a7c16b0dULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntrySha256Msg1, Sha256Msg1Code, sizeof(Sha256Msg1Code),
                                            Sha256Msg1Exp.Cir3Bytes.data(), static_cast<uint32_t>(Sha256Msg1Exp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = ShaA0; Xmm[0][1] = ShaA1; Xmm[1][0] = ShaB0; Xmm[1][1] = ShaB1;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntrySha256Msg1; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Sha256Msg1Code, sizeof(Sha256Msg1Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0xe280cd2b36b42380ULL && Xmm[0][1] == 0xb83acb6c694bdc7eULL && (Run.flags & KeepFlags) == KeepFlags);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntrySha256Msg2, Sha256Msg2Code, sizeof(Sha256Msg2Code),
                                            Sha256Msg2Exp.Cir3Bytes.data(), static_cast<uint32_t>(Sha256Msg2Exp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = ShaA0; Xmm[0][1] = ShaA1; Xmm[1][0] = ShaB0; Xmm[1][1] = ShaB1;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntrySha256Msg2; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Sha256Msg2Code, sizeof(Sha256Msg2Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x06ad8214586b6b75ULL && Xmm[0][1] == 0x0a0405e1e8f47258ULL && (Run.flags & KeepFlags) == KeepFlags);
    }

    // (xxiv-n) H3 W419 real-FEX SIMD memory load/store checks (movdqu/movups/movq/movd/scaled/roundtrip)
    {
      uint64_t InQ[2] = {0x0000000200000001ULL, 0x0000000400000003ULL};
      uint64_t OutQ[2] = {0ULL, 0ULL};
      std::memset(S.DataPage, 0, 256u);
      std::memcpy(S.DataPage + 0x00u, InQ, 16u);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecDquAddStore, VecDquAddStoreCode, sizeof(VecDquAddStoreCode),
                                            VecDquAddStoreExp.Cir3Bytes.data(), static_cast<uint32_t>(VecDquAddStoreExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Gpr[7] = S.DataBase; Gpr[6] = S.DataBase + 0x40u;
      Xmm[1][0] = 0x0000002000000010ULL; Xmm[1][1] = 0x0000004000000030ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecDquAddStore; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecDquAddStoreCode, sizeof(VecDquAddStoreCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(OutQ, S.DataPage + 0x40u, 16u);
      CHECK(OutQ[0] == 0x0000002200000011ULL && OutQ[1] == 0x0000004400000033ULL && (Run.flags & KeepFlags) == KeepFlags);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecQXorStore, VecQXorStoreCode, sizeof(VecQXorStoreCode),
                                            VecQXorStoreExp.Cir3Bytes.data(), static_cast<uint32_t>(VecQXorStoreExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      InQ[0] = 0x0123456789abcdefULL; InQ[1] = 0xaaaaaaaaaaaaaaaaULL;
      std::memcpy(S.DataPage + 0x00u, InQ, 16u);
      Gpr[7] = S.DataBase; Gpr[6] = S.DataBase + 0x50u;
      Xmm[0][0] = ~0ULL; Xmm[0][1] = ~0ULL;
      Xmm[1][0] = 0xff00ff00ff00ff00ULL; Xmm[1][1] = 0x1111111111111111ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecQXorStore; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecQXorStoreCode, sizeof(VecQXorStoreCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(OutQ, S.DataPage + 0x50u, 16u);
      CHECK(OutQ[0] == (0x0123456789abcdefULL ^ 0xff00ff00ff00ff00ULL) && Xmm[0][1] == 0x1111111111111111ULL && (Run.flags & KeepFlags) == KeepFlags);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecDLoadStore, VecDLoadStoreCode, sizeof(VecDLoadStoreCode),
                                            VecDLoadStoreExp.Cir3Bytes.data(), static_cast<uint32_t>(VecDLoadStoreExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      uint32_t DIn = 0xdeadbeefu, DOut = 0u;
      std::memcpy(S.DataPage + 0x10u, &DIn, 4u);
      Gpr[7] = S.DataBase + 0x10u; Gpr[6] = S.DataBase + 0x60u;
      Xmm[0][0] = ~0ULL; Xmm[0][1] = ~0ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecDLoadStore; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecDLoadStoreCode, sizeof(VecDLoadStoreCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(&DOut, S.DataPage + 0x60u, 4u);
      CHECK(DOut == 0xdeadbeefu && Xmm[0][0] == 0x00000000deadbeefULL && Xmm[0][1] == 0ULL && (Run.flags & KeepFlags) == KeepFlags);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecDquScaled, VecDquScaledCode, sizeof(VecDquScaledCode),
                                            VecDquScaledExp.Cir3Bytes.data(), static_cast<uint32_t>(VecDquScaledExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      InQ[0] = 0x1122334455667788ULL; InQ[1] = 0x99aabbccddeeff00ULL;
      std::memcpy(S.DataPage + 0x20u, InQ, 16u);
      Gpr[7] = S.DataBase; Gpr[0] = 4u; // 16 + 4*4 = 0x20
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecDquScaled; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecDquScaledCode, sizeof(VecDquScaledCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x1122334455667788ULL && Xmm[0][1] == 0x99aabbccddeeff00ULL && (Run.flags & KeepFlags) == KeepFlags);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecUpsCopy, VecUpsCopyCode, sizeof(VecUpsCopyCode),
                                            VecUpsCopyExp.Cir3Bytes.data(), static_cast<uint32_t>(VecUpsCopyExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Gpr[7] = S.DataBase + 0x20u; Gpr[6] = S.DataBase + 0x70u;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecUpsCopy; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecUpsCopyCode, sizeof(VecUpsCopyCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(OutQ, S.DataPage + 0x70u, 16u);
      CHECK(OutQ[0] == 0x1122334455667788ULL && OutQ[1] == 0x99aabbccddeeff00ULL && (Run.flags & KeepFlags) == KeepFlags);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecDquRoundTrip, VecDquRoundTripCode, sizeof(VecDquRoundTripCode),
                                            VecDquRoundTripExp.Cir3Bytes.data(), static_cast<uint32_t>(VecDquRoundTripExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Gpr[7] = S.DataBase + 0x80u;
      Xmm[0][0] = 0xcafebabe01234567ULL; Xmm[0][1] = 0xfeedface89abcdefULL;
      Xmm[1][0] = 0ULL; Xmm[1][1] = 0ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecDquRoundTrip; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecDquRoundTripCode, sizeof(VecDquRoundTripCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[1][0] == 0xcafebabe01234567ULL && Xmm[1][1] == 0xfeedface89abcdefULL && (Run.flags & KeepFlags) == KeepFlags);
    }

    // (xxiv-o) H3 W420 real-FEX SSE/SSE4.1 mask/broadcast/nt/elem checks (zero flags clobbered)
    {
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecMovmskps, VecMovmskpsCode, sizeof(VecMovmskpsCode),
                                            VecMovmskpsExp.Cir3Bytes.data(), static_cast<uint32_t>(VecMovmskpsExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x7fffffff80000000ULL; Xmm[0][1] = 0x8000000100000000ULL;
      Gpr[0] = ~0ULL; Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecMovmskps; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecMovmskpsCode, sizeof(VecMovmskpsCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[0] == 0x9ULL && (Run.flags & KeepFlags) == KeepFlags);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecMovmskpd, VecMovmskpdCode, sizeof(VecMovmskpdCode),
                                            VecMovmskpdExp.Cir3Bytes.data(), static_cast<uint32_t>(VecMovmskpdExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Xmm[0][0] = 0x7fffffffffffffffULL; Xmm[0][1] = 0x8000000000000000ULL;
      Gpr[0] = ~0ULL; Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecMovmskpd; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecMovmskpdCode, sizeof(VecMovmskpdCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[0] == 0x2ULL && (Run.flags & KeepFlags) == KeepFlags);

      uint64_t Q[2] = {0x0123456789abcdefULL, 0xfedcba9876543210ULL};
      std::memcpy(S.DataPage + 0x90u, Q, 16u);
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecMovddup, VecMovddupCode, sizeof(VecMovddupCode),
                                            VecMovddupExp.Cir3Bytes.data(), static_cast<uint32_t>(VecMovddupExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Gpr[7] = S.DataBase + 0x90u; Xmm[0][0] = 0ULL; Xmm[0][1] = 0ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecMovddup; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecMovddupCode, sizeof(VecMovddupCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x0123456789abcdefULL && Xmm[0][1] == 0x0123456789abcdefULL && (Run.flags & KeepFlags) == KeepFlags);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecMovntdqa, VecMovntdqaCode, sizeof(VecMovntdqaCode),
                                            VecMovntdqaExp.Cir3Bytes.data(), static_cast<uint32_t>(VecMovntdqaExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Gpr[7] = S.DataBase + 0x90u; Xmm[0][0] = 0ULL; Xmm[0][1] = 0ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecMovntdqa; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecMovntdqaCode, sizeof(VecMovntdqaCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x0123456789abcdefULL && Xmm[0][1] == 0xfedcba9876543210ULL && (Run.flags & KeepFlags) == KeepFlags);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecMovlpsLoad, VecMovlpsLoadCode, sizeof(VecMovlpsLoadCode),
                                            VecMovlpsLoadExp.Cir3Bytes.data(), static_cast<uint32_t>(VecMovlpsLoadExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      Gpr[7] = S.DataBase + 0x90u; Xmm[0][0] = 0x1111111111111111ULL; Xmm[0][1] = 0x2222222222222222ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecMovlpsLoad; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecMovlpsLoadCode, sizeof(VecMovlpsLoadCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x0123456789abcdefULL && Xmm[0][1] == 0x2222222222222222ULL && (Run.flags & KeepFlags) == KeepFlags);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecMovhpsStore, VecMovhpsStoreCode, sizeof(VecMovhpsStoreCode),
                                            VecMovhpsStoreExp.Cir3Bytes.data(), static_cast<uint32_t>(VecMovhpsStoreExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      uint64_t OutH = 0ULL;
      std::memcpy(S.DataPage + 0xa0u, &OutH, 8u);
      Gpr[7] = S.DataBase + 0xa0u; Xmm[0][0] = 0xaaaa111122223333ULL; Xmm[0][1] = 0xdeadbeefcafebabeULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecMovhpsStore; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecMovhpsStoreCode, sizeof(VecMovhpsStoreCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(&OutH, S.DataPage + 0xa0u, 8u);
      CHECK(OutH == 0xdeadbeefcafebabeULL && (Run.flags & KeepFlags) == KeepFlags);

      // H3 W421 end-to-end execution: movntdq, movntps, movnti64, movnti32, lock cmpxchg8b, lock cmpxchg16b
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryMovntdq, MovntdqCode, sizeof(MovntdqCode),
                                            MovntdqExp.Cir3Bytes.data(), static_cast<uint32_t>(MovntdqExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      uint64_t NtOut[2] = {0ULL, 0ULL};
      std::memcpy(S.DataPage + 0xb0u, NtOut, 16u);
      Gpr[7] = S.DataBase + 0xb0u; Xmm[0][0] = 0x1122334455667788ULL; Xmm[0][1] = 0x99aabbccddeeff00ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryMovntdq; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, MovntdqCode, sizeof(MovntdqCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(NtOut, S.DataPage + 0xb0u, 16u);
      CHECK(NtOut[0] == 0x1122334455667788ULL && NtOut[1] == 0x99aabbccddeeff00ULL && (Run.flags & KeepFlags) == KeepFlags);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryMovntps, MovntpsCode, sizeof(MovntpsCode),
                                            MovntpsExp.Cir3Bytes.data(), static_cast<uint32_t>(MovntpsExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      NtOut[0] = 0ULL; NtOut[1] = 0ULL;
      std::memcpy(S.DataPage + 0xc0u, NtOut, 16u);
      Gpr[7] = S.DataBase + 0xc0u; Xmm[0][0] = 0x0123456789abcdefULL; Xmm[0][1] = 0xfedcba9876543210ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryMovntps; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, MovntpsCode, sizeof(MovntpsCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(NtOut, S.DataPage + 0xc0u, 16u);
      CHECK(NtOut[0] == 0x0123456789abcdefULL && NtOut[1] == 0xfedcba9876543210ULL && (Run.flags & KeepFlags) == KeepFlags);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryMovnti64, Movnti64Code, sizeof(Movnti64Code),
                                            Movnti64Exp.Cir3Bytes.data(), static_cast<uint32_t>(Movnti64Exp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      uint64_t Nti64 = 0ULL;
      std::memcpy(S.DataPage + 0xd0u, &Nti64, 8u);
      Gpr[7] = S.DataBase + 0xd0u; Gpr[0] = 0xdeadbeefcafebabeULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryMovnti64; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Movnti64Code, sizeof(Movnti64Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(&Nti64, S.DataPage + 0xd0u, 8u);
      CHECK(Nti64 == 0xdeadbeefcafebabeULL && (Run.flags & KeepFlags) == KeepFlags);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryMovnti32, Movnti32Code, sizeof(Movnti32Code),
                                            Movnti32Exp.Cir3Bytes.data(), static_cast<uint32_t>(Movnti32Exp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      uint64_t Nti32 = 0xaaaaaaaaaaaaaaaaULL;
      std::memcpy(S.DataPage + 0xd8u, &Nti32, 8u);
      Gpr[7] = S.DataBase + 0xd8u; Gpr[0] = 0xffffffff12345678ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryMovnti32; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Movnti32Code, sizeof(Movnti32Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(&Nti32, S.DataPage + 0xd8u, 8u);
      CHECK(Nti32 == 0xaaaaaaaa12345678ULL && (Run.flags & KeepFlags) == KeepFlags);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryLockCmpxchg8b, LockCmpxchg8bCode, sizeof(LockCmpxchg8bCode),
                                            LockCmpxchg8bExp.Cir3Bytes.data(), static_cast<uint32_t>(LockCmpxchg8bExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      uint32_t Pair8[2] = {0x11223344u, 0x55667788u};
      std::memcpy(S.DataPage + 0xe0u, Pair8, 8u);
      Gpr[7] = S.DataBase + 0xe0u;
      Gpr[0] = 0x11223344ULL; Gpr[2] = 0x55667788ULL; // rax:rdx expected
      Gpr[3] = 0x99aabbccULL; Gpr[1] = 0xddeeff00ULL; // rbx:rcx desired
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryLockCmpxchg8b; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, LockCmpxchg8bCode, sizeof(LockCmpxchg8bCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(Pair8, S.DataPage + 0xe0u, 8u);
      CHECK(Pair8[0] == 0x99aabbccu && Pair8[1] == 0xddeeff00u && ((Run.flags >> 6) & 1u) == 1u);

      Gpr[7] = S.DataBase + 0xe0u;
      Gpr[0] = 0x0ULL; Gpr[2] = 0x0ULL; // mismatch
      Gpr[3] = 0x1ULL; Gpr[1] = 0x2ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryLockCmpxchg8b; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, LockCmpxchg8bCode, sizeof(LockCmpxchg8bCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(Pair8, S.DataPage + 0xe0u, 8u);
      CHECK(Pair8[0] == 0x99aabbccu && Pair8[1] == 0xddeeff00u &&
            Gpr[0] == 0x99aabbccULL && Gpr[2] == 0xddeeff00ULL && ((Run.flags >> 6) & 1u) == 0u);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryLockCmpxchg16b, LockCmpxchg16bCode, sizeof(LockCmpxchg16bCode),
                                            LockCmpxchg16bExp.Cir3Bytes.data(), static_cast<uint32_t>(LockCmpxchg16bExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      uint64_t Pair16[2] = {0x1111222233334444ULL, 0x5555666677778888ULL};
      std::memcpy(S.DataPage + 0xf0u, Pair16, 16u);
      Gpr[7] = S.DataBase + 0xf0u;
      Gpr[0] = 0x1111222233334444ULL; Gpr[2] = 0x5555666677778888ULL;
      Gpr[3] = 0xaaaabbbbccccddddULL; Gpr[1] = 0xeeeeffff00001111ULL;
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryLockCmpxchg16b; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, LockCmpxchg16bCode, sizeof(LockCmpxchg16bCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      std::memcpy(Pair16, S.DataPage + 0xf0u, 16u);
      CHECK(Pair16[0] == 0xaaaabbbbccccddddULL && Pair16[1] == 0xeeeeffff00001111ULL && ((Run.flags >> 6) & 1u) == 1u);

      // H3 W422 end-to-end SSSE3 (PMULHRSW, PHADDSW, PHSUBSW — Intel silicon-verified)
      const int16_t Sa[8] = {-32768, 32767, -1, 0x4000, -16384, 12345, 30000, -30000};
      const int16_t Sb[8] = {-32768, 32767, -1, 0x4000,  16384, -2345, 20000,  20000};
      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPmulhrsw, VecPmulhrswCode, sizeof(VecPmulhrswCode),
                                            VecPmulhrswExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPmulhrswExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      std::memcpy(Xmm[0], Sa, 16u); std::memcpy(Xmm[1], Sb, 16u);
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPmulhrsw; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPmulhrswCode, sizeof(VecPmulhrswCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x200000007ffe8000ULL && Xmm[0][1] == 0xb8794787fc8de000ULL && (Run.flags & KeepFlags) == KeepFlags);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPhaddsw, VecPhaddswCode, sizeof(VecPhaddswCode),
                                            VecPhaddswExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPhaddswExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      std::memcpy(Xmm[0], Sa, 16u); std::memcpy(Xmm[1], Sb, 16u);
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPhaddsw; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPhaddswCode, sizeof(VecPhaddswCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x0000f0393fffffffULL && Xmm[0][1] == 0x7fff36d73fffffffULL && (Run.flags & KeepFlags) == KeepFlags);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryVecPhsubsw, VecPhsubswCode, sizeof(VecPhsubswCode),
                                            VecPhsubswExp.Cir3Bytes.data(), static_cast<uint32_t>(VecPhsubswExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      std::memcpy(Xmm[0], Sa, 16u); std::memcpy(Xmm[1], Sb, 16u);
      Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
      Run.pc = EntryVecPhsubsw; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, VecPhsubswCode, sizeof(VecPhsubswCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Xmm[0][0] == 0x7fff8fc7bfff8000ULL && Xmm[0][1] == 0x00004929bfff8000ULL && (Run.flags & KeepFlags) == KeepFlags);

      // H3 W423 end-to-end SSSE3/SSE4.1/SSE2 (Intel silicon-verified)
      const uint64_t Wa[2] = {0x8001ff7f80000001ULL, 0x123456789abcdef0ULL};
      const uint64_t Wb[2] = {0x0102030480007fffULL, 0xfedcba9876543210ULL};
      auto RunW423 = [&](uint64_t Entry, const uint8_t* Code, size_t CodeSz,
                         const Wafex::ColdIR::ColdIR2BExportResult& Exp, uint64_t ExpLo, uint64_t ExpHi) {
        CHECK(WafexCirSidecarRegisterRecordEx(&Sc, Entry, Code, static_cast<uint32_t>(CodeSz),
                                              Exp.Cir3Bytes.data(), static_cast<uint32_t>(Exp.Cir3Bytes.size()),
                                              WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
        std::memcpy(Xmm[0], Wa, 16u); std::memcpy(Xmm[1], Wb, 16u);
        Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
        Run.pc = Entry; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
        CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Code, static_cast<uint32_t>(CodeSz), &Stop) == WAFEX_CIR_STEP_EXECUTED);
        CHECK(Xmm[0][0] == ExpLo && Xmm[0][1] == ExpHi && (Run.flags & KeepFlags) == KeepFlags);
      };
      RunW423(EntryVecPabsb, VecPabsbCode, sizeof(VecPabsbCode), VecPabsbExp, 0x0102030480007f01ULL, 0x0224466876543210ULL);
      RunW423(EntryVecPabswW423, VecPabswW423Code, sizeof(VecPabswW423Code), VecPabswW423Exp, 0x0102030480007fffULL, 0x0124456876543210ULL);
      RunW423(EntryVecPabsdW423, VecPabsdW423Code, sizeof(VecPabsdW423Code), VecPabsdW423Exp, 0x010203047fff8001ULL, 0x0123456876543210ULL);
      RunW423(EntryVecPmulldW423, VecPmulldW423Code, sizeof(VecPmulldW423Code), VecPmulldW423Exp, 0x84047afc00007fffULL, 0x350687405618cf00ULL);
      RunW423(EntryVecPmullwW423, VecPmullwW423Code, sizeof(VecPmullwW423Code), VecPmullwW423Exp, 0x01027afc00007fffULL, 0x3cb087406db0cf00ULL);
      RunW423(EntryVecPunpcklbw, VecPunpcklbwCode, sizeof(VecPunpcklbwCode), VecPunpcklbwExp, 0x808000007f00ff01ULL, 0x0180020103ff047fULL);
      // H3 W424 end-to-end SSE4.1 min/max (Intel silicon-verified)
      const uint64_t Ma[2] = {0x800000007fffffffULL, 0xffffffff00000001ULL};
      const uint64_t Mb[2] = {0x0000000180000001ULL, 0x00000000fffffffeULL};
      auto RunW424 = [&](uint64_t Entry, const uint8_t* Code, size_t CodeSz,
                         const Wafex::ColdIR::ColdIR2BExportResult& Exp, uint64_t ExpLo, uint64_t ExpHi) {
        CHECK(WafexCirSidecarRegisterRecordEx(&Sc, Entry, Code, static_cast<uint32_t>(CodeSz),
                                              Exp.Cir3Bytes.data(), static_cast<uint32_t>(Exp.Cir3Bytes.size()),
                                              WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
        std::memcpy(Xmm[0], Ma, 16u); std::memcpy(Xmm[1], Mb, 16u);
        Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
        Run.pc = Entry; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
        CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Code, static_cast<uint32_t>(CodeSz), &Stop) == WAFEX_CIR_STEP_EXECUTED);
        CHECK(Xmm[0][0] == ExpLo && Xmm[0][1] == ExpHi && (Run.flags & KeepFlags) == KeepFlags);
      };
      RunW424(EntryVecPminsd, VecPminsdCode, sizeof(VecPminsdCode), VecPminsdExp, 0x8000000080000001ULL, 0xfffffffffffffffeULL);
      RunW424(EntryVecPmaxsd, VecPmaxsdCode, sizeof(VecPmaxsdCode), VecPmaxsdExp, 0x000000017fffffffULL, 0x0000000000000001ULL);
      RunW424(EntryVecPminud, VecPminudCode, sizeof(VecPminudCode), VecPminudExp, 0x000000017fffffffULL, 0x0000000000000001ULL);
      RunW424(EntryVecPmaxud, VecPmaxudCode, sizeof(VecPmaxudCode), VecPmaxudExp, 0x8000000080000001ULL, 0xfffffffffffffffeULL);
      RunW424(EntryVecPminuw, VecPminuwCode, sizeof(VecPminuwCode), VecPminuwExp, 0x000000007fff0001ULL, 0x0000000000000001ULL);
      RunW424(EntryVecPmaxuw, VecPmaxuwCode, sizeof(VecPmaxuwCode), VecPmaxuwExp, 0x800000018000ffffULL, 0xfffffffffffffffeULL);
      // H3 W425 end-to-end SSE2/SSE4.1 byte/word min/max (Intel silicon-verified)
      const uint64_t Ya[2] = {0x8001ff7f80000001ULL, 0x123456789abcdef0ULL};
      const uint64_t Yb[2] = {0x0102030480007fffULL, 0xfedcba9876543210ULL};
      auto RunW425 = [&](uint64_t Entry, const uint8_t* Code, size_t CodeSz,
                         const Wafex::ColdIR::ColdIR2BExportResult& Exp, uint64_t ExpLo, uint64_t ExpHi) {
        CHECK(WafexCirSidecarRegisterRecordEx(&Sc, Entry, Code, static_cast<uint32_t>(CodeSz),
                                              Exp.Cir3Bytes.data(), static_cast<uint32_t>(Exp.Cir3Bytes.size()),
                                              WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
        std::memcpy(Xmm[0], Ya, 16u); std::memcpy(Xmm[1], Yb, 16u);
        Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
        Run.pc = Entry; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
        CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Code, static_cast<uint32_t>(CodeSz), &Stop) == WAFEX_CIR_STEP_EXECUTED);
        CHECK(Xmm[0][0] == ExpLo && Xmm[0][1] == ExpHi && (Run.flags & KeepFlags) == KeepFlags);
      };
      RunW425(EntryVecPminsb, VecPminsbCode, sizeof(VecPminsbCode), VecPminsbExp, 0x8001ff04800000ffULL, 0xfedcba989abcdef0ULL);
      RunW425(EntryVecPmaxsb, VecPmaxsbCode, sizeof(VecPmaxsbCode), VecPmaxsbExp, 0x0102037f80007f01ULL, 0x1234567876543210ULL);
      RunW425(EntryVecPminsw, VecPminswCode, sizeof(VecPminswCode), VecPminswExp, 0x8001ff7f80000001ULL, 0xfedcba989abcdef0ULL);
      RunW425(EntryVecPmaxsw, VecPmaxswCode, sizeof(VecPmaxswCode), VecPmaxswExp, 0x0102030480007fffULL, 0x1234567876543210ULL);
      RunW425(EntryVecPminub, VecPminubCode, sizeof(VecPminubCode), VecPminubExp, 0x0101030480000001ULL, 0x1234567876543210ULL);
      RunW425(EntryVecPmaxub, VecPmaxubCode, sizeof(VecPmaxubCode), VecPmaxubExp, 0x8002ff7f80007fffULL, 0xfedcba989abcdef0ULL);
    }

    // H3 W427: WasmCheckAlignment (movaps/movdqa) + wide UDiv (div rcx/ecx).
    {
      const uint64_t VecLo = 0x1122334455667788ULL;
      const uint64_t VecHi = 0x99aabbccddeeff00ULL;
      const uint64_t SentLo = 0xdeadbeef01020304ULL;
      const uint64_t SentHi = 0xcafebabe05060708ULL;
      std::memcpy(S.DataPage + 0x1b0u, &VecLo, 8u);
      std::memcpy(S.DataPage + 0x1b8u, &VecHi, 8u);
      // H3 W432: Inspect actual exported CIR3 wire records for CheckAlign (op 77u).
      auto Cir3HasOp = [](const std::vector<uint8_t>& Bytes, uint8_t WantOp) -> bool {
        if (Bytes.size() < WAFEX_CIR3_HEADER_BYTES || std::memcmp(Bytes.data(), "CIR3", 4u) != 0) {
          return false;
        }
        uint32_t TotalLen = 0u, RecCount = 0u;
        std::memcpy(&TotalLen, Bytes.data() + 4u, 4u);
        std::memcpy(&RecCount, Bytes.data() + 36u, 4u);
        if (TotalLen != Bytes.size() ||
            static_cast<size_t>(WAFEX_CIR3_HEADER_BYTES) + static_cast<size_t>(RecCount) * WAFEX_CIR3_RECORD_BYTES != Bytes.size()) {
          return false;
        }
        for (uint32_t i = 0u; i < RecCount; ++i) {
          if (Bytes[static_cast<size_t>(WAFEX_CIR3_HEADER_BYTES) + static_cast<size_t>(i) * WAFEX_CIR3_RECORD_BYTES] == WantOp) {
            return true;
          }
        }
        return false;
      };

      auto CheckAlignedVecLoad = [&](uint64_t Entry, const uint8_t* Code, size_t CodeSz,
                                     const Wafex::ColdIR::ColdIR2BExportResult& Exp, uint64_t BadOff) {
        CHECK(WafexCirSidecarRegisterRecordEx(&Sc, Entry, Code, static_cast<uint32_t>(CodeSz),
                                              Exp.Cir3Bytes.data(), static_cast<uint32_t>(Exp.Cir3Bytes.size()),
                                              WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
#if defined(ARCHITECTURE_wasm64)
        CHECK(Cir3HasOp(Exp.Cir3Bytes, static_cast<uint8_t>(WAFEX_CIR3_OP_CHECK_ALIGN)));
#else
        // FEX External/FEX Vector.cpp:33 emits _WasmCheckAlignment only under #if defined(ARCHITECTURE_wasm64).
        // On x86-64 host builds the frontend does NOT emit OP_WASMCHECKALIGNMENT for MOVAPS/MOVDQA;
        // real OP_WASMCHECKALIGNMENT export + execution is tested explicitly below via synthetic FEX IR.
        CHECK(!Cir3HasOp(Exp.Cir3Bytes, static_cast<uint8_t>(WAFEX_CIR3_OP_CHECK_ALIGN)));
#endif
        Gpr[7] = S.DataBase + 0x1b0u;
        Gpr[4] = Rsp0;
        std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
        Xmm[0][0] = 0ULL; Xmm[0][1] = 0ULL;
        Run.pc = Entry; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
        CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Code, static_cast<uint32_t>(CodeSz), &Stop) == WAFEX_CIR_STEP_EXECUTED);
        CHECK(Xmm[0][0] == VecLo && Xmm[0][1] == VecHi && Run.pc == RetTarget && (Run.flags & KeepFlags) == KeepFlags);

#if defined(ARCHITECTURE_wasm64)
        Gpr[7] = S.DataBase + BadOff;
        Gpr[4] = Rsp0;
        Xmm[0][0] = SentLo; Xmm[0][1] = SentHi;
        Run.pc = Entry; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
        CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Code, static_cast<uint32_t>(CodeSz), &Stop) == WAFEX_CIR_STEP_FALLBACK_JIT);
        CHECK(Xmm[0][0] == SentLo && Xmm[0][1] == SentHi && Run.pc == Entry && Gpr[4] == Rsp0 && (Run.flags & KeepFlags) == KeepFlags);
#else
        (void)BadOff;
#endif
      };
      CheckAlignedVecLoad(EntryMovapsLoad, MovapsLoadCode, sizeof(MovapsLoadCode), MovapsLoadExp, 0x1b8u);
      CheckAlignedVecLoad(EntryMovdqaLoad, MovdqaLoadCode, sizeof(MovdqaLoadCode), MovdqaLoadExp, 0x1b4u);

      // H3 W432: Direct real-IR OP_WASMCHECKALIGNMENT (16B & 64B) export + execution on ALL hosts.
      {
        auto ExportCheckAlignIR = [&](uint64_t Entry, uint32_t CodeLen, uint8_t Alignment) {
          AlignSyntheticIR B;
          B.Data.reserve(4096u);
          B.List.reserve(4096u);
          B.List.resize(sizeof(FEXCore::IR::OrderedNode), 0u); // node 0 sentinel
          FEXCore::IR::IROp_IRHeader* Hdr = nullptr;
          auto HdrW = B.AppendOp(FEXCore::IR::IROps::OP_IRHEADER, FEXCore::IR::OpSize::iInvalid, &Hdr);
          FEXCore::IR::IROp_CodeBlock* CB = nullptr;
          auto CBW = B.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, &CB);
          CB->EntryPoint = true;
          CB->GuestBlockBoundary = true;
          CB->GuestEntryOffset = 0u;
          FEXCore::IR::IROp_BeginBlock* Begin = nullptr;
          auto BeginW = B.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, &Begin);
          CB->Begin = BeginW;
          const auto RdiRef = FEXCore::IR::OrderedNodeWrapper::FromImmediate(
              FEXCore::IR::PhysicalRegister(FEXCore::IR::RegClass::GPRFixed, FEXCore::X86State::REG_RDI).Raw);
          FEXCore::IR::IROp_WasmCheckAlignment* Al = nullptr;
          auto AlW = B.AppendOp(FEXCore::IR::IROps::OP_WASMCHECKALIGNMENT, FEXCore::IR::OpSize::iInvalid, &Al);
          Al->Addr = RdiRef;
          Al->Alignment = Alignment;
          FEXCore::IR::IROp_LoadMem* Ld = nullptr;
          auto LdW = B.AppendOp(FEXCore::IR::IROps::OP_LOADMEM, FEXCore::IR::OpSize::i128Bit, &Ld);
          Ld->Class = FEXCore::IR::RegClass::FPR;
          Ld->Addr = RdiRef;
          B.SetReg(LdW, FEXCore::IR::RegClass::FPRFixed, 0u);
          FEXCore::IR::IROp_InlineConstant* NextC = nullptr;
          auto NextCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &NextC);
          NextC->Constant = Entry + CodeLen;
          FEXCore::IR::IROp_ExitFunction* Ex = nullptr;
          auto ExW = B.AppendOp(FEXCore::IR::IROps::OP_EXITFUNCTION, FEXCore::IR::OpSize::i64Bit, &Ex);
          Ex->NewRIP = NextCW;
          Ex->Hint = FEXCore::IR::BranchHint::None;
          FEXCore::IR::IROp_EndBlock* End = nullptr;
          auto EndW = B.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, &End);
          End->BlockHeader = CBW;
          B.LinkNext(BeginW, AlW);
          B.LinkNext(AlW, LdW);
          B.LinkNext(LdW, NextCW);
          B.LinkNext(NextCW, ExW);
          B.LinkNext(ExW, EndW);
          CB->Last = EndW;
          auto* HdrLive = reinterpret_cast<FEXCore::IR::IROp_IRHeader*>(
              B.Data.data() + reinterpret_cast<FEXCore::IR::OrderedNode*>(B.List.data() + HdrW.NodeOffset)->Header.Value.NodeOffset);
          HdrLive->BlockCount = 1u;
          HdrLive->PostRA = true;
          HdrLive->Blocks = CBW;
          FEXCore::IR::IRListView View(B.Data.data(), B.List.data(), B.Data.size(), B.List.size());
          Wafex::ColdIR::ColdIR2BExportInput In;
          In.EntryRIP = Entry;
          In.GuestCodeBytes = CodeLen;
          In.ExpectedGuestInsns = 1u;
          In.CodePageWritable = false;
          In.HasTrapFlag = false;
          return Wafex::ColdIR::ExportPostRAToCIR2B(View, In);
        };

        auto AlignSc = std::make_unique<WafexCirSidecar>();
        WafexCirSidecarInit(AlignSc.get(), &Auth, /*enabled=*/1u, /*promote_threshold=*/16u);
        std::memcpy(S.DataPage + 0x1c0u, &VecLo, 8u);
        std::memcpy(S.DataPage + 0x1c8u, &VecHi, 8u);

        auto VerifyDirectCheckAlign = [&](uint64_t Entry, const uint8_t* Code, size_t CodeSz,
                                          uint8_t AlignVal, const uint64_t* BadOffs, size_t NumBad) {
          const auto AExp = ExportCheckAlignIR(Entry, static_cast<uint32_t>(CodeSz), AlignVal);
          CHECK(AExp.Success);
          CHECK(Cir3HasOp(AExp.Cir3Bytes, static_cast<uint8_t>(WAFEX_CIR3_OP_CHECK_ALIGN)));
          CHECK(WafexCirSidecarRegisterRecordEx(AlignSc.get(), Entry, Code, static_cast<uint32_t>(CodeSz),
                                                AExp.Cir3Bytes.data(), static_cast<uint32_t>(AExp.Cir3Bytes.size()),
                                                WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
          // Aligned (0x1c0 is 64B-aligned and 16B-aligned since DataBase is page-aligned).
          Gpr[7] = S.DataBase + 0x1c0u; Gpr[4] = Rsp0;
          Xmm[0][0] = 0ULL; Xmm[0][1] = 0ULL;
          Run.pc = Entry; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
          CHECK(WafexCirSidecarTryExec(AlignSc.get(), Frame, sizeof(Frame), &Run, Code, static_cast<uint32_t>(CodeSz), &Stop) == WAFEX_CIR_STEP_EXECUTED);
          CHECK(Xmm[0][0] == VecLo && Xmm[0][1] == VecHi && Run.pc == Entry + CodeSz &&
                Gpr[4] == Rsp0 && (Run.flags & KeepFlags) == KeepFlags);
          // Misaligned (+16 / +8 / +4 / +1) MUST fall back with ZERO mutation.
          for (size_t i = 0u; i < NumBad; ++i) {
            const uint64_t BadAddr = S.DataBase + BadOffs[i];
            Gpr[7] = BadAddr; Gpr[4] = Rsp0;
            Xmm[0][0] = SentLo; Xmm[0][1] = SentHi;
            Run.pc = Entry; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
            CHECK(WafexCirSidecarTryExec(AlignSc.get(), Frame, sizeof(Frame), &Run, Code, static_cast<uint32_t>(CodeSz), &Stop) == WAFEX_CIR_STEP_FALLBACK_JIT);
            CHECK(Gpr[7] == BadAddr && Xmm[0][0] == SentLo && Xmm[0][1] == SentHi &&
                  Run.pc == Entry && Gpr[4] == Rsp0 && (Run.flags & KeepFlags) == KeepFlags);
          }
        };
        const uint64_t Bad16[] = {0x1c8u, 0x1c4u, 0x1c1u};
        const uint64_t Bad64[] = {0x1d0u, 0x1c8u, 0x1c4u, 0x1c1u};
        VerifyDirectCheckAlign(EntryMovapsLoad, MovapsLoadCode, sizeof(MovapsLoadCode), 16u, Bad16, 3u);
        VerifyDirectCheckAlign(EntryMovdqaLoad, MovdqaLoadCode, sizeof(MovdqaLoadCode), 64u, Bad64, 4u);
        const auto BadAlignExp = ExportCheckAlignIR(EntryMovapsLoad, static_cast<uint32_t>(sizeof(MovapsLoadCode)), 3u);
        CHECK(!BadAlignExp.Success && BadAlignExp.RejectReason == "invalid_align_check");
      }

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryUdiv64Wide, Udiv64WideCode, sizeof(Udiv64WideCode),
                                            Udiv64WideExp.Cir3Bytes.data(), static_cast<uint32_t>(Udiv64WideExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      auto RunUdiv64 = [&](uint64_t Hi, uint64_t Lo, uint64_t D, uint32_t ExpStep, uint64_t ExpQ, uint64_t ExpR) {
        Gpr[2] = Hi; Gpr[0] = Lo; Gpr[1] = D; Gpr[4] = Rsp0;
        std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
        Run.pc = EntryUdiv64Wide; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
        CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Udiv64WideCode, sizeof(Udiv64WideCode), &Stop) == ExpStep);
        if (ExpStep == WAFEX_CIR_STEP_EXECUTED) {
          CHECK(Gpr[0] == ExpQ && Gpr[2] == ExpR && Run.pc == RetTarget && (Run.flags & KeepFlags) == KeepFlags);
        } else {
          CHECK(Gpr[0] == Lo && Gpr[2] == Hi && Gpr[1] == D && Run.pc == EntryUdiv64Wide && Gpr[4] == Rsp0 && (Run.flags & KeepFlags) == KeepFlags);
        }
      };
      RunUdiv64(0ULL, 100ULL, 7ULL, WAFEX_CIR_STEP_EXECUTED, 14ULL, 2ULL);
      RunUdiv64(1ULL, 0ULL, 3ULL, WAFEX_CIR_STEP_EXECUTED, 0x5555555555555555ULL, 1ULL);
      RunUdiv64(1ULL, 5ULL, 0ULL, WAFEX_CIR_STEP_FALLBACK_JIT, 0ULL, 0ULL);
      RunUdiv64(3ULL, 5ULL, 3ULL, WAFEX_CIR_STEP_FALLBACK_JIT, 0ULL, 0ULL);

      CHECK(WafexCirSidecarRegisterRecordEx(&Sc, EntryUdiv32Wide, Udiv32WideCode, sizeof(Udiv32WideCode),
                                            Udiv32WideExp.Cir3Bytes.data(), static_cast<uint32_t>(Udiv32WideExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      auto RunUdiv32 = [&](uint64_t Hi, uint64_t Lo, uint64_t D, uint32_t ExpStep, uint64_t ExpQ, uint64_t ExpR) {
        Gpr[2] = Hi; Gpr[0] = Lo; Gpr[1] = D; Gpr[4] = Rsp0;
        std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
        Run.pc = EntryUdiv32Wide; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
        CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Udiv32WideCode, sizeof(Udiv32WideCode), &Stop) == ExpStep);
        if (ExpStep == WAFEX_CIR_STEP_EXECUTED) {
          CHECK(Gpr[0] == ExpQ && Gpr[2] == ExpR && Run.pc == RetTarget && (Run.flags & KeepFlags) == KeepFlags);
        } else {
          CHECK(Gpr[0] == Lo && Gpr[2] == Hi && Gpr[1] == D && Run.pc == EntryUdiv32Wide && Gpr[4] == Rsp0 && (Run.flags & KeepFlags) == KeepFlags);
        }
      };
      RunUdiv32(0ULL, 0x100000064ULL, 0x100000007ULL, WAFEX_CIR_STEP_EXECUTED, 14ULL, 2ULL);
      RunUdiv32(1ULL, 0ULL, 3ULL, WAFEX_CIR_STEP_EXECUTED, 0x55555555ULL, 1ULL);
      RunUdiv32(1ULL, 5ULL, 0ULL, WAFEX_CIR_STEP_FALLBACK_JIT, 0ULL, 0ULL);
      RunUdiv32(3ULL, 5ULL, 3ULL, WAFEX_CIR_STEP_FALLBACK_JIT, 0ULL, 0ULL);
    }

    // H3 W428: Live-upper signed IDIV (idiv rcx/ecx) w/ exact pre-mutation #DE fallback.
    {
      auto IdivSc = std::make_unique<WafexCirSidecar>();
      WafexCirSidecarInit(IdivSc.get(), &Auth, /*enabled=*/1u, /*promote_threshold=*/16u);
      CHECK(WafexCirSidecarRegisterRecordEx(IdivSc.get(), EntryIdiv64Wide, Idiv64WideCode, sizeof(Idiv64WideCode),
                                            Idiv64WideExp.Cir3Bytes.data(), static_cast<uint32_t>(Idiv64WideExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      auto RunIdiv64 = [&](uint64_t Hi, uint64_t Lo, uint64_t D, uint32_t ExpStep, uint64_t ExpQ, uint64_t ExpR) {
        Gpr[2] = Hi; Gpr[0] = Lo; Gpr[1] = D; Gpr[4] = Rsp0;
        std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
        Run.pc = EntryIdiv64Wide; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
        CHECK(WafexCirSidecarTryExec(IdivSc.get(), Frame, sizeof(Frame), &Run, Idiv64WideCode, sizeof(Idiv64WideCode), &Stop) == ExpStep);
        if (ExpStep == WAFEX_CIR_STEP_EXECUTED) {
          CHECK(Gpr[0] == ExpQ && Gpr[2] == ExpR && Run.pc == RetTarget && (Run.flags & KeepFlags) == KeepFlags);
        } else {
          CHECK(Gpr[0] == Lo && Gpr[2] == Hi && Gpr[1] == D && Run.pc == EntryIdiv64Wide && Gpr[4] == Rsp0 && (Run.flags & KeepFlags) == KeepFlags);
        }
      };
      RunIdiv64(0ULL, 7ULL, 2ULL, WAFEX_CIR_STEP_EXECUTED, 3ULL, 1ULL);                                     // +/+
      RunIdiv64(~0ULL, ~6ULL, 2ULL, WAFEX_CIR_STEP_EXECUTED, ~2ULL, ~0ULL);                                // -7 / 2 -> (-3, -1)
      RunIdiv64(0ULL, 7ULL, ~1ULL, WAFEX_CIR_STEP_EXECUTED, ~2ULL, 1ULL);                                  // 7 / -2 -> (-3, +1)
      RunIdiv64(~0ULL, ~6ULL, ~1ULL, WAFEX_CIR_STEP_EXECUTED, 3ULL, ~0ULL);                                // -7 / -2 -> (+3, -1)
      RunIdiv64(~0ULL, 7ULL, 3ULL, WAFEX_CIR_STEP_EXECUTED, 0xaaaaaaaaaaaaaaadULL, 0ULL);                  // (-2^64 + 7) / 3
      RunIdiv64(0ULL, 0xfffffffffffffffbULL, ~2ULL, WAFEX_CIR_STEP_EXECUTED, 0xaaaaaaaaaaaaaaadULL, 2ULL); // (2^64 - 5) / -3
      RunIdiv64(~0ULL, 0x8000000000000000ULL, 1ULL, WAFEX_CIR_STEP_EXECUTED, 0x8000000000000000ULL, 0ULL); // INT64_MIN / 1
      RunIdiv64(0ULL, 5ULL, 0ULL, WAFEX_CIR_STEP_FALLBACK_JIT, 0ULL, 0ULL);                                // div0
      RunIdiv64(~0ULL, 0x8000000000000000ULL, ~0ULL, WAFEX_CIR_STEP_FALLBACK_JIT, 0ULL, 0ULL);             // INT64_MIN / -1
      RunIdiv64(1ULL, 0ULL, 2ULL, WAFEX_CIR_STEP_FALLBACK_JIT, 0ULL, 0ULL);                                // +q overflow
      RunIdiv64(0xfffffffffffffffeULL, 0xfffffffffffffffeULL, 2ULL, WAFEX_CIR_STEP_FALLBACK_JIT, 0ULL, 0ULL); // -q overflow

      CHECK(WafexCirSidecarRegisterRecordEx(IdivSc.get(), EntryIdiv32Wide, Idiv32WideCode, sizeof(Idiv32WideCode),
                                            Idiv32WideExp.Cir3Bytes.data(), static_cast<uint32_t>(Idiv32WideExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      auto RunIdiv32 = [&](uint64_t Hi, uint64_t Lo, uint64_t D, uint32_t ExpStep, uint64_t ExpQ, uint64_t ExpR) {
        Gpr[2] = Hi; Gpr[0] = Lo; Gpr[1] = D; Gpr[4] = Rsp0;
        std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
        Run.pc = EntryIdiv32Wide; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
        CHECK(WafexCirSidecarTryExec(IdivSc.get(), Frame, sizeof(Frame), &Run, Idiv32WideCode, sizeof(Idiv32WideCode), &Stop) == ExpStep);
        if (ExpStep == WAFEX_CIR_STEP_EXECUTED) {
          CHECK(Gpr[0] == ExpQ && Gpr[2] == ExpR && Run.pc == RetTarget && (Run.flags & KeepFlags) == KeepFlags);
        } else {
          CHECK(Gpr[0] == Lo && Gpr[2] == Hi && Gpr[1] == D && Run.pc == EntryIdiv32Wide && Gpr[4] == Rsp0 && (Run.flags & KeepFlags) == KeepFlags);
        }
      };
      RunIdiv32(0xffffffffULL, 0x80000000ULL, 1ULL, WAFEX_CIR_STEP_EXECUTED, 0x80000000ULL, 0ULL);         // INT32_MIN / 1
      RunIdiv32(0xffffffffULL, 7ULL, 3ULL, WAFEX_CIR_STEP_EXECUTED, 0xaaaaaaadULL, 0ULL);                  // (-2^32 + 7) / 3
      RunIdiv32(0ULL, 5ULL, 0ULL, WAFEX_CIR_STEP_FALLBACK_JIT, 0ULL, 0ULL);                                // div0
      RunIdiv32(0xffffffffULL, 0x80000000ULL, 0xffffffffULL, WAFEX_CIR_STEP_FALLBACK_JIT, 0ULL, 0ULL);     // INT32_MIN / -1
      RunIdiv32(1ULL, 0ULL, 2ULL, WAFEX_CIR_STEP_FALLBACK_JIT, 0ULL, 0ULL);                                // +q overflow
      RunIdiv32(0xfffffffeULL, 0xfffffffeULL, 2ULL, WAFEX_CIR_STEP_FALLBACK_JIT, 0ULL, 0ULL);              // -q overflow

      // H3 W430: cqo; mov rax, rbx; idiv rcx; ret now exports via HAS_UPPER=0x80 (uses pre-mov old RAX sign!).
      CHECK(WafexCirSidecarRegisterRecordEx(IdivSc.get(), EntryCqoClobber, CqoClobberCode, sizeof(CqoClobberCode),
                                            CqoClobberExp.Cir3Bytes.data(), static_cast<uint32_t>(CqoClobberExp.Cir3Bytes.size()),
                                            WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
      auto RunCqoClobber = [&](uint64_t OldRax, uint64_t Rbx, uint64_t Rcx, uint32_t ExpStep, uint64_t ExpQ, uint64_t ExpR) {
        Gpr[0] = OldRax; Gpr[3] = Rbx; Gpr[1] = Rcx; Gpr[2] = 0x555ULL; Gpr[4] = Rsp0;
        std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
        Run.pc = EntryCqoClobber; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
        CHECK(WafexCirSidecarTryExec(IdivSc.get(), Frame, sizeof(Frame), &Run, CqoClobberCode, sizeof(CqoClobberCode), &Stop) == ExpStep);
        if (ExpStep == WAFEX_CIR_STEP_EXECUTED) {
          CHECK(Gpr[0] == ExpQ && Gpr[2] == ExpR && Run.pc == RetTarget && (Run.flags & KeepFlags) == KeepFlags);
        } else {
          CHECK(Gpr[0] == OldRax && Gpr[3] == Rbx && Gpr[1] == Rcx && Gpr[2] == 0x555ULL &&
                Run.pc == EntryCqoClobber && Gpr[4] == Rsp0 && (Run.flags & KeepFlags) == KeepFlags);
        }
      };
      RunCqoClobber(0ULL, 10ULL, 3ULL, WAFEX_CIR_STEP_EXECUTED, 3ULL, 1ULL);
      RunCqoClobber(~0ULL, 10ULL, 3ULL, WAFEX_CIR_STEP_EXECUTED, 0xaaaaaaaaaaaaaaaeULL, 0ULL);
      RunCqoClobber(~0ULL, 0x8000000000000000ULL, ~0ULL, WAFEX_CIR_STEP_FALLBACK_JIT, 0ULL, 0ULL);
    }

    // (xxv) Real-FEX multi-block CIR4 immediate cmp (cmp rax, 0x10; je .Lhit; add rbx, 1; ret; .Lhit: add rbx, 7; ret)
    CHECK(Cir4ImmCmpExp.Cir3Bytes.size() >= 4u && std::memcmp(Cir4ImmCmpExp.Cir3Bytes.data(), "CIR4", 4u) == 0);
    CHECK(!Cir4ImmCmpExp.IsCyclic);
    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryCir4ImmCmp, Cir4ImmCmpCode, sizeof(Cir4ImmCmpCode),
                                        Cir4ImmCmpExp.Cir3Bytes.data(), static_cast<uint32_t>(Cir4ImmCmpExp.Cir3Bytes.size()),
                                        Cir4ImmCmpExp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0x0fULL; Gpr[3] = 10ULL; Gpr[4] = Rsp0; // untaken -> rbx=11 (PF=0, AF=0)
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4ImmCmp; Run.budget = 16u; Run.flags = KeepFlags;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4ImmCmpCode, sizeof(Cir4ImmCmpCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x0fULL && Gpr[3] == 11ULL &&
          ((Run.flags >> 11) & 1u) == 0u && ((Run.flags >> 7) & 1u) == 0u &&
          ((Run.flags >> 6) & 1u) == 0u && ((Run.flags >> 4) & 1u) == 0u &&
          ((Run.flags >> 2) & 1u) == 0u && (Run.flags & 1u) == 0u && Run.pc == RetTarget && Gpr[4] == StackTop);

    Gpr[0] = 0x10ULL; Gpr[3] = 10ULL; Gpr[4] = Rsp0; // taken -> rbx=17 (PF=1, AF=1)
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4ImmCmp; Run.budget = 16u; Run.flags = KeepFlags;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4ImmCmpCode, sizeof(Cir4ImmCmpCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x10ULL && Gpr[3] == 17ULL &&
          ((Run.flags >> 11) & 1u) == 0u && ((Run.flags >> 7) & 1u) == 0u &&
          ((Run.flags >> 6) & 1u) == 0u && ((Run.flags >> 4) & 1u) == 1u &&
          ((Run.flags >> 2) & 1u) == 1u && (Run.flags & 1u) == 0u && Run.pc == RetTarget && Gpr[4] == StackTop);

    // (xxvi) Real-FEX multi-block CIR4 memory diamond (store branch, load+add branch, and unmapped store rollback)
    CHECK(Cir4MemDiamondExp.Cir3Bytes.size() >= 4u && std::memcmp(Cir4MemDiamondExp.Cir3Bytes.data(), "CIR4", 4u) == 0);
    CHECK(!Cir4MemDiamondExp.IsCyclic);
    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryCir4MemDiamond, Cir4MemDiamondCode, sizeof(Cir4MemDiamondCode),
                                        Cir4MemDiamondExp.Cir3Bytes.data(), static_cast<uint32_t>(Cir4MemDiamondExp.Cir3Bytes.size()),
                                        Cir4MemDiamondExp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    const uint64_t MdWritesBefore = S.StoreWrites;
    Gpr[7] = 1ULL; Gpr[6] = 2ULL; Gpr[0] = 0x1122334455667788ULL; Gpr[2] = S.DataBase + 0x200u; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4MemDiamond; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4MemDiamondCode, sizeof(Cir4MemDiamondCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    uint64_t GotMd = 0ULL;
    std::memcpy(&GotMd, S.DataPage + 0x200u, sizeof(GotMd));
    CHECK(GotMd == 0x1122334455667788ULL && S.StoreWrites == MdWritesBefore + 1u &&
          ((Run.flags >> 11) & 1u) == 0u && ((Run.flags >> 7) & 1u) == 1u &&
          ((Run.flags >> 6) & 1u) == 0u && ((Run.flags >> 4) & 1u) == 1u &&
          ((Run.flags >> 2) & 1u) == 1u && (Run.flags & 1u) == 1u && Run.pc == RetTarget && Gpr[4] == StackTop);

    Gpr[7] = 2ULL; Gpr[6] = 2ULL; Gpr[0] = 0ULL; Gpr[2] = S.DataBase + 0x200u; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4MemDiamond; Run.budget = 16u; Run.flags = 0ULL;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4MemDiamondCode, sizeof(Cir4MemDiamondCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x112233445566778dULL && S.StoreWrites == MdWritesBefore + 1u &&
          ((Run.flags >> 11) & 1u) == 0u && ((Run.flags >> 7) & 1u) == 0u &&
          ((Run.flags >> 6) & 1u) == 0u && ((Run.flags >> 4) & 1u) == 0u &&
          ((Run.flags >> 2) & 1u) == 1u && (Run.flags & 1u) == 0u && Run.pc == RetTarget && Gpr[4] == StackTop);

    Gpr[7] = 1ULL; Gpr[6] = 2ULL; Gpr[0] = 0xdeadbeefULL; Gpr[2] = UnmappedAddr; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4MemDiamond; Run.budget = 16u; Run.flags = KeepFlags;
    SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4MemDiamondCode, sizeof(Cir4MemDiamondCode), &Stop) == WAFEX_CIR_STEP_FALLBACK_JIT);
    CHECK(Gpr[0] == 0xdeadbeefULL && (Run.flags & KeepFlags) == KeepFlags &&
          Run.pc == EntryCir4MemDiamond && Gpr[4] == Rsp0 && S.StoreWrites == MdWritesBefore + 1u);

    // (xxvii) Real-FEX multi-block CIR4 jrcxz: FEX decodes jrcxz +8 as a 1-insn
    // temp_pred (0x04) region exiting to +2 (untaken) / +10 (taken), proving
    // direct bit-for-bit preservation of all 6 NZCV/PF/AF flags (both 0x8d5 and 0).
    CHECK(Cir4JrcxzExp.Cir3Bytes.size() >= WAFEX_CIR4_HEADER_BYTES + WAFEX_CIR4_BLOCK_BYTES &&
          std::memcmp(Cir4JrcxzExp.Cir3Bytes.data(), "CIR4", 4u) == 0);
    CHECK(!Cir4JrcxzExp.IsCyclic);
    CHECK(Cir4JrcxzExp.Cir3Bytes[16u] == 3u &&
          (Cir4JrcxzExp.Cir3Bytes[30u] & WAFEX_CIR4_EDGE_TEMP_PRED) != 0u);
    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryCir4Jrcxz, Cir4JrcxzCode, sizeof(Cir4JrcxzCode),
                                        Cir4JrcxzExp.Cir3Bytes.data(), static_cast<uint32_t>(Cir4JrcxzExp.Cir3Bytes.size()),
                                        Cir4JrcxzExp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    const uint64_t JrcxzBlkBefore = Sc.stats.cir4_blocks_executed;
    const uint64_t JrcxzInsnBefore = Sc.stats.cir4_insns_executed;
    const uint64_t JrcxzFlagSeeds[2] = {KeepFlags, 0ULL};
    for (uint64_t FSeed : JrcxzFlagSeeds) {
      Gpr[1] = 3ULL; Gpr[0] = 5ULL; Gpr[4] = Rsp0; // untaken -> exits to EntryCir4Jrcxz + 2
      Run.pc = EntryCir4Jrcxz; Run.budget = 16u; Run.flags = FSeed;
      SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4JrcxzCode, sizeof(Cir4JrcxzCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[0] == 5ULL && Gpr[1] == 3ULL && Gpr[4] == Rsp0 &&
            Run.pc == EntryCir4Jrcxz + 2ULL && (Run.flags & KeepFlags) == FSeed);

      Gpr[1] = 0ULL; Gpr[0] = 1ULL; Gpr[4] = Rsp0; // taken -> exits to EntryCir4Jrcxz + 10
      Run.pc = EntryCir4Jrcxz; Run.budget = 16u; Run.flags = FSeed;
      SeedFrame(Run);
      CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4JrcxzCode, sizeof(Cir4JrcxzCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[0] == 1ULL && Gpr[1] == 0ULL && Gpr[4] == Rsp0 &&
            Run.pc == EntryCir4Jrcxz + 10ULL && (Run.flags & KeepFlags) == FSeed);
    }
    CHECK(Sc.stats.cir4_blocks_executed == JrcxzBlkBefore + 4ULL &&
          Sc.stats.cir4_insns_executed == JrcxzInsnBefore + 4ULL);

    // (xxviii) H3 W422 real-FEX CIR4 SSE2 memchr-style branch, atomic CAS branch, and VecStore(16u) diamond
    CHECK(Cir4MemchrExp.Cir3Bytes.size() >= 4u && std::memcmp(Cir4MemchrExp.Cir3Bytes.data(), "CIR4", 4u) == 0);
    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryCir4Memchr, Cir4MemchrCode, sizeof(Cir4MemchrCode),
                                        Cir4MemchrExp.Cir3Bytes.data(), static_cast<uint32_t>(Cir4MemchrExp.Cir3Bytes.size()),
                                        Cir4MemchrExp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    std::memset(S.DataPage + 0x100u, 0x22, 16u);
    Gpr[7] = S.DataBase + 0x100u; std::memset(Xmm[1], 0x77, 16u); Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4Memchr; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4MemchrCode, sizeof(Cir4MemchrCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[7] == S.DataBase + 0x110u && Gpr[0] == 0ULL && Run.pc == RetTarget);
    S.DataPage[0x100u + 9u] = 0x77;
    Gpr[7] = S.DataBase + 0x100u; std::memset(Xmm[1], 0x77, 16u); Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4Memchr; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4MemchrCode, sizeof(Cir4MemchrCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[7] == S.DataBase + 0x100u && Gpr[0] == 9ULL && Run.pc == RetTarget);

    CHECK(Cir4CasBranchExp.Cir3Bytes.size() >= 4u && std::memcmp(Cir4CasBranchExp.Cir3Bytes.data(), "CIR4", 4u) == 0);
    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryCir4CasBranch, Cir4CasBranchCode, sizeof(Cir4CasBranchCode),
                                        Cir4CasBranchExp.Cir3Bytes.data(), static_cast<uint32_t>(Cir4CasBranchExp.Cir3Bytes.size()),
                                        Cir4CasBranchExp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    uint64_t CasSlot = 0x1234ULL;
    std::memcpy(S.DataPage + 0x120u, &CasSlot, 8u);
    Gpr[6] = S.DataBase + 0x120u; Gpr[0] = 0x1234ULL; Gpr[2] = 0x5678ULL; Gpr[1] = 10ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4CasBranch; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4CasBranchCode, sizeof(Cir4CasBranchCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    std::memcpy(&CasSlot, S.DataPage + 0x120u, 8u);
    CHECK(CasSlot == 0x5678ULL && Gpr[0] == 1ULL && Gpr[1] == 10ULL && Run.pc == RetTarget);
    Gpr[6] = S.DataBase + 0x120u; Gpr[0] = 0x9999ULL; Gpr[2] = 0xaaaaULL; Gpr[1] = 10ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4CasBranch; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4CasBranchCode, sizeof(Cir4CasBranchCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    std::memcpy(&CasSlot, S.DataPage + 0x120u, 8u);
    CHECK(CasSlot == 0x5678ULL && Gpr[0] == 0x5678ULL && Gpr[1] == 11ULL && Run.pc == RetTarget);

    CHECK(Cir4VecStoreDiamondExp.Cir3Bytes.size() >= 4u && std::memcmp(Cir4VecStoreDiamondExp.Cir3Bytes.data(), "CIR4", 4u) == 0);
    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryCir4VecStoreDiamond, Cir4VecStoreDiamondCode, sizeof(Cir4VecStoreDiamondCode),
                                        Cir4VecStoreDiamondExp.Cir3Bytes.data(), static_cast<uint32_t>(Cir4VecStoreDiamondExp.Cir3Bytes.size()),
                                        Cir4VecStoreDiamondExp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    std::memset(S.DataPage + 0x130u, 0, 16u);
    Gpr[7] = 0ULL; Gpr[6] = S.DataBase + 0x130u; Xmm[0][0] = 0x1111ULL; Xmm[0][1] = 0x2222ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4VecStoreDiamond; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4VecStoreDiamondCode, sizeof(Cir4VecStoreDiamondCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    uint64_t VsOut[2] = {0ULL, 0ULL};
    std::memcpy(VsOut, S.DataPage + 0x130u, 16u);
    CHECK(VsOut[0] == 0ULL && VsOut[1] == 0ULL && Run.pc == RetTarget);
    Gpr[7] = 1ULL; Gpr[6] = S.DataBase + 0x130u; Xmm[0][0] = 0xaaaabbbbccccddddULL; Xmm[0][1] = 0x1122334455667788ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4VecStoreDiamond; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4VecStoreDiamondCode, sizeof(Cir4VecStoreDiamondCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    std::memcpy(VsOut, S.DataPage + 0x130u, 16u);
    CHECK(VsOut[0] == 0xaaaabbbbccccddddULL && VsOut[1] == 0x1122334455667788ULL && Run.pc == RetTarget);

    // (xxix) H3 W424 real-FEX CIR4 memcmp-style 16-byte compare-and-branch & conditional pminsd/pmaxsd
    CHECK(Cir4MemcmpExp.Cir3Bytes.size() >= 4u && std::memcmp(Cir4MemcmpExp.Cir3Bytes.data(), "CIR4", 4u) == 0);
    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryCir4Memcmp, Cir4MemcmpCode, sizeof(Cir4MemcmpCode),
                                        Cir4MemcmpExp.Cir3Bytes.data(), static_cast<uint32_t>(Cir4MemcmpExp.Cir3Bytes.size()),
                                        Cir4MemcmpExp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    for (size_t i = 0u; i < 16u; ++i) { S.DataPage[0x140u + i] = static_cast<uint8_t>(i + 1u); S.DataPage[0x160u + i] = static_cast<uint8_t>(i + 1u); }
    Gpr[7] = S.DataBase + 0x140u; Gpr[6] = S.DataBase + 0x160u; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4Memcmp; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4MemcmpCode, sizeof(Cir4MemcmpCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0ULL && Run.pc == RetTarget);
    S.DataPage[0x160u + 15u] ^= 1u;
    Gpr[7] = S.DataBase + 0x140u; Gpr[6] = S.DataBase + 0x160u; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4Memcmp; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4MemcmpCode, sizeof(Cir4MemcmpCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 1ULL && Run.pc == RetTarget);

    CHECK(Cir4MinMaxExp.Cir3Bytes.size() >= 4u && std::memcmp(Cir4MinMaxExp.Cir3Bytes.data(), "CIR4", 4u) == 0);
    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryCir4MinMax, Cir4MinMaxCode, sizeof(Cir4MinMaxCode),
                                        Cir4MinMaxExp.Cir3Bytes.data(), static_cast<uint32_t>(Cir4MinMaxExp.Cir3Bytes.size()),
                                        Cir4MinMaxExp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    const uint64_t C4a[2] = {0x800000007fffffffULL, 0xffffffff00000001ULL};
    const uint64_t C4b[2] = {0x0000000180000001ULL, 0x00000000fffffffeULL};
    Gpr[1] = 0xffffffffULL; Gpr[2] = 0ULL; std::memcpy(Xmm[0], C4a, 16u); std::memcpy(Xmm[1], C4b, 16u); Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4MinMax; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4MinMaxCode, sizeof(Cir4MinMaxCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Xmm[0][0] == 0x8000000080000001ULL && Xmm[0][1] == 0xfffffffffffffffeULL && Run.pc == RetTarget);
    Gpr[1] = 0ULL; Gpr[2] = 0xffffffffULL; std::memcpy(Xmm[0], C4a, 16u); std::memcpy(Xmm[1], C4b, 16u); Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4MinMax; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4MinMaxCode, sizeof(Cir4MinMaxCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Xmm[0][0] == 0x000000017fffffffULL && Xmm[0][1] == 0x0000000000000001ULL && Run.pc == RetTarget);

    // (xxx) H3 W426/W429 real-FEX CIR4 idioms — EVERY export registered & executed across ALL branch arms.
    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryCir4Strlen16, Cir4Strlen16Code, sizeof(Cir4Strlen16Code),
                                        Cir4Strlen16Exp.Cir3Bytes.data(), static_cast<uint32_t>(Cir4Strlen16Exp.Cir3Bytes.size()),
                                        Cir4Strlen16Exp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    std::memset(S.DataPage + 0x180u, 0x41, 16u); S.DataPage[0x180u + 13u] = 0u;
    Gpr[7] = S.DataBase + 0x180u; Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4Strlen16; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4Strlen16Code, sizeof(Cir4Strlen16Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 13ULL && Run.pc == RetTarget);
    S.DataPage[0x180u + 13u] = 0x42u;
    Gpr[7] = S.DataBase + 0x180u; Gpr[4] = Rsp0; std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4Strlen16; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4Strlen16Code, sizeof(Cir4Strlen16Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 16ULL && Run.pc == RetTarget);

    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryCir4StrcmpByte, Cir4StrcmpByteCode, sizeof(Cir4StrcmpByteCode),
                                        Cir4StrcmpByteExp.Cir3Bytes.data(), static_cast<uint32_t>(Cir4StrcmpByteExp.Cir3Bytes.size()),
                                        Cir4StrcmpByteExp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    S.DataPage[0x190u] = 0x41u; S.DataPage[0x191u] = 0x41u;
    Gpr[7] = S.DataBase + 0x190u; Gpr[6] = S.DataBase + 0x191u; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4StrcmpByte; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4StrcmpByteCode, sizeof(Cir4StrcmpByteCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0ULL && Run.pc == RetTarget);
    S.DataPage[0x191u] = 0x44u;
    Gpr[7] = S.DataBase + 0x190u; Gpr[6] = S.DataBase + 0x191u; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4StrcmpByte; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4StrcmpByteCode, sizeof(Cir4StrcmpByteCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0x00000000fffffffdULL && Run.pc == RetTarget);

    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryCir4Clamp3Way, Cir4Clamp3WayCode, sizeof(Cir4Clamp3WayCode),
                                        Cir4Clamp3WayExp.Cir3Bytes.data(), static_cast<uint32_t>(Cir4Clamp3WayExp.Cir3Bytes.size()),
                                        Cir4Clamp3WayExp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[7] = 5ULL; Gpr[6] = 10ULL; Gpr[2] = 20ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4Clamp3Way; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4Clamp3WayCode, sizeof(Cir4Clamp3WayCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 10ULL && Run.pc == RetTarget);
    Gpr[7] = 25ULL; Gpr[6] = 10ULL; Gpr[2] = 20ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4Clamp3Way; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4Clamp3WayCode, sizeof(Cir4Clamp3WayCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 20ULL && Run.pc == RetTarget);
    Gpr[7] = 15ULL; Gpr[6] = 10ULL; Gpr[2] = 20ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4Clamp3Way; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4Clamp3WayCode, sizeof(Cir4Clamp3WayCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 15ULL && Run.pc == RetTarget);

    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryCir4Memcpy16Or8, Cir4Memcpy16Or8Code, sizeof(Cir4Memcpy16Or8Code),
                                        Cir4Memcpy16Or8Exp.Cir3Bytes.data(), static_cast<uint32_t>(Cir4Memcpy16Or8Exp.Cir3Bytes.size()),
                                        Cir4Memcpy16Or8Exp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    const uint64_t McSrc[2] = {0x0123456789abcdefULL, 0xfedcba9876543210ULL};
    const uint64_t McZero[2] = {0ULL, 0ULL};
    std::memcpy(S.DataPage + 0x1d0u, McSrc, 16u); std::memcpy(S.DataPage + 0x1e0u, McZero, 16u);
    Gpr[6] = S.DataBase + 0x1d0u; Gpr[7] = S.DataBase + 0x1e0u; Gpr[2] = 16ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4Memcpy16Or8; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4Memcpy16Or8Code, sizeof(Cir4Memcpy16Or8Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    uint64_t McDst[2] = {0ULL, 0ULL}; std::memcpy(McDst, S.DataPage + 0x1e0u, 16u);
    CHECK(McDst[0] == McSrc[0] && McDst[1] == McSrc[1] && Run.pc == RetTarget);
    std::memcpy(S.DataPage + 0x1e0u, McZero, 16u);
    Gpr[6] = S.DataBase + 0x1d0u; Gpr[7] = S.DataBase + 0x1e0u; Gpr[2] = 8ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4Memcpy16Or8; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4Memcpy16Or8Code, sizeof(Cir4Memcpy16Or8Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    std::memcpy(McDst, S.DataPage + 0x1e0u, 16u);
    CHECK(McDst[0] == McSrc[0] && McDst[1] == 0ULL && Run.pc == RetTarget);

    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryCir4Crc32Branch, Cir4Crc32BranchCode, sizeof(Cir4Crc32BranchCode),
                                        Cir4Crc32BranchExp.Cir3Bytes.data(), static_cast<uint32_t>(Cir4Crc32BranchExp.Cir3Bytes.size()),
                                        Cir4Crc32BranchExp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    Gpr[0] = 0ULL; Gpr[6] = 0x12345678ULL; Gpr[2] = 0xfa745634ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4Crc32Branch; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4Crc32BranchCode, sizeof(Cir4Crc32BranchCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 1ULL && Run.pc == RetTarget);
    Gpr[0] = 0ULL; Gpr[6] = 0x12345678ULL; Gpr[2] = 0xdeadbeefULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4Crc32Branch; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4Crc32BranchCode, sizeof(Cir4Crc32BranchCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    CHECK(Gpr[0] == 0ULL && Run.pc == RetTarget);

    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryCir4BswapLoadStore, Cir4BswapLoadStoreCode, sizeof(Cir4BswapLoadStoreCode),
                                        Cir4BswapLoadStoreExp.Cir3Bytes.data(), static_cast<uint32_t>(Cir4BswapLoadStoreExp.Cir3Bytes.size()),
                                        Cir4BswapLoadStoreExp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    uint64_t BsIn = 0x0102030405060708ULL, BsOut = 0ULL;
    std::memcpy(S.DataPage + 0x1a0u, &BsIn, 8u); std::memcpy(S.DataPage + 0x1a8u, &BsOut, 8u);
    Gpr[7] = S.DataBase + 0x1a0u; Gpr[6] = S.DataBase + 0x1a8u; Gpr[2] = 1ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4BswapLoadStore; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4BswapLoadStoreCode, sizeof(Cir4BswapLoadStoreCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    std::memcpy(&BsOut, S.DataPage + 0x1a8u, 8u);
    CHECK(BsOut == 0x0807060504030201ULL && Run.pc == RetTarget);
    BsOut = 0ULL; std::memcpy(S.DataPage + 0x1a8u, &BsOut, 8u);
    Gpr[7] = S.DataBase + 0x1a0u; Gpr[6] = S.DataBase + 0x1a8u; Gpr[2] = 0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4BswapLoadStore; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4BswapLoadStoreCode, sizeof(Cir4BswapLoadStoreCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    std::memcpy(&BsOut, S.DataPage + 0x1a8u, 8u);
    CHECK(BsOut == BsIn && Run.pc == RetTarget);

    // (xxxi) H3 W429: CIR4 multi-block CheckAlign rollback (store in B0, conditional movaps CheckAlign in B1).
    CHECK(Cir4AlignBranchExp.Cir3Bytes.size() >= 4u && std::memcmp(Cir4AlignBranchExp.Cir3Bytes.data(), "CIR4", 4u) == 0);
    CHECK(WafexCirSidecarRegisterCir4Ex(&Sc, EntryCir4AlignBranch, Cir4AlignBranchCode, sizeof(Cir4AlignBranchCode),
                                        Cir4AlignBranchExp.Cir3Bytes.data(), static_cast<uint32_t>(Cir4AlignBranchExp.Cir3Bytes.size()),
                                        Cir4AlignBranchExp.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
    const uint64_t AbVecLo = 0x0102030405060708ULL, AbVecHi = 0x1112131415161718ULL;
    const uint64_t AbSentMem = 0x9988776655443322ULL, AbNewMem = 0xaaaaaaaaaaaaaaaaULL;
    std::memcpy(S.DataPage + 0x220u, &AbVecLo, 8u); std::memcpy(S.DataPage + 0x228u, &AbVecHi, 8u);
    // Untaken B1 (rdx=0, rdi misaligned): store commits.
    std::memcpy(S.DataPage + 0x230u, &AbSentMem, 8u);
    const uint64_t AbWrites0 = S.StoreWrites;
    Gpr[7] = S.DataBase + 0x228u; Gpr[6] = S.DataBase + 0x230u; Gpr[1] = AbNewMem; Gpr[2] = 0ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4AlignBranch; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4AlignBranchCode, sizeof(Cir4AlignBranchCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    uint64_t AbGot = 0ULL; std::memcpy(&AbGot, S.DataPage + 0x230u, 8u);
    CHECK(AbGot == AbNewMem && S.StoreWrites == AbWrites0 + 1u && Run.pc == RetTarget);
    // Taken B1 aligned (rdx=1, rdi 16B aligned): store commits & xmm0 loaded.
    std::memcpy(S.DataPage + 0x230u, &AbSentMem, 8u); Xmm[0][0] = 0ULL; Xmm[0][1] = 0ULL;
    Gpr[7] = S.DataBase + 0x220u; Gpr[6] = S.DataBase + 0x230u; Gpr[1] = AbNewMem; Gpr[2] = 1ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4AlignBranch; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4AlignBranchCode, sizeof(Cir4AlignBranchCode), &Stop) == WAFEX_CIR_STEP_EXECUTED);
    std::memcpy(&AbGot, S.DataPage + 0x230u, 8u);
    CHECK(AbGot == AbNewMem && Xmm[0][0] == AbVecLo && Xmm[0][1] == AbVecHi && S.StoreWrites == AbWrites0 + 2u && Run.pc == RetTarget);
#if defined(ARCHITECTURE_wasm64)
    // Taken B1 misaligned (rdx=1, rdi misaligned): FALLBACK_JIT with ZERO store/XMM/PC/flag mutation!
    // Real x86 MOVAPS emits OP_WASMCHECKALIGNMENT only under ARCHITECTURE_wasm64 (Vector.cpp:33).
    std::memcpy(S.DataPage + 0x230u, &AbSentMem, 8u); Xmm[0][0] = 0xdeadULL; Xmm[0][1] = 0xbeefULL;
    Gpr[7] = S.DataBase + 0x228u; Gpr[6] = S.DataBase + 0x230u; Gpr[1] = AbNewMem; Gpr[2] = 1ULL; Gpr[4] = Rsp0;
    std::memcpy(S.StackPage + (Rsp0 - S.StackBase), &RetTarget, sizeof(RetTarget));
    Run.pc = EntryCir4AlignBranch; Run.budget = 16u; Run.flags = KeepFlags; SeedFrame(Run);
    CHECK(WafexCirSidecarTryExec(&Sc, Frame, sizeof(Frame), &Run, Cir4AlignBranchCode, sizeof(Cir4AlignBranchCode), &Stop) == WAFEX_CIR_STEP_FALLBACK_JIT);
    std::memcpy(&AbGot, S.DataPage + 0x230u, 8u);
    CHECK(AbGot == AbSentMem && Xmm[0][0] == 0xdeadULL && Xmm[0][1] == 0xbeefULL &&
          S.StoreWrites == AbWrites0 + 2u && Run.pc == EntryCir4AlignBranch && Gpr[4] == Rsp0 && (Run.flags & KeepFlags) == KeepFlags);
#endif

    // H3 W436: Real-IR export + execution tests for fused read-only scalar ops
    // (OP_WASMMADD, OP_WASMADDRSCALEADD, OP_WASMROTXOR, OP_WASMABS) on ALL hosts.
    {
      const uint64_t FusedEntry = S.CodeBase + 0x000u;
      const uint32_t FusedLen = 4u;
      const uint8_t* FusedBytes = S.CodePage + 0x000u;
      const uint64_t FusedEnd = FusedEntry + FusedLen;
      const auto RegGpr = [](uint8_t Idx) {
        return FEXCore::IR::OrderedNodeWrapper::FromImmediate(
            FEXCore::IR::PhysicalRegister(FEXCore::IR::RegClass::GPRFixed, Idx).Raw);
      };
      auto InitFusedIR = [&](AlignSyntheticIR& B,
                             FEXCore::IR::OrderedNodeWrapper* OutHdrW,
                             FEXCore::IR::OrderedNodeWrapper* OutCBW,
                             FEXCore::IR::IROp_CodeBlock** OutCB,
                             FEXCore::IR::OrderedNodeWrapper* OutBeginW) {
        B.Data.reserve(4096u);
        B.List.reserve(4096u);
        B.List.resize(sizeof(FEXCore::IR::OrderedNode), 0u);
        FEXCore::IR::IROp_IRHeader* Hdr = nullptr;
        *OutHdrW = B.AppendOp(FEXCore::IR::IROps::OP_IRHEADER, FEXCore::IR::OpSize::iInvalid, &Hdr);
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        *OutCBW = B.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, &CB);
        CB->EntryPoint = true;
        CB->GuestBlockBoundary = true;
        CB->GuestEntryOffset = 0u;
        FEXCore::IR::IROp_BeginBlock* Begin = nullptr;
        *OutBeginW = B.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, &Begin);
        CB->Begin = *OutBeginW;
        *OutCB = CB;
      };
      auto FinalizeAndExec = [&](AlignSyntheticIR& B,
                                 FEXCore::IR::OrderedNodeWrapper HdrW,
                                 FEXCore::IR::OrderedNodeWrapper CBW,
                                 FEXCore::IR::IROp_CodeBlock* CB,
                                 FEXCore::IR::OrderedNodeWrapper BeginW,
                                 FEXCore::IR::OrderedNodeWrapper OpW) {
        B.SetReg(OpW, FEXCore::IR::RegClass::GPRFixed, 0u);
        FEXCore::IR::IROp_InlineConstant* NextC = nullptr;
        auto NextCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &NextC);
        NextC->Constant = FusedEnd;
        FEXCore::IR::IROp_ExitFunction* Ex = nullptr;
        auto ExW = B.AppendOp(FEXCore::IR::IROps::OP_EXITFUNCTION, FEXCore::IR::OpSize::i64Bit, &Ex);
        Ex->NewRIP = NextCW;
        Ex->Hint = FEXCore::IR::BranchHint::None;
        FEXCore::IR::IROp_EndBlock* End = nullptr;
        auto EndW = B.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, &End);
        End->BlockHeader = CBW;
        B.LinkNext(BeginW, OpW);
        B.LinkNext(OpW, NextCW);
        B.LinkNext(NextCW, ExW);
        B.LinkNext(ExW, EndW);
        CB->Last = EndW;
        auto* HdrLive = reinterpret_cast<FEXCore::IR::IROp_IRHeader*>(
            B.Data.data() + reinterpret_cast<FEXCore::IR::OrderedNode*>(B.List.data() + HdrW.NodeOffset)->Header.Value.NodeOffset);
        HdrLive->BlockCount = 1u;
        HdrLive->PostRA = true;
        HdrLive->Blocks = CBW;
        FEXCore::IR::IRListView View(B.Data.data(), B.List.data(), B.Data.size(), B.List.size());
        Wafex::ColdIR::ColdIR2BExportInput In;
        In.EntryRIP = FusedEntry;
        In.GuestCodeBytes = FusedLen;
        In.ExpectedGuestInsns = 1u;
        In.CodePageWritable = false;
        In.HasTrapFlag = false;
        auto Exp = Wafex::ColdIR::ExportPostRAToCIR2B(View, In);
        CHECK(Exp.Success);
        auto FusedSc = std::make_unique<WafexCirSidecar>();
        WafexCirSidecarInit(FusedSc.get(), &Auth, /*enabled=*/1u, /*promote_threshold=*/16u);
        CHECK(WafexCirSidecarRegisterRecordEx(FusedSc.get(), FusedEntry, FusedBytes, FusedLen,
                                              Exp.Cir3Bytes.data(),
                                              static_cast<uint32_t>(Exp.Cir3Bytes.size()),
                                              WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
        Run.pc = FusedEntry; Run.budget = 8u; Run.flags = KeepFlags; SeedFrame(Run);
        CHECK(WafexCirSidecarTryExec(FusedSc.get(), Frame, sizeof(Frame), &Run, FusedBytes, FusedLen, &Stop) == WAFEX_CIR_STEP_EXECUTED);
        CHECK(Run.pc == FusedEnd && (Run.flags & KeepFlags) == KeepFlags);
      };

      // 1. WasmMAdd i64 (Subtract=0): r0 = r1 * r2 + r0 (aliasing dst == addend)
      {
        AlignSyntheticIR B;
        FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        InitFusedIR(B, &HdrW, &CBW, &CB, &BeginW);
        FEXCore::IR::IROp_WasmMAdd* M = nullptr;
        auto OpW = B.AppendOp(FEXCore::IR::IROps::OP_WASMMADD, FEXCore::IR::OpSize::i64Bit, &M);
        M->Mul1 = RegGpr(1u); M->Mul2 = RegGpr(2u); M->Addend = RegGpr(0u); M->Subtract = false;
        Gpr[0] = 100ULL; Gpr[1] = 7ULL; Gpr[2] = 9ULL;
        FinalizeAndExec(B, HdrW, CBW, CB, BeginW, OpW);
        CHECK(Gpr[0] == 163ULL);
      }
      // 2. WasmMAdd i32 (Subtract=1): r0 = zext32(r0 - r1 * r2)
      {
        AlignSyntheticIR B;
        FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        InitFusedIR(B, &HdrW, &CBW, &CB, &BeginW);
        FEXCore::IR::IROp_WasmMAdd* M = nullptr;
        auto OpW = B.AppendOp(FEXCore::IR::IROps::OP_WASMMADD, FEXCore::IR::OpSize::i32Bit, &M);
        M->Mul1 = RegGpr(1u); M->Mul2 = RegGpr(2u); M->Addend = RegGpr(0u); M->Subtract = true;
        Gpr[0] = 0xffff'ffff'0000'0010ULL; Gpr[1] = 5ULL; Gpr[2] = 4ULL;
        FinalizeAndExec(B, HdrW, CBW, CB, BeginW, OpW);
        CHECK(Gpr[0] == 0xffff'fffcULL);
      }
      // 3. WasmAddrScaleAdd i64 (Shift=3, Disp=-16): r0 = r0 + (r0 << 3) - 16
      {
        AlignSyntheticIR B;
        FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        InitFusedIR(B, &HdrW, &CBW, &CB, &BeginW);
        FEXCore::IR::IROp_WasmAddrScaleAdd* A = nullptr;
        auto OpW = B.AppendOp(FEXCore::IR::IROps::OP_WASMADDRSCALEADD, FEXCore::IR::OpSize::i64Bit, &A);
        A->Base = RegGpr(0u); A->Index = RegGpr(0u); A->Shift = 3u; A->Disp = -16;
        Gpr[0] = 10ULL;
        FinalizeAndExec(B, HdrW, CBW, CB, BeginW, OpW);
        CHECK(Gpr[0] == 74ULL);
      }
      // 4. WasmRotXor i32 (Rot=13): r0 = zext32(r1 ^ rotr32(r2, 13))
      {
        AlignSyntheticIR B;
        FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        InitFusedIR(B, &HdrW, &CBW, &CB, &BeginW);
        FEXCore::IR::IROp_WasmRotXor* R = nullptr;
        auto OpW = B.AppendOp(FEXCore::IR::IROps::OP_WASMROTXOR, FEXCore::IR::OpSize::i32Bit, &R);
        R->Src1 = RegGpr(1u); R->Src2 = RegGpr(2u); R->Rot = 13u;
        const uint32_t V1 = 0x1234'5678u, V2 = 0x9abc'def0u;
        const uint32_t Want = V1 ^ ((V2 >> 13u) | (V2 << 19u));
        Gpr[1] = 0xdead'0000'0000'0000ULL | V1; Gpr[2] = 0xbeef'0000'0000'0000ULL | V2;
        FinalizeAndExec(B, HdrW, CBW, CB, BeginW, OpW);
        CHECK(Gpr[0] == static_cast<uint64_t>(Want));
      }
      // 5. WasmAbs i64 (-42, INT64_MIN) & i32 (INT32_MIN)
      {
        AlignSyntheticIR B;
        FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        InitFusedIR(B, &HdrW, &CBW, &CB, &BeginW);
        FEXCore::IR::IROp_WasmAbs* Ab = nullptr;
        auto OpW = B.AppendOp(FEXCore::IR::IROps::OP_WASMABS, FEXCore::IR::OpSize::i64Bit, &Ab);
        Ab->Src = RegGpr(0u);
        Gpr[0] = static_cast<uint64_t>(-42LL);
        FinalizeAndExec(B, HdrW, CBW, CB, BeginW, OpW);
        CHECK(Gpr[0] == 42ULL);
        Gpr[0] = 0x8000'0000'0000'0000ULL;
        FinalizeAndExec(B, HdrW, CBW, CB, BeginW, OpW);
        CHECK(Gpr[0] == 0x8000'0000'0000'0000ULL);
      }
      {
        AlignSyntheticIR B;
        FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        InitFusedIR(B, &HdrW, &CBW, &CB, &BeginW);
        FEXCore::IR::IROp_WasmAbs* Ab = nullptr;
        auto OpW = B.AppendOp(FEXCore::IR::IROps::OP_WASMABS, FEXCore::IR::OpSize::i32Bit, &Ab);
        Ab->Src = RegGpr(0u);
        Gpr[0] = 0xffff'ffff'8000'0000ULL;
        FinalizeAndExec(B, HdrW, CBW, CB, BeginW, OpW);
        CHECK(Gpr[0] == 0x8000'0000ULL);
      }
      // 6. H3 W438: WasmBitfieldAndShift i64 (Shift=12, Mask=0xff) & i32 (Shift=0, Mask=0x0f0f)
      {
        AlignSyntheticIR B;
        FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        InitFusedIR(B, &HdrW, &CBW, &CB, &BeginW);
        FEXCore::IR::IROp_WasmBitfieldAndShift* BS = nullptr;
        auto OpW = B.AppendOp(FEXCore::IR::IROps::OP_WASMBITFIELDANDSHIFT, FEXCore::IR::OpSize::i64Bit, &BS);
        BS->Src = RegGpr(0u); BS->Shift = 12u; BS->Mask = 0xffULL;
        Gpr[0] = 0x1234'5678'9abc'def0ULL;
        FinalizeAndExec(B, HdrW, CBW, CB, BeginW, OpW);
        CHECK(Gpr[0] == 0xcdu);
      }
      {
        AlignSyntheticIR B;
        FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        InitFusedIR(B, &HdrW, &CBW, &CB, &BeginW);
        FEXCore::IR::IROp_WasmBitfieldAndShift* BS = nullptr;
        auto OpW = B.AppendOp(FEXCore::IR::IROps::OP_WASMBITFIELDANDSHIFT, FEXCore::IR::OpSize::i32Bit, &BS);
        BS->Src = RegGpr(1u); BS->Shift = 4u; BS->Mask = 0xffff'ffffULL;
        Gpr[1] = 0xdead'0000'1234'5678ULL;
        FinalizeAndExec(B, HdrW, CBW, CB, BeginW, OpW);
        CHECK(Gpr[0] == 0x0123'4567ULL);
      }
      // 7. H3 W438: WasmXorMul i64 (aliasing r0 = (r0 ^ r0) * r0 == 0) & i32
      {
        AlignSyntheticIR B;
        FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        InitFusedIR(B, &HdrW, &CBW, &CB, &BeginW);
        FEXCore::IR::IROp_WasmXorMul* XM = nullptr;
        auto OpW = B.AppendOp(FEXCore::IR::IROps::OP_WASMXORMUL, FEXCore::IR::OpSize::i64Bit, &XM);
        XM->Src1 = RegGpr(1u); XM->Src2 = RegGpr(2u); XM->Mul = RegGpr(0u);
        Gpr[0] = 7ULL; Gpr[1] = 0x15ULL; Gpr[2] = 0x03ULL;
        FinalizeAndExec(B, HdrW, CBW, CB, BeginW, OpW);
        CHECK(Gpr[0] == ((0x15ULL ^ 0x03ULL) * 7ULL));
      }
      // 8. H3 W438: WasmMaskALU i32 (Sub): r0 = zext32((r0 & 0xff) - r1)
      {
        AlignSyntheticIR B;
        FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        InitFusedIR(B, &HdrW, &CBW, &CB, &BeginW);
        FEXCore::IR::IROp_WasmMaskALU* MA = nullptr;
        auto OpW = B.AppendOp(FEXCore::IR::IROps::OP_WASMMASKALU, FEXCore::IR::OpSize::i32Bit, &MA);
        MA->Src1 = RegGpr(0u); MA->Src2 = RegGpr(1u); MA->Mask = 0xffULL; MA->ALUOp = 1u;
        Gpr[0] = 0xffff'0000'0000'0105ULL; Gpr[1] = 0x10ULL;
        FinalizeAndExec(B, HdrW, CBW, CB, BeginW, OpW);
        CHECK(Gpr[0] == 0xffff'fff5ULL);
      }
      // 9. H3 W438: WasmBitSelect i64: r0 = ((r1 ^ r0) & r2) ^ r0
      {
        AlignSyntheticIR B;
        FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        InitFusedIR(B, &HdrW, &CBW, &CB, &BeginW);
        FEXCore::IR::IROp_WasmBitSelect* Sel = nullptr;
        auto OpW = B.AppendOp(FEXCore::IR::IROps::OP_WASMBITSELECT, FEXCore::IR::OpSize::i64Bit, &Sel);
        Sel->Src1 = RegGpr(1u); Sel->Src2 = RegGpr(0u); Sel->Mask = RegGpr(2u);
        Gpr[0] = 0xaaaa'aaaa'aaaa'aaaaULL; Gpr[1] = 0x5555'5555'5555'5555ULL; Gpr[2] = 0x0f0f'0f0f'0f0f'0f0fULL;
        FinalizeAndExec(B, HdrW, CBW, CB, BeginW, OpW);
        CHECK(Gpr[0] == 0xa5a5'a5a5'a5a5'a5a5ULL);
      }
      // 10. H3 W438: WasmExtendALU i64 (SXTB=3, ShiftAmt=2, AluOp=Add=0)
      {
        AlignSyntheticIR B;
        FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        InitFusedIR(B, &HdrW, &CBW, &CB, &BeginW);
        FEXCore::IR::IROp_WasmExtendALU* EA = nullptr;
        auto OpW = B.AppendOp(FEXCore::IR::IROps::OP_WASMEXTENDALU, FEXCore::IR::OpSize::i64Bit, &EA);
        EA->Src1 = RegGpr(0u); EA->Src2 = RegGpr(1u); EA->ExtKind = 3u; EA->ShiftAmt = 2u; EA->AluOp = 0u;
        Gpr[0] = 100ULL; Gpr[1] = 0x1234'0000'0000'00feULL; // sext8(0xfe) = -2, << 2 = -8
        FinalizeAndExec(B, HdrW, CBW, CB, BeginW, OpW);
        CHECK(Gpr[0] == 92ULL);
      }

      // H3 W447: real-IR export -> execute differential checks for W439, W444, and W445.
      const auto RegFpr = [](uint8_t Idx) {
        return FEXCore::IR::OrderedNodeWrapper::FromImmediate(
            FEXCore::IR::PhysicalRegister(FEXCore::IR::RegClass::FPRFixed, Idx).Raw);
      };
      auto ExportAndExecChain = [&](AlignSyntheticIR& B,
                                    FEXCore::IR::OrderedNodeWrapper HdrW,
                                    FEXCore::IR::OrderedNodeWrapper CBW,
                                    FEXCore::IR::IROp_CodeBlock* CB,
                                    FEXCore::IR::OrderedNodeWrapper BeginW,
                                    const std::vector<FEXCore::IR::OrderedNodeWrapper>& Ops,
                                    uint64_t InitFlags) -> Wafex::ColdIR::ColdIR2BExportResult {
        FEXCore::IR::IROp_InlineConstant* NextC = nullptr;
        auto NextCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &NextC);
        NextC->Constant = FusedEnd;
        FEXCore::IR::IROp_ExitFunction* Ex = nullptr;
        auto ExW = B.AppendOp(FEXCore::IR::IROps::OP_EXITFUNCTION, FEXCore::IR::OpSize::i64Bit, &Ex);
        Ex->NewRIP = NextCW;
        Ex->Hint = FEXCore::IR::BranchHint::None;
        FEXCore::IR::IROp_EndBlock* End = nullptr;
        auto EndW = B.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, &End);
        End->BlockHeader = CBW;
        FEXCore::IR::OrderedNodeWrapper Prev = BeginW;
        for (const auto& W : Ops) {
          B.LinkNext(Prev, W);
          Prev = W;
        }
        B.LinkNext(Prev, NextCW);
        B.LinkNext(NextCW, ExW);
        B.LinkNext(ExW, EndW);
        CB->Last = EndW;
        auto* HdrLive = reinterpret_cast<FEXCore::IR::IROp_IRHeader*>(
            B.Data.data() + reinterpret_cast<FEXCore::IR::OrderedNode*>(B.List.data() + HdrW.NodeOffset)->Header.Value.NodeOffset);
        HdrLive->BlockCount = 1u;
        HdrLive->PostRA = true;
        HdrLive->Blocks = CBW;
        FEXCore::IR::IRListView View(B.Data.data(), B.List.data(), B.Data.size(), B.List.size());
        Wafex::ColdIR::ColdIR2BExportInput In;
        In.EntryRIP = FusedEntry;
        In.GuestCodeBytes = FusedLen;
        In.ExpectedGuestInsns = 3u;
        In.CodePageWritable = false;
        In.HasTrapFlag = false;
        auto Exp = Wafex::ColdIR::ExportPostRAToCIR2B(View, In);
        CHECK(Exp.Success);
        auto ScChain = std::make_unique<WafexCirSidecar>();
        WafexCirSidecarInit(ScChain.get(), &Auth, /*enabled=*/1u, /*promote_threshold=*/16u);
        CHECK(WafexCirSidecarRegisterRecordEx(ScChain.get(), FusedEntry, FusedBytes, FusedLen,
                                              Exp.Cir3Bytes.data(),
                                              static_cast<uint32_t>(Exp.Cir3Bytes.size()),
                                              WAFEX_CIR_SRC_REAL_FEX_IR) == 1);
        Run.pc = FusedEntry; Run.budget = 8u; Run.flags = InitFlags; SeedFrame(Run);
        CHECK(WafexCirSidecarTryExec(ScChain.get(), Frame, sizeof(Frame), &Run, FusedBytes, FusedLen, &Stop) == WAFEX_CIR_STEP_EXECUTED);
        CHECK(Run.pc == FusedEnd);
        return Exp;
      };

      // 11. H3 W444: OP_NZCVSELECTV(EQ) preserves WRITE_NZCV on preceding AddWithFlags across overwriting SubWithFlags.
      {
        AlignSyntheticIR B;
        FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        InitFusedIR(B, &HdrW, &CBW, &CB, &BeginW);
        FEXCore::IR::IROp_AddWithFlags* AddOp = nullptr;
        auto AddW = B.AppendOp(FEXCore::IR::IROps::OP_ADDWITHFLAGS, FEXCore::IR::OpSize::i64Bit, &AddOp);
        AddOp->Src1 = RegGpr(0u); AddOp->Src2 = RegGpr(1u);
        B.SetReg(AddW, FEXCore::IR::RegClass::GPRFixed, 0u);
        FEXCore::IR::IROp_NZCVSelectV* SelOp = nullptr;
        auto SelW = B.AppendOp(FEXCore::IR::IROps::OP_NZCVSELECTV, FEXCore::IR::OpSize::i128Bit, &SelOp);
        SelOp->Cond = FEXCore::IR::CondClass::EQ; SelOp->TrueVal = RegFpr(1u); SelOp->FalseVal = RegFpr(2u);
        B.SetReg(SelW, FEXCore::IR::RegClass::FPRFixed, 0u);
        FEXCore::IR::IROp_SubWithFlags* SubOp = nullptr;
        auto SubW = B.AppendOp(FEXCore::IR::IROps::OP_SUBWITHFLAGS, FEXCore::IR::OpSize::i64Bit, &SubOp);
        SubOp->Src1 = RegGpr(2u); SubOp->Src2 = RegGpr(3u);
        B.SetReg(SubW, FEXCore::IR::RegClass::GPRFixed, 2u);
        Gpr[0] = 0ULL; Gpr[1] = 0ULL; Gpr[2] = 9ULL; Gpr[3] = 4ULL;
        Xmm[0][0] = 0ULL; Xmm[0][1] = 0ULL;
        Xmm[1][0] = 0x1122334455667788ULL; Xmm[1][1] = 0x99aabbccddeeff00ULL;
        Xmm[2][0] = 0xfedcba9876543210ULL; Xmm[2][1] = 0x0123456789abcdefULL;
        const auto Exp = ExportAndExecChain(B, HdrW, CBW, CB, BeginW, {AddW, SelW, SubW}, 0ULL);
        CHECK(Exp.Cir3Bytes.size() >= 40u + 16u && (Exp.Cir3Bytes[45u] & 0x02u) != 0u);
        CHECK(Xmm[0][0] == 0x1122334455667788ULL && Xmm[0][1] == 0x99aabbccddeeff00ULL);
        CHECK(Gpr[2] == 5ULL && ((Run.flags >> 6) & 1u) == 0u);
      }

      // 12. H3 W445a: narrow ShiftNzcv(w=1) slot overwritten by 64-bit Add must emit Copy(w=8), not stale Copy(w=1).
      {
        AlignSyntheticIR B;
        FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        InitFusedIR(B, &HdrW, &CBW, &CB, &BeginW);
        FEXCore::IR::IROp_InlineConstant* OneC = nullptr;
        auto OneW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &OneC);
        OneC->Constant = 1ULL;
        FEXCore::IR::IROp_Lshl* ShOp = nullptr;
        auto ShW = B.AppendOp(FEXCore::IR::IROps::OP_LSHL, FEXCore::IR::OpSize::i8Bit, &ShOp);
        ShOp->Src1 = RegGpr(1u); ShOp->Src2 = OneW;
        B.SetReg(ShW, FEXCore::IR::RegClass::GPR, 0u);
        FEXCore::IR::IROp_Add* AddOp = nullptr;
        auto AddW = B.AppendOp(FEXCore::IR::IROps::OP_ADD, FEXCore::IR::OpSize::i64Bit, &AddOp);
        AddOp->Src1 = ShW; AddOp->Src2 = RegGpr(3u);
        B.SetReg(AddW, FEXCore::IR::RegClass::GPR, 0u);
        FEXCore::IR::IROp_StoreRegister* StOp = nullptr;
        auto StW = B.AppendOp(FEXCore::IR::IROps::OP_STOREREGISTER, FEXCore::IR::OpSize::i64Bit, &StOp);
        StOp->Value = AddW;
        B.SetReg(StW, FEXCore::IR::RegClass::GPRFixed, 0u);
        Gpr[0] = 0ULL; Gpr[1] = 0x05ULL; Gpr[3] = 0x1234'5678'9abc'def0ULL;
        ExportAndExecChain(B, HdrW, CBW, CB, BeginW, {OneW, ShW, AddW, StW}, KeepFlags);
        CHECK(Gpr[0] == (0x1234'5678'9abc'def0ULL + 0x0aULL));
      }

      // 13. H3 W445b: pure immediate 32-bit Shr after 64-bit AddWithFlags must not poison ShiftDstSlot with width=4.
      {
        AlignSyntheticIR B;
        FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        InitFusedIR(B, &HdrW, &CBW, &CB, &BeginW);
        FEXCore::IR::IROp_AddWithFlags* AddOp = nullptr;
        auto AddW = B.AppendOp(FEXCore::IR::IROps::OP_ADDWITHFLAGS, FEXCore::IR::OpSize::i64Bit, &AddOp);
        AddOp->Src1 = RegGpr(1u); AddOp->Src2 = RegGpr(3u);
        B.SetReg(AddW, FEXCore::IR::RegClass::GPR, 0u);
        FEXCore::IR::IROp_InlineConstant* FourC = nullptr;
        auto FourW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &FourC);
        FourC->Constant = 4ULL;
        FEXCore::IR::IROp_Lshr* ShOp = nullptr;
        auto ShW = B.AppendOp(FEXCore::IR::IROps::OP_LSHR, FEXCore::IR::OpSize::i32Bit, &ShOp);
        ShOp->Src1 = RegGpr(2u); ShOp->Src2 = FourW;
        B.SetReg(ShW, FEXCore::IR::RegClass::GPR, 1u);
        FEXCore::IR::IROp_StoreRegister* StOp = nullptr;
        auto StW = B.AppendOp(FEXCore::IR::IROps::OP_STOREREGISTER, FEXCore::IR::OpSize::i64Bit, &StOp);
        StOp->Value = AddW;
        B.SetReg(StW, FEXCore::IR::RegClass::GPRFixed, 0u);
        Gpr[0] = 0ULL; Gpr[1] = 0x1234'5678'9abc'def0ULL; Gpr[2] = 0x100ULL; Gpr[3] = 0x10ULL;
        ExportAndExecChain(B, HdrW, CBW, CB, BeginW, {AddW, FourW, ShW, StW}, KeepFlags);
        CHECK(Gpr[0] == (0x1234'5678'9abc'def0ULL + 0x10ULL));
      }

      // 14. H3 W439: dead-flag pruning preserves WritePF on preceding AddWithFlags+StorePF while AF is live.
      // Use rsi (slot 6) for AddWithFlags because the trailing CarryInvert helper (dst=0) invalidates
      // LastFlagDstSlot when the destination is rax (slot 0), preventing StorePF folding onto Add.
      {
        AlignSyntheticIR B;
        FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
        FEXCore::IR::IROp_CodeBlock* CB = nullptr;
        InitFusedIR(B, &HdrW, &CBW, &CB, &BeginW);
        FEXCore::IR::IROp_AddWithFlags* AddOp = nullptr;
        auto AddW = B.AppendOp(FEXCore::IR::IROps::OP_ADDWITHFLAGS, FEXCore::IR::OpSize::i64Bit, &AddOp);
        AddOp->Src1 = RegGpr(1u); AddOp->Src2 = RegGpr(2u);
        B.SetReg(AddW, FEXCore::IR::RegClass::GPRFixed, 6u);
        FEXCore::IR::IROp_StorePF* Pf1Op = nullptr;
        auto Pf1W = B.AppendOp(FEXCore::IR::IROps::OP_STOREPF, FEXCore::IR::OpSize::i64Bit, &Pf1Op);
        Pf1Op->Value = AddW;
        FEXCore::IR::IROp_SubWithFlags* SubOp = nullptr;
        auto SubW = B.AppendOp(FEXCore::IR::IROps::OP_SUBWITHFLAGS, FEXCore::IR::OpSize::i64Bit, &SubOp);
        SubOp->Src1 = RegGpr(4u); SubOp->Src2 = RegGpr(5u);
        B.SetReg(SubW, FEXCore::IR::RegClass::GPRFixed, 3u);
        FEXCore::IR::IROp_StorePF* Pf2Op = nullptr;
        auto Pf2W = B.AppendOp(FEXCore::IR::IROps::OP_STOREPF, FEXCore::IR::OpSize::i64Bit, &Pf2Op);
        Pf2Op->Value = SubW;
        Gpr[6] = 0ULL; Gpr[1] = 0x10ULL; Gpr[2] = 0x01ULL;
        Gpr[3] = 0ULL; Gpr[4] = 0x00ULL; Gpr[5] = 0x00ULL;
        const auto Exp = ExportAndExecChain(B, HdrW, CBW, CB, BeginW, {AddW, Pf1W, SubW, Pf2W}, (1ULL << 4) | (1ULL << 2));
        CHECK(Exp.Cir3Bytes.size() >= 40u + 16u && (Exp.Cir3Bytes[45u] & 0x04u) != 0u);
        CHECK(Gpr[6] == 0x11ULL && Gpr[3] == 0ULL && ((Run.flags >> 4) & 1u) == 1u && ((Run.flags >> 2) & 1u) == 1u);
      }
    }

    std::printf("[PASS] TestGuestIR Production CIR Real-FEX Cold Path: add_b=%zu cond_b=%zu store_b=%zu cqo_b=%zu pushpop_b=%zu lea_b=%zu shlcl_b=%zu mstore_b=%zu cmov_b=%zu adc_b=%zu imul_b=%zu movsxd_b=%zu negnot_b=%zu shrcl_b=%zu setne_b=%zu diamond_cir4_b=%zu loop_cir4_b=%zu sbb_b=%zu incdeccf_b=%zu bswap_b=%zu btimm_b=%zu div64_b=%zu cir4_immcmp_b=%zu cir4_memdiamond_b=%zu cir4_jrcxz_b=%zu cqo_clobber_rejected=1 inval_pfn=1 inval_gen=1 inval_asid=1 byte_tamper=1 mstore_zero_partial=1 div_zero_trap=1 md_fault_rollback=1 cir_exec=%llu insns=%llu cir4_exec=%llu cir4_insns=%llu cir4_exports=%llu promoted=%llu fallback_jit=%llu store_writes=%llu\n",
                AddExp.Cir3Bytes.size(), CondExp.Cir3Bytes.size(), StoreExp.Cir3Bytes.size(),
                CqoCleanExp.Cir3Bytes.size(), PushPopExp.Cir3Bytes.size(),
                LeaExp.Cir3Bytes.size(), ShlClExp.Cir3Bytes.size(), MultiStoreExp.Cir3Bytes.size(), CmovExp.Cir3Bytes.size(),
                AdcExp.Cir3Bytes.size(), ImulExp.Cir3Bytes.size(), MovsxdExp.Cir3Bytes.size(),
                NegNotExp.Cir3Bytes.size(), ShrClExp.Cir3Bytes.size(), SetneExp.Cir3Bytes.size(),
                DiamondExp.Cir3Bytes.size(), LoopExp.Cir3Bytes.size(),
                SbbExp.Cir3Bytes.size(), IncDecCfExp.Cir3Bytes.size(), BswapExp.Cir3Bytes.size(),
                BtImmExp.Cir3Bytes.size(), Div64Exp.Cir3Bytes.size(),
                Cir4ImmCmpExp.Cir3Bytes.size(), Cir4MemDiamondExp.Cir3Bytes.size(), Cir4JrcxzExp.Cir3Bytes.size(),
                static_cast<unsigned long long>(Sc.stats.blocks_executed),
                static_cast<unsigned long long>(Sc.stats.insns_executed),
                static_cast<unsigned long long>(Sc.stats.cir4_blocks_executed),
                static_cast<unsigned long long>(Sc.stats.cir4_insns_executed),
                static_cast<unsigned long long>(Sc.stats.real_fex_cir4_exports),
                static_cast<unsigned long long>(Sc.stats.promoted_entries),
                static_cast<unsigned long long>(Sc.stats.fallback_jit),
                static_cast<unsigned long long>(S.StoreWrites));

    CirCtx->DestroyThread(CirThread);
    CirCtx.reset();
    (void)DataTop;
    munmap(S.CodePage, 4096u);
    munmap(S.StackPage, 4096u);
    munmap(S.DataPage, 4096u);
  }

  // Print CpuStateFrame offsets for V8 verification script
  std::printf("OFFSETS frame=%zu rip=%zu gregs=%zu xmm=%zu extgpr=%zu budget=%zu flags=%zu mxcsr=%zu\n",
              sizeof(FEXCore::Core::CpuStateFrame),
              offsetof(FEXCore::Core::CpuStateFrame, State.rip),
              offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]),
              offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data[0]),
              offsetof(FEXCore::Core::CpuStateFrame, State.GuestExt.ExtGPR[0]),
              offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget),
              offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_NZCV_LOC]),
              offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr));
  return 0;
}
