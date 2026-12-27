// SPDX-License-Identifier: MIT
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Synchronously invalidate all software TLB entries cached by
// ExternalGuestMemory.cpp (both Resolve() and inline FastMem reads/writes).
// Zero OS/libc/STL imports; safe to call from freestanding Wasm hosts on
// flush_tlb_all, flush_tlb_range, set_pgd, mprotect, or munmap.
void WafexFlushExternalMemoryTlb(void);

#ifdef __cplusplus
}
#endif
