// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Synchronously invalidate all software TLB entries cached by
// ExternalGuestMemory.cpp (both Resolve() and inline FastMem reads/writes).
// Zero OS/libc/STL imports; safe to call from freestanding Wasm hosts on
// flush_tlb_all, flush_tlb_range, set_pgd, mprotect, or munmap.
void WafexFlushExternalMemoryTlb(void);
void WafexFlushExternalMemoryCache(void* frame);

#ifdef __cplusplus
}

namespace FEXCore::CPU {
// Visit the starting byte address for each page touched by a span. Keeping
// the first address unaligned is intentional: describe_page accepts byte VAs.
template<typename Visitor>
inline bool WafexVisitExternalMTrackSpanPages(uint64_t Address,
                                               uint64_t Length,
                                               Visitor&& Visit) noexcept {
  if (Length == 0u || Address > UINT64_MAX - (Length - 1u)) return false;
  const uint64_t LastPage = (Address + Length - 1u) & ~UINT64_C(4095);
  uint64_t PageAddress = Address;
  for (;;) {
    if (!Visit(PageAddress)) return false;
    if ((PageAddress & ~UINT64_C(4095)) == LastPage) return true;
    PageAddress = (PageAddress & ~UINT64_C(4095)) + UINT64_C(4096);
  }
}
} // namespace FEXCore::CPU
#endif
