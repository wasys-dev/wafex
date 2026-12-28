// SPDX-License-Identifier: MIT
#include "Interface/Core/GuestIRCompiler.h"
#include "Interface/IR/IntrusiveIRList.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
void Require(bool Cond, const char* Msg, int Line) {
  if (!Cond) {
    std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, Line, Msg);
    std::exit(1);
  }
}
#define CHECK(cond) Require((cond), #cond, __LINE__)

struct ProbeState {
  bool ShouldAccept {false};
  bool SawPreRA {false};
  bool SawPostRA {false};
  uint64_t LastEntryPC {0};
  uint32_t LastDecodedBytes {0};
  uint32_t Calls {0};
};

Wafex::GuestIR::PreRAColdProbeResult TestProbe(
    const FEXCore::IR::IRListView& PreRAView,
    uint64_t EntryPC,
    uint32_t DecodedBytes,
    void* UserData) {
  auto* State = static_cast<ProbeState*>(UserData);
  ++State->Calls;
  State->LastEntryPC = EntryPC;
  State->LastDecodedBytes = DecodedBytes;
  if (PreRAView.PostRA()) {
    State->SawPostRA = true;
    return {false, {}};
  }
  State->SawPreRA = true;
  if (State->ShouldAccept) {
    return {true, {0x43u, 0x49u, 0x52u, 0x33u}};
  }
  return {false, {}};
}
} // namespace

