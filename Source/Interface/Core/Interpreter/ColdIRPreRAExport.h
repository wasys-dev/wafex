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
  // W523 zero-overhead (Prof != nullptr only) Pass 1 op-bucket & decline-site audit.
  uint64_t P1TotalOps = 0u;
  uint64_t P1OpsNoop = 0u;
  uint64_t P1OpsLoadReg = 0u;
  uint64_t P1OpsStoreReg = 0u;
  uint64_t P1OpsLoadCtx = 0u;
  uint64_t P1OpsStoreCtx = 0u;
  uint64_t P1OpsAlu = 0u;
  uint64_t P1OpsMem = 0u;
  uint64_t P1OpsVec = 0u;
  uint64_t P1OpsFlag = 0u;
  uint64_t P1OpsCtrl = 0u;
  uint64_t P1OpsOther = 0u;
  uint64_t P1OverflowUses = 0u;
  uint64_t P1SweepCalls = 0u;
  uint64_t P1PreScanMsChecks = 0u;
  uint64_t P1Cir4Blks = 0u;
  // Last reject site (1=ms_prescan, 2=ms_p1_vec, 3=ms_p1_atomic_cas,
  // 4=ms_p1_pair_push_vnt, 5=ms_cir4_checkst, 6=gt128_blk_loop, 7=gt128_post_live, 8=gt128_blk_ovf).
  uint32_t LastDeclSite = 0u;
  uint32_t LastDeclRawStores = 0u;
  uint32_t LastDeclBlks = 0u;
};

[[nodiscard]] ColdIR2BExportResult ExportPreRAToCIR3(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input);

[[nodiscard]] ColdIR2BExportResult ExportPreRAToCIR3Profiled(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input,
    PreRAExportSplitNs* OutSplit);

} // namespace Wafex::ColdIR
