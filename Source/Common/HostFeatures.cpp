// SPDX-License-Identifier: MIT
#include "Common/HostFeatures.h"
#ifdef ARCHITECTURE_wasm64
#include <FEXCore/Config/Config.h>
#endif

namespace FEX {

#ifdef ARCHITECTURE_wasm64
namespace {
class CPUFeaturesFromWasm final : public FEX::CPUFeatures {
public:
  CPUFeaturesFromWasm() {
    // WebAssembly does not expose ARM system registers. In particular, the
    // all-zero default register values must not be passed through
    // FillFeatureFlags(), where several ARM fields interpret zero as present.
    // DCZVA is unavailable through the WebAssembly guest interface.
    DCZID.SetReg(0b1'0000);
  }
};
} // namespace

FEX::CPUFeatures GetCPUFeaturesFromWasm() {
  return CPUFeaturesFromWasm {};
}
#endif

void ApplyWasmHostFeatures(FEXCore::HostFeatures& HostFeatures) {
  HostFeatures.SupportsVectorBitMask = true;
#ifdef ARCHITECTURE_wasm64
  FEX_CONFIG_OPT(SMCChecks, SMCCHECKS);
  // Under default CONFIG_SMC_MTRACK, WasmGuestAddressSpace write-protects
  // compiled writable code pages (software MTRACK) so we avoid emitting
  // per-instruction WafexValidateCodeBytes checks. Keep byte validation
  // enabled only when CONFIG_SMC_FULL is explicitly requested (Linux builds
  // never activate ARM64EC MonoDetected backpatcher blocks).
  HostFeatures.SupportsCodeByteValidation = (SMCChecks() == FEXCore::Config::CONFIG_SMC_FULL);
#else
  HostFeatures.SupportsCodeByteValidation = true;
#endif
  HostFeatures.SupportsX86FloatToGPR = true;
  HostFeatures.SupportsWasmSplitVEX = true;
  HostFeatures.SupportsWasmAddr32Rep = true;
  HostFeatures.RequiresGuestInstructionMarkers = true;
  HostFeatures.HasVirtualMXCSR = true;
  HostFeatures.PreferVectorSignSelect = true;
  HostFeatures.SupportsVectorByteDot = true;
  HostFeatures.SupportsBMI1 = true;
  HostFeatures.SupportsBMI2 = true;
  // Keep ARM-specific instruction flags conservative. Portable IR lowering
  // capabilities are enabled explicitly below, including AES using Wasm SIMD.
  HostFeatures.SupportsAES = true;
  // CRC32 and the portable SSE4.2 string-comparison path are implemented by
  // Wasm lowering, without requiring a native host CRC instruction.
  HostFeatures.SupportsCRC = true;
  // Wasm lowers CLZERO through the checked guest-memory store helpers.
  HostFeatures.SupportsCLZERO = true;
  HostFeatures.SupportsAtomics = false;
  HostFeatures.SupportsRCPC = false;
  HostFeatures.SupportsTSOImm9 = false;
  HostFeatures.SupportsRAND = false;
#if defined(WAFEX_EXPERIMENTAL_AVX) && WAFEX_EXPERIMENTAL_AVX
  // This opt-in only makes the existing split AVX lowering reachable for
  // focused experiments. It does not imply complete AVX instruction support.
  HostFeatures.SupportsAVXInst = true;
#else
  HostFeatures.SupportsAVXInst = false;
#endif
  HostFeatures.ProcessFeatures.SupportsSVE128 = false;
  HostFeatures.ProcessFeatures.SupportsSVE256 = false;
  HostFeatures.SupportsSHA = true;
  // This capability selects x86 carryless multiplication. The Wasm backend
  // implements its complete 128-bit result with portable integer operations.
  HostFeatures.SupportsPMULL_128Bit = true;
  HostFeatures.SupportsCSSC = false;
  HostFeatures.SupportsFCMA = false;
  HostFeatures.SupportsFlagM = true;
  HostFeatures.SupportsFlagM2 = false;
  HostFeatures.SupportsRPRES = false;
  HostFeatures.SupportsAES256 = false;
  HostFeatures.SupportsSVEBitPerm = false;
  HostFeatures.SupportsFRINTTS = false;
  HostFeatures.SupportsECV = false;
  HostFeatures.SupportsWFXT = false;
  HostFeatures.Supports3DNow = false;
  HostFeatures.SupportsSSE4a = false;
  HostFeatures.SupportsMOPS = false;
  HostFeatures.SupportsI8MM = false;
  HostFeatures.SupportsDotProd = false;
  HostFeatures.PreferZVAForVZero = false;
  HostFeatures.SupportsAFP = false;
  HostFeatures.SupportsFloatExceptions = false;
}

} // namespace FEX
