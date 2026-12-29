// SPDX-License-Identifier: MIT
#pragma once

#include "ColdIR2BExport.h"

namespace Wafex::ColdIR {

// Export a single-block (or 3-block DirectJcc), Pre-RA FEX SSA IRListView
// directly to CIR3 bytes without running register allocation.
//
// Invariants:
// - Strictly rejects Post-RA IR (IR.PostRA() == true) with "expected_pre_ra_ir".
// - Architectural guest GPRs 0..15 occupy CIR3 slots 0..15 exclusively via
//   explicit OP_LOADREGISTER/OP_LOADCONTEXT and OP_STOREREGISTER/OP_STORECONTEXT.
// - Pre-RA SSA values are allocated strictly into temp slots 16..63 (never
//   aliasing 0..15); overflow fails closed with "temp_slot_overflow".
// - Unsupported ops, multi-block IR (other than 3-block DirectJcc), indirect
//   jumps, and unverified call/ret exits fail closed (Success = false).
struct PreRAExportSplitNs {
  uint64_t SetupResetNs = 0u;
  uint64_t Pass1LowerNs = 0u;
  uint64_t Pass2AliasDceNs = 0u;
  uint64_t Cir4CfgLivenessNs = 0u;
  uint64_t EmitSerializeNs = 0u;
  uint32_t SingleCalls = 0u;
  uint32_t Cir4Calls = 0u;
};

[[nodiscard]] ColdIR2BExportResult ExportPreRAToCIR3(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input);

[[nodiscard]] ColdIR2BExportResult ExportPreRAToCIR3Profiled(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input,
    PreRAExportSplitNs* OutSplit);

} // namespace Wafex::ColdIR
