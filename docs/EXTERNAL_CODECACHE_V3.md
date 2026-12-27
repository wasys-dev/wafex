# ExternalCodeCache v3 Wiring Reference (`wafex-v1.8-external+`)

MIT-licensed minimal reference uniting `wafex`'s freestanding objects (`dispatch.o`, `codecache.o`, `memory.o`) with `kwfex`'s thin glue (`kwfex_glue.h` + optional Track B `abi10_mm_glue.h`).

## Packaged Artifacts (`runtime/wafex-v1.8-external/`)

- `codecache.o` — zero-heap, zero-STL, 16,384-entry freestanding `WafexExtCache` (0 OS/libc undefined symbols).
- `dispatch.o` — `ExternalDispatchBridge.h` **v3** `WafexDispatchPersistent` / `WafexPersistentDispatchReleaseAll`.
- `memory.o` — `WafexBindExternalMemory` / `WafexFlushExternalMemoryCache`.
- `MANIFEST.json` — exact provenance (`wafex_int_commit`, `hooks_version: 3`, SHA-256 digests).

## Ownership Boundary

- **`wafex` (MIT)**: owns ALL CodeCache lookup, reuse, eviction, epoch ordering, and invalidation policy (`WafexExtCache*`).
- **`kwfex` (thin glue)**: owns ONLY page grant resolution, H3 event draining, Wasm table slot install/release (`SLOT_OK == 0`), and `WafexFlushExternalMemoryCache` / `WafexExtCacheInvalidatePhysRange` forwarding.

## Minimal C11 Call Sequence (Verified with `clang-22 --target=wasm64-unknown-unknown -fsyntax-only -Wall -Wextra -Werror`)

```c
// SPDX-License-Identifier: MIT
#include "ExternalCodeCacheFreestanding.h"
#include "ExternalDispatchBridge.h"
#include "SnapshotDispatch.h"
#include "abi10_mm_glue.h"
#include "kwfex_glue.h"

static uint32_t abi10_phys_invalidate_adapter(void *user_data,
                                              uint64_t phys_pfn_start,
                                              uint64_t phys_pfn_end) {
  return WafexExtCacheInvalidatePhysRange(
      (struct WafexExtCache *)user_data, phys_pfn_start, phys_pfn_end);
}

static int install_adapter(void *user_data, const uint8_t *wasm_bytes,
                           uint32_t wasm_len, uint64_t *out_handle,
                           uint64_t *out_table_slot,
                           WafexSnapshotBlock *out_fn) {
  (void)user_data;
  return kwfex_glue_install_module(wasm_bytes, (uint64_t)wasm_len, out_handle,
                                   out_fn, out_table_slot) == SLOT_OK;
}

void wafex_wire_v3_example(struct WafexExtCache *cache,
                           struct WafexPersistentDispatchHooks *hooks,
                           const struct WafexExtCacheGlue *glue) {
  WafexExtCacheInit(cache, glue);
  WafexExtCacheSetEnabled(cache, 1u);
  (void)WafexExtCacheBindDispatchBridge(cache, hooks);
  // Track B ABI 10: invalidate all VA aliases and ASIDs for written PFNs.
  kwfex_abi10_set_phys_invalidate_hook(abi10_phys_invalidate_adapter, cache);
  (void)install_adapter;
}
```

## Key Invariants

1. **Evict before install**: `WafexExtCacheInstallBlock` retires duplicates and evicts when `active >= WAFEX_EXT_CACHE_CAP` before calling `glue.install_module`, preventing `SLOT_FULL` on exact-sized pools (`KWFEX_SLOT_POOL == 16384`).
2. **Multi-VA / cross-AS physical invalidation**: `kwfex_abi10_code_written` calls `WafexExtCacheInvalidatePhysRange(cache, pfn_start, pfn_end)` (and `WafexExtCacheInvKernelWrite` events with `phys_pfn != 0` match stored `phys_pfn[0..1]` across all VAs and ASIDs). Physical PFNs are never compared against `va_start`/`va_end`.
3. **Teardown**: Call `WafexPersistentDispatchReleaseAll(&hooks)` on shutdown/reset and assert `cache->active == 0` and `installed == released`.
4. **Verification**: `node test/wafex-package-smoke.mjs --pkg <WAFEX_PKG> --require-v3`.
