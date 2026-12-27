// SPDX-License-Identifier: MIT
#pragma once

// Private wire layout of the frame used by the single-vCPU probe. The compiler
// checks these against FEX's CpuStateFrame before building the executor.
enum {
  SnapshotFrameSize = 4160,
  SnapshotRip = 24,
  SnapshotGpr = 32,
  SnapshotAvxHigh = 192,
  SnapshotXmm = 448,
  SnapshotMxcsr = 972,
  SnapshotGsBase = 992,
  SnapshotFsBase = 1000,
  SnapshotFlags = 1008,
  SnapshotX87Flags = SnapshotFlags + 32,
  SnapshotMM = 1056,
  SnapshotFCW = 1200,
  SnapshotFTW = 1202,
  SnapshotFIP = 1208,
  SnapshotParity = 16,
  SnapshotAux = 20,
  SnapshotFaultFlag = 1808,
  SnapshotFaultSignal = 1809,
  SnapshotFaultVector = 1810,
  SnapshotFaultCode = 1811,
  SnapshotFaultError = 1812,
  SnapshotFaultAddress = 4144,
  SnapshotXcr0 = 4152,
  SnapshotBudget = 4112,
  SnapshotRbx = SnapshotGpr + 3 * 8,
  // Snapshot-only control fields. The FEX frame and FastMem layout stay intact.
  SnapshotAccessPC = SnapshotFrameSize,
  SnapshotCompleted = SnapshotAccessPC + 8,
  SnapshotReadForWrite = SnapshotCompleted + 4,
  SnapshotOwner = SnapshotCompleted + 8,
  SnapshotRmwAddress = SnapshotOwner + 8,
  SnapshotExtendedSize = SnapshotRmwAddress + 8,
  SnapshotTranslationMiss = 0x57465801,
  // Non-faulting post-store Case-B dual-VA SMC redispatch sentinels.
  // Width matches CoreState.h SynchronousFaultData:
  //   si_code  (uint8_t,  offset 1811) = SnapshotSmcSiCode (0x53)
  //   err_code (uint16_t, offset 1812) = SnapshotSmcRedispatch (0x5802)
  // Bit 1 is set so isolated_rmw()'s `err_code |= 2` preserves 0x5802 verbatim.
  SnapshotSmcSiCode = 0x53,
  SnapshotSmcRedispatch = 0x5802,
};
