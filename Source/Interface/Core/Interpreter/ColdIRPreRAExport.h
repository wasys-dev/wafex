// SPDX-License-Identifier: MIT
#pragma once

#include "ColdIR2BExport.h"

#include <cstdint>
#include <vector>

namespace Wafex::ColdIR {

enum class PreRAPcRelKind : uint8_t {
  EntrypointOffset = 1u,
  InlineEntrypointOffset = 2u,
};

enum class PreRAPcRelField : uint8_t {
  Imm = 1u,
};

struct PreRAPcRelEntry {
  uint16_t RecordIndex = 0;   // Index into emitted CIR3 body Records (0..RecordCount-1)
  uint8_t Width = 0;          // 4 or 8 bytes
  PreRAPcRelKind Kind = PreRAPcRelKind::EntrypointOffset;
  PreRAPcRelField Field = PreRAPcRelField::Imm;
  int64_t EntryOffset = 0;    // Exact signed offset from Input.EntryRIP from FEX IR node
};

// Explicit PC-relative provenance recorded strictly from FEX Pre-RA IR
// (OP_ENTRYPOINTOFFSET / OP_INLINEENTRYPOINTOFFSET). Never guessed by value.
struct PreRAPcRelProvenance {
  bool HeaderFallthroughIsPcRel = false;
  PreRAPcRelKind HeaderFallthroughKind = PreRAPcRelKind::EntrypointOffset;
  int64_t HeaderFallthroughEntryOffset = 0;
  bool HeaderTakenIsPcRel = false;
  PreRAPcRelKind HeaderTakenKind = PreRAPcRelKind::EntrypointOffset;
  int64_t HeaderTakenEntryOffset = 0;
  std::vector<PreRAPcRelEntry> BodyEntries {};
};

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
[[nodiscard]] ColdIR2BExportResult ExportPreRAToCIR3(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input);

// Same as ExportPreRAToCIR3, also populating OutProvenance with exact
// PC-relative metadata derived from FEX IR EntrypointOffset/InlineEntrypointOffset
// nodes. OutProvenance is cleared on entry and left empty on failure.
// Does NOT alter the CIR3 wire ABI.
[[nodiscard]] ColdIR2BExportResult ExportPreRAToCIR3WithProvenance(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input,
    PreRAPcRelProvenance& OutProvenance);

} // namespace Wafex::ColdIR
