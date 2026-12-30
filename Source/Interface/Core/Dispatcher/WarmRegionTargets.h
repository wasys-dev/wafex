// SPDX-License-Identifier: MIT
// Read-only, bounded hints for choosing already warm CIR region entries.
// A hint never replaces decoding, page authorization, or byte validation.
#pragma once

#include "WafexCirSidecar.h"

static inline unsigned WafexCirWarmTargets(
    const struct WafexCirSidecar *sc, uint64_t asid, uint64_t pfn, uint64_t pc,
    const uint8_t *snapshot, unsigned length, uint32_t *offsets, unsigned capacity) {
    if (!sc || !sc->enabled || !asid || !pfn || pfn == UINT64_MAX ||
        !snapshot || !length || !offsets || !capacity || !sc->promote_threshold) return 0u;
    if (capacity > 4u) capacity = 4u;
    const uint32_t page_left = 4096u - (uint32_t)(pc & 0xfffULL);
    const uint32_t span = length < page_left ? length : page_left;
    const uint64_t page = pc & ~0xfffULL;
    uint32_t min_hits = sc->promote_threshold / 4u;
    if (!min_hits) min_hits = 1u;
    uint32_t heat[4];
    unsigned count = 0u;
    uint32_t slot = sc->pfn0_heads[wafex_cir_pfn_bucket(pfn)];
    /* A PFN bucket may contain collisions or aliases. Bound even a damaged
     * chain; compare the full key and every byte before admitting a hint. */
    for (unsigned probes = 0u; probes < 96u && slot != WAFEX_CIR_SIDECAR_SLOT_NONE; ++probes) {
        if (slot >= WAFEX_CIR_SIDECAR_CAP) break;
        const struct WafexCirSidecarRecord *r = &sc->records[slot];
        slot = r->pfn0_next;
        if (!r->valid || r->promoted || r->asid != asid || r->pfn0 != pfn ||
            r->has_pfn1 || r->pfn1 != UINT64_MAX || (r->pc & ~0xfffULL) != page ||
            r->pc <= pc || r->pc - pc >= span ||
            r->source_kind != WAFEX_CIR_SRC_REAL_FEX_IR ||
            (r->format != WAFEX_CIR_FMT_CIR3 && r->format != WAFEX_CIR_FMT_CIR4) ||
            !r->has_guest_bytes || !r->guest_len || r->guest_len > WAFEX_CIR_SIDECAR_GUEST_MAX ||
            r->guest_insns == 0u || r->guest_insns > 64u ||
            r->blob_len < WAFEX_CIR_SIDECAR_MIN_BLOB || r->blob_len > WAFEX_CIR_SIDECAR_BLOB_MAX ||
            r->hits < min_hits || r->hits >= sc->promote_threshold) continue;
        const uint32_t offset = (uint32_t)(r->pc - pc);
        if (r->guest_len > span - offset ||
            (sc->pending_promote_valid && sc->pending_promote_pc == r->pc &&
             (!sc->pending_promote_asid || sc->pending_promote_asid == asid)) ||
            (sc->force_jit_retry_valid && sc->force_jit_retry_pc == r->pc &&
             (!sc->force_jit_retry_asid || sc->force_jit_retry_asid == asid))) continue;
        unsigned at = 0u;
        while (at < count && (heat[at] > r->hits ||
               (heat[at] == r->hits && offsets[at] < offset))) ++at;
        if (at >= capacity) continue;
        uint32_t i = 0u;
        for (; i < r->guest_len && snapshot[offset + i] == r->guest_bytes[i]; ++i) {}
        if (i != r->guest_len) continue;
        if (count < capacity) ++count;
        for (unsigned j = count - 1u; j > at; --j) {
            heat[j] = heat[j - 1u];
            offsets[j] = offsets[j - 1u];
        }
        heat[at] = r->hits;
        offsets[at] = offset;
    }
    return count;
}
