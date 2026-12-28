// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/GuestArch.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace FEXCore::IR {
class IRListView;
} // namespace FEXCore::IR

namespace Wafex::GuestIR {

// Adaptive target address mode for emitted Wasm modules.
// Default Mem64Table64 preserves 100% compatibility with existing memory64/table64
// hosts; Mem32Table32 targets memory32/table32 kernels (e.g. vmlinux32.wasm).
enum class WasmAddressMode : uint8_t {
  Mem64Table64 = 0,
  Mem32Table32 = 1,
};

struct IRPassTelemetry {
  uint32_t PreBlockCount {0};
  uint32_t PostBlockCount {0};
  uint32_t PreSubNZCVCount {0};
  uint32_t PostSubNZCVCount {0};
  uint32_t PreAddWithFlagsCount {0};
  uint32_t PostAddWithFlagsCount {0};
  uint32_t PreNZCVSelectCount {0};
  uint32_t PostNZCVSelectCount {0};
  uint32_t PreLoadContextCount {0};
  uint32_t PostLoadContextCount {0};
  uint32_t PreTotalOps {0};
  uint32_t PostTotalOps {0};
  uint32_t PostWasmBitSelectCount {0};
  uint32_t PostWasmExtendALUCount {0};
  uint32_t PostWasmMinMaxCount {0};
  uint32_t PostWasmAbsCount {0};
  uint32_t PostWasmThreeWayCmpCount {0};
  uint32_t PostWasmXorMulCount {0};
  uint32_t PostWasmMaskALUCount {0};
  bool PostRA {false};
  bool ShortCircuitedBeforeRA {false};
  bool PreRAHookInvoked {false};
  bool PreRAHookAccepted {false};
  bool ReusedFrontendIR {false};
  uint32_t FrontendDecodeCount {0};
  uint32_t RARunCount {0};
  uint32_t VerifiedSnapshotReads {0};
  uint32_t VerifiedMarkerCount {0};
};

class ColdFrontendReuseCache;
class ColdProbeFallbackReuseSession;

struct PreRACir3ModeOptions {
  bool Enabled {false};
  bool CodePageWritable {false};
  bool ReadOnlyMemory {false};
  bool HasTrapFlag {false};
};

struct PreRAColdProbeResult {
  bool Accepted {false};
  std::vector<uint8_t> PayloadBytes;
};

using PreRAColdProbeFn = PreRAColdProbeResult (*)(
    const FEXCore::IR::IRListView& PreRAView,
    uint64_t EntryPC,
    uint32_t DecodedBytes,
    void* UserData);

struct GuestIRCompileResult {
  bool Success {false};
  std::string Error;
  FEXCore::GuestArch Arch {FEXCore::GuestArch::Unknown};
  uint64_t EntryPC {0};
  uint32_t DecodedInstructions {0};
  uint32_t DecodedBytes {0};
  std::vector<uint8_t> WasmModuleBytes;
  bool ShortCircuitedBeforeRA {false};
  std::vector<uint8_t> PreRAPayloadBytes;
  std::string PreRARejectReason;
  std::string PreRARejectOpName;
  IRPassTelemetry Telemetry {};
};

struct GuestRegionSpec {
  const uint8_t* Code {nullptr};
  size_t CodeSize {0};
  uint64_t BasePC {0};
  uint64_t EntryPC {0};
  uint32_t MaxInstructions {256};
  bool IsThumb {false};
  bool IsReturnTarget {false};
  std::vector<uint64_t> AllowedReturnTargets {};
  std::vector<uint64_t> AllowedIndirectTargets {};
  std::vector<std::pair<uint32_t, uint64_t>> LiveSpecGPRs {};
};

struct GuestBatchCompileResult {
  bool Success {false};
  std::string Error;
  FEXCore::GuestArch Arch {FEXCore::GuestArch::Unknown};
  uint32_t RegionCount {0};
  uint32_t SkippedRegions {0};
  std::vector<uint32_t> CompiledRegionIndices;
  std::vector<uint32_t> DecodedInstructions;
  std::vector<uint32_t> DecodedBytes;
  std::vector<uint8_t> WasmModuleBytes;
  uint32_t DirectTargetCount {0};
  uint32_t DirectReturnTargetCount {0};
  uint32_t ImportCount {0};
  uint32_t FirstRegionFuncIndex {0};
};

// Unified Guest -> FEXCore::IR -> PassManager (ConfigureWasmPasses + RA) -> CompileWasm64IR compiler.
class GuestIRCompiler {
public:
  GuestIRCompiler();
  ~GuestIRCompiler();

