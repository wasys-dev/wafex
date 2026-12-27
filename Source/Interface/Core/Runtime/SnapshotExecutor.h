// SPDX-License-Identifier: MIT
// Internal ABI for the single-vCPU, single-page snapshot experiment.
#pragma once
#include <stdint.h>

typedef uint64_t (*WafexSnapshotBlock)(uint64_t);

// Only blocks preserving flags, using RBX exclusively to address one known
// operand. The caller must resolve COW immediately before entering the block.
// Failure after entry is terminal because a store may already have committed.
int WafexExecuteSnapshot(WafexSnapshotBlock block, uint64_t pc, uint64_t next_pc,
                         uint64_t gpr[16], uint64_t xmm[16][2], void *operand);