int main() {
  using Wafex::GuestIR::GuestIRCompiler;

  // x86_64: mov rax, rdi; add rax, rsi; ret
  static constexpr uint8_t kCode[] = {0x48u, 0x89u, 0xf8u, 0x48u, 0x01u, 0xf0u, 0xc3u};
  static constexpr uint64_t kEntryPC = 0x50000000ULL;

  GuestIRCompiler Compiler;

  // Case 1: Default-OFF baseline (no pre-RA hook installed).
  const auto Baseline = Compiler.CompileRegion(
      FEXCore::GuestArch::X86_64, kCode, sizeof(kCode), kEntryPC, kEntryPC, 16u);
  CHECK(Baseline.Success);
  CHECK(!Baseline.ShortCircuitedBeforeRA);
  CHECK(!Baseline.Telemetry.ShortCircuitedBeforeRA);
  CHECK(!Baseline.Telemetry.PreRAHookInvoked);
  CHECK(!Baseline.Telemetry.PreRAHookAccepted);
  CHECK(Baseline.Telemetry.FrontendDecodeCount == 1u);
  CHECK(Baseline.Telemetry.RARunCount == 1u);
  CHECK(Baseline.Telemetry.PostRA);
  CHECK(!Baseline.WasmModuleBytes.empty());
  CHECK(Baseline.PreRAPayloadBytes.empty());

  // Case 2: Pre-RA hook hit -> short-circuits cleanly before RA (RARunCount == 0).
  ProbeState AcceptState {};
  AcceptState.ShouldAccept = true;
  Compiler.SetPreRAColdProbe(TestProbe, &AcceptState);
  const auto Hit = Compiler.CompileRegion(
      FEXCore::GuestArch::X86_64, kCode, sizeof(kCode), kEntryPC, kEntryPC, 16u);
  CHECK(Hit.Success);
  CHECK(AcceptState.Calls == 1u);
  CHECK(AcceptState.SawPreRA);
  CHECK(!AcceptState.SawPostRA);
  CHECK(AcceptState.LastEntryPC == kEntryPC);
  CHECK(AcceptState.LastDecodedBytes == sizeof(kCode));
  CHECK(Hit.ShortCircuitedBeforeRA);
  CHECK(Hit.Telemetry.ShortCircuitedBeforeRA);
  CHECK(Hit.Telemetry.PreRAHookInvoked);
  CHECK(Hit.Telemetry.PreRAHookAccepted);
  CHECK(Hit.Telemetry.FrontendDecodeCount == 1u);
  CHECK(Hit.Telemetry.RARunCount == 0u);
  CHECK(!Hit.Telemetry.PostRA);
  CHECK(Hit.DecodedInstructions == Baseline.DecodedInstructions);
  CHECK(Hit.DecodedBytes == Baseline.DecodedBytes);
  CHECK(Hit.DecodedBytes == sizeof(kCode));
  CHECK(Hit.WasmModuleBytes.empty());
  CHECK(Hit.PreRAPayloadBytes == (std::vector<uint8_t>{0x43u, 0x49u, 0x52u, 0x33u}));

  // Case 3: Pre-RA hook decline -> continues straight into RA on the SAME IR
  // with zero second decode and produces bit-for-bit identical Wasm bytes.
  ProbeState DeclineState {};
  DeclineState.ShouldAccept = false;
  Compiler.SetPreRAColdProbe(TestProbe, &DeclineState);
  const auto Decline = Compiler.CompileRegion(
      FEXCore::GuestArch::X86_64, kCode, sizeof(kCode), kEntryPC, kEntryPC, 16u);
  CHECK(Decline.Success);
  CHECK(DeclineState.Calls == 1u);
  CHECK(DeclineState.SawPreRA);
  CHECK(!DeclineState.SawPostRA);
  CHECK(DeclineState.LastEntryPC == kEntryPC);
  CHECK(DeclineState.LastDecodedBytes == sizeof(kCode));
  CHECK(!Decline.ShortCircuitedBeforeRA);
  CHECK(!Decline.Telemetry.ShortCircuitedBeforeRA);
  CHECK(Decline.Telemetry.PreRAHookInvoked);
  CHECK(!Decline.Telemetry.PreRAHookAccepted);
  CHECK(Decline.Telemetry.FrontendDecodeCount == 1u);
  CHECK(Decline.Telemetry.RARunCount == 1u);
  CHECK(Decline.Telemetry.PostRA);
  CHECK(Decline.PreRAPayloadBytes.empty());
  CHECK(Decline.WasmModuleBytes == Baseline.WasmModuleBytes);

  // Case 4: Clearing hook restores default-OFF behavior cleanly (RAII hygiene).
  Compiler.SetPreRAColdProbe(nullptr, nullptr);
  const auto AfterClear = Compiler.CompileRegion(
      FEXCore::GuestArch::X86_64, kCode, sizeof(kCode), kEntryPC, kEntryPC, 16u);
  CHECK(AfterClear.Success);
  CHECK(!AfterClear.ShortCircuitedBeforeRA);
  CHECK(!AfterClear.Telemetry.PreRAHookInvoked);
  CHECK(AfterClear.Telemetry.FrontendDecodeCount == 1u);
  CHECK(AfterClear.Telemetry.RARunCount == 1u);
  CHECK(AfterClear.Telemetry.PostRA);
  CHECK(AfterClear.WasmModuleBytes == Baseline.WasmModuleBytes);

  // Case 5: Cross-page instruction crossing 0x50002000 (both pages mapped so the
  // host decoder runs cleanly without SIGSEGV). Must fail closed before invoking
  // or accepting the pre-RA short-circuit hook.
  static constexpr uint8_t kPageTailCode[] = {
      0x48u, 0x89u, 0xf8u,                         // mov rax, rdi (0x50001ff9..0x50001ffc)
      0x48u, 0x01u, 0xf0u,                         // add rax, rsi (0x50001ffc..0x50001fff)
      0x48u, 0xb8u, 0x78u, 0x56u, 0x34u, 0x12u,    // movabs rax, 0x12345678 (crosses 0x50002000)
      0x00u, 0x00u, 0x00u, 0x00u,
      0xc3u,                                       // ret (0x50002009)
  };
  static constexpr uint64_t kPageTailPC = 0x50001ff9ULL;
  ProbeState PageTailState {};
  PageTailState.ShouldAccept = true;
  Compiler.SetPreRAColdProbe(TestProbe, &PageTailState);
  const auto PageTail = Compiler.CompileRegion(
      FEXCore::GuestArch::X86_64, kPageTailCode, sizeof(kPageTailCode), kPageTailPC, kPageTailPC, 16u);
  CHECK(PageTail.Success);
  CHECK(!PageTail.ShortCircuitedBeforeRA);
  CHECK(!PageTail.Telemetry.ShortCircuitedBeforeRA);
  CHECK(!PageTail.Telemetry.PreRAHookInvoked);
  CHECK(!PageTail.Telemetry.PreRAHookAccepted);
  CHECK(PageTailState.Calls == 0u);
  CHECK(PageTail.Telemetry.RARunCount == 1u);
  CHECK(PageTail.Telemetry.FrontendDecodeCount == 1u);
  CHECK(PageTail.Telemetry.PostRA);
  CHECK(PageTail.PreRAPayloadBytes.empty());

  // Case 6: Mid-page truncated instruction / unproven span exceeding CodeSize.
  // Must fail closed before invoking the pre-RA short-circuit hook.
  static constexpr uint8_t kPartialCode[] = {
      0x48u, 0x89u, 0xf8u, // mov rax, rdi (3B complete prefix)
      0x48u, 0xb8u,        // truncated movabs rax, imm64 (2B; full decode spans 13B > CodeSize=5)
  };
  static constexpr uint64_t kPartialPC = 0x50004000ULL;
  ProbeState PartialState {};
  PartialState.ShouldAccept = true;
  Compiler.SetPreRAColdProbe(TestProbe, &PartialState);
  const auto Partial = Compiler.CompileRegion(
      FEXCore::GuestArch::X86_64, kPartialCode, sizeof(kPartialCode), kPartialPC, kPartialPC, 16u);
  CHECK(!Partial.ShortCircuitedBeforeRA);
  CHECK(!Partial.Telemetry.ShortCircuitedBeforeRA);
  CHECK(!Partial.Telemetry.PreRAHookInvoked);
  CHECK(!Partial.Telemetry.PreRAHookAccepted);
  CHECK(PartialState.Calls == 0u);
  CHECK(Partial.PreRAPayloadBytes.empty());
  if (Partial.Success) {
    CHECK(Partial.Telemetry.PostRA);
  }

  Compiler.SetPreRAColdProbe(nullptr, nullptr);
  std::puts("PASS [Z2_W485_PRERA_STAGE_SPLIT] cases=6");
  return 0;
}