  GuestIRCompiler(const GuestIRCompiler&) = delete;
  GuestIRCompiler& operator=(const GuestIRCompiler&) = delete;

  // Optional default-OFF pre-RA cold-IR probe hook invoked immediately before
  // register allocation on the exact same IREmitter. Returning Accepted=true
  // with non-empty PayloadBytes short-circuits before RA; returning
  // Accepted=false continues straight into RA with zero re-decode.
  void SetPreRAColdProbe(PreRAColdProbeFn Hook, void* UserData = nullptr) noexcept;

  // Opt-in (default OFF) built-in Pre-RA CIR3 export mode using
  // Wafex::ColdIR::ExportPreRAToCIR3 inside the boundary-guarded Pre-RA hook.
  void SetPreRACir3Mode(const PreRACir3ModeOptions& Options) noexcept;

  // Test-only (default OFF): import stub WafexCPUID / WafexSoftFloatCompare on
  // non-snapshot host builds so real-ELF64 profilers compile all 276/276 functions.
  void SetHostStubSysImportsForTest(bool Enable) noexcept;

  // Opt-in (default OFF) ColdFrontendReuseCache attachment for storing verified
  // single-block fallback artifacts on Pre-RA decline (exact-match, one-shot).
  void SetColdFrontendReuseCache(ColdFrontendReuseCache* Cache,
                                 uint64_t SessionId = 1u,
                                 uint64_t CodePageEpoch = 1u,
                                 uint64_t PageAuthFlags = 1u) noexcept;

  // Opt-in (default OFF) ColdProbeFallbackReuseSession attachment (preferred
  // producer/consumer API with explicit stats & anti-masquerade checks).
  void SetColdFrontendReuseSession(ColdProbeFallbackReuseSession* Session,
                                   uint64_t SessionId = 1u,
                                   uint64_t CodePageEpoch = 1u,
                                   uint64_t PageAuthFlags = 1u,
                                   bool EnableExactFrontendCapture = false,
                                   bool EnableDiffPCFrontendReuse = false) noexcept;

  // Z2 W543: Default-OFF opt-in consumer mode that looks up and reuses cached
  // snapshots without running Store()/Record* compression on misses.
  void SetColdFrontendReuseReadOnlyConsumer(bool ReadOnly) noexcept;

  // Z2 W547: Default-OFF opt-in proof allowing leaf-inlined call rel32 entries
  // whose callee bytes lie strictly inside the verified P1/P2 span (Z3 W468).
  void SetColdFrontendReuseInSpanInlinedCall(bool Enable) noexcept;

  GuestIRCompileResult CompileRegion(
      FEXCore::GuestArch Arch,
      const uint8_t* Code,
      size_t CodeSize,
      uint64_t BasePC,
      uint64_t EntryPC,
      uint32_t MaxInstructions = 256,
      bool IsThumb = false,
      uint64_t MemoryPages = 4,
      bool EnableTailChaining = false,
      std::span<const std::pair<uint32_t, uint64_t>> LiveSpecGPRs = {},
      WasmAddressMode AddressMode = WasmAddressMode::Mem64Table64,
      bool HoistFastMemHelpers = false,
      bool ElideStraightlineBudgetCheck = false,
      bool EnableMultiblock = false,
      bool InlineExternalTLB = false,
      bool Compat32 = false);

  GuestBatchCompileResult CompileBatchRegions(
      FEXCore::GuestArch Arch,
      std::span<const GuestRegionSpec> Regions,
      uint64_t MemoryPages = 4,
      bool EnableTailChaining = false,
      bool EnableDirectModuleCalls = false,
      bool StaticAOT = false,
      bool AllowSkipFailed = false);

  GuestBatchCompileResult CompileBatchRegionsExternalMM(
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
      void (*BeforeRegion)(uint64_t EntryPC) = nullptr);

private:
  struct Impl;
  std::unique_ptr<Impl> Impl_;
};

} // namespace Wafex::GuestIR
