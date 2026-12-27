// SPDX-License-Identifier: MIT
#include "SnapshotExecutor.h"

// The layout is checked at compile time by the matching snapshot compiler.
// The scratch area is private to this non-reentrant, single-CPU executor.
#include "SnapshotFrame.h"
static _Alignas(64) unsigned char frame[SnapshotFrameSize];

int WafexExecuteSnapshot(WafexSnapshotBlock block, uint64_t pc, uint64_t next_pc,
                         uint64_t gpr[16], uint64_t xmm[16][2], void *operand) {
    if (!operand || !block) return 0;
    const uint64_t binding = (uintptr_t)operand;
    uint32_t budget = 1;
    __builtin_memset(frame, 0, sizeof frame);
    __builtin_memcpy(frame + SnapshotRip, &pc, 8);
    __builtin_memcpy(frame + SnapshotGpr, gpr, 16 * 8);
    __builtin_memcpy(frame + SnapshotRbx, &binding, 8);
    __builtin_memcpy(frame + SnapshotXmm, xmm, 16 * 16);
    __builtin_memcpy(frame + SnapshotBudget, &budget, 4);
    uint64_t reason = block((uintptr_t)frame);
    uint64_t rip, rbx;
    __builtin_memcpy(&rip, frame + SnapshotRip, 8);
    __builtin_memcpy(&rbx, frame + SnapshotRbx, 8);
    __builtin_memcpy(&budget, frame + SnapshotBudget, 4);
    if (reason || rip != next_pc || budget || rbx != binding) return 0;
    __builtin_memcpy(frame + SnapshotRbx, &gpr[3], 8);
    __builtin_memcpy(gpr, frame + SnapshotGpr, 16 * 8);
    __builtin_memcpy(xmm, frame + SnapshotXmm, 16 * 16);
    return 1;
}
