#include <FEXCore/Utils/LogManager.h>
// SPDX-License-Identifier: MIT
// Single-vCPU Linux page provider for the ordinary wafex memory helper ABI.
#include "ExternalGuestMemory.h"
#include "GuestMemory.h"
#include "GuestAtomic.h"
#include "GuestMemoryCache.h"
#include "SnapshotFrame.h"
#include "Dispatcher/SnapshotDispatch.h"
#include <wafex/WafexExternalMMMTrack.h>
#include <FEXCore/Core/CoreState.h>

namespace {
using namespace FEXCore::CPU;
using Frame = FEXCore::Core::CpuStateFrame;
static_assert(sizeof(Frame) == SnapshotFrameSize && sizeof(uintptr_t) == 8);
constinit WasmMemoryPageCache Cache {};
uint64_t EpochShifted {}; // Pre-shifted (uint64_t{epoch} << 32), C1 W129.
uint32_t ExternalMMMTrackEnabled {};
uint32_t ExternalMMMTrackCodegenStarted {};

extern "C" int32_t kwfex_code_describe_page_v1(
    void*, uint64_t, WafexExternalMMPageDescV1*) __attribute__((weak));
extern "C" WafexExternalMMGuardResultV1 kwfex_code_write_begin_v1(
    void*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint32_t,
    uint32_t, uint64_t*) __attribute__((weak));
extern "C" WafexExternalMMGuardResultV1 kwfex_code_write_commit_v1(
    void*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint32_t,
    uint32_t) __attribute__((weak));

struct MTrackWriteTransaction {
  WafexExternalMMPageDescV1 page {};
  uint64_t token {};
  uint64_t va {};
  uint32_t access_kind {};
  uint32_t active {};
};

template<typename T>
inline __attribute__((always_inline)) T Control(Frame* F, unsigned Offset);

int BeginMTrackWrite(Frame* F, uint64_t Address, uint32_t Width,
                     uint32_t AccessKind,
                     MTrackWriteTransaction* Transaction) noexcept {
  if (Transaction) *Transaction = {};
  if (!ExternalMMMTrackEnabled) return 0;
  if (!Transaction || kwfex_code_describe_page_v1 == nullptr ||
      kwfex_code_write_begin_v1 == nullptr ||
      kwfex_code_write_commit_v1 == nullptr) {
    return -1;
  }
  if (AccessKind == WAFEX_MTRACK_ACCESS_INVALID) return -1;
  if (Width == 0u || Address > UINT64_MAX - (uint64_t)Width + 1u) return -1;
  const uint64_t LastAddress = Address + (uint64_t)Width - 1u;
  const uint64_t FirstPage = Address & ~WasmMemoryPageMask;
  const uint64_t LastPage = LastAddress & ~WasmMemoryPageMask;
  const bool CrossesPage = FirstPage != LastPage;
  for (uint32_t Attempt = 0u; Attempt < 4u; ++Attempt) {
    WafexExternalMMPageDescV1 FirstDescriptor {};
    uint32_t HasFirstDescriptor = 0u;
    uint32_t HasGuard = 0u;
    uint32_t HasUnknownPage = 0u;
    bool RetryDescribe = false;
    const bool SpanVisited = WafexVisitExternalMTrackSpanPages(
        Address, Width, [&](uint64_t PageAddress) noexcept {
      WafexExternalMMPageDescV1 Page {};
      const int Described = kwfex_code_describe_page_v1(F, PageAddress, &Page);
      if (Described < 0) {
        RetryDescribe = true;
      } else if (Described == 0) {
        HasUnknownPage = 1u;
      } else {
        if (Page.va_page != (PageAddress & ~WasmMemoryPageMask) ||
            Page.phys_pfn == 0 || Page.phys_pfn == UINT64_MAX ||
            Page.reserved != 0 ||
            (Page.flags & ~(WAFEX_MTRACK_PAGE_CODE_GUARD |
                            WAFEX_MTRACK_PAGE_WRITE_PENDING)) != 0) {
          return false;
        }
        if (HasFirstDescriptor == 0u) {
          FirstDescriptor = Page;
          HasFirstDescriptor = 1u;
        } else if (Page.asid != FirstDescriptor.asid) {
          return false;
        }
        if (Page.flags & (WAFEX_MTRACK_PAGE_CODE_GUARD |
                          WAFEX_MTRACK_PAGE_WRITE_PENDING))
          HasGuard = 1u;
      }
      return true;
    });
    if (!SpanVisited) return -1;
    if (RetryDescribe) {
      WafexFlushExternalMemoryCache(F);
      continue;
    }
    if (HasGuard == 0u) return 0;
    // The ABI's write_begin span starts at the actual store VA. If an earlier
    // page cannot be described, the callback cannot safely identify the span.
    if (HasFirstDescriptor == 0u || HasUnknownPage != 0u) return -1;

    uint64_t Token = 0u;
    const auto Result = kwfex_code_write_begin_v1(
        F, FirstDescriptor.asid, Address, FirstDescriptor.phys_pfn,
        FirstDescriptor.mapping_gen, FirstDescriptor.content_gen, Width,
        AccessKind, &Token);
    if (Result == WAFEX_MTRACK_GUARD_TRANSIENT) {
      // The transition has retired prior writable grants before it returns;
      // clear Wafex's software translation cache in the same barrier.
      WafexFlushExternalMemoryCache(F);
      return 0;
    }
    if (Result == WAFEX_MTRACK_GUARD_RETRY_ONCE && Token != 0u) {
      if (CrossesPage || Transaction->active != 0u) {
        (void)kwfex_code_write_commit_v1(
            F, Token, FirstDescriptor.asid, Address,
            FirstDescriptor.phys_pfn, FirstDescriptor.mapping_gen, 0u,
            AccessKind);
        WafexFlushExternalMemoryCache(F);
        return -1;
      }
      Transaction->page = FirstDescriptor;
      Transaction->token = Token;
      Transaction->va = Address;
      Transaction->access_kind = AccessKind;
      Transaction->active = 1u;
      WafexFlushExternalMemoryCache(F);
      return 1;
    }
    if (Result != WAFEX_MTRACK_GUARD_REJECT) return -1;
    // Mapping/content changed between describe and begin. Refresh the full
    // span and retry before the first guest byte can be modified.
    WafexFlushExternalMemoryCache(F);
  }
  return -1;
}

void RejectMTrackWrite(Frame* F, uint64_t Address) noexcept {
  auto* Run = Control<WafexRun*>(F, SnapshotOwner);
  if (Run) {
    Run->fault_access = WafexWrite;
    Run->fault_present = 1u;
    Run->fault_address = Address;
  }
  auto& Fault = F->SynchronousFaultData;
  Fault = {};
  Fault.FaultToTopAndGeneratedException = true;
  Fault.TrapNo = 14;
  Fault.err_code = 6;
  F->WasmMemoryFaultAddress = Address;
}

void ArmMTrackPostStore(Frame* F, uint64_t Address) noexcept {
  auto& Fault = F->SynchronousFaultData;
  Fault = {};
  Fault.FaultToTopAndGeneratedException = true;
  Fault.Signal = 0;
  Fault.TrapNo = 0;
  Fault.si_code = SnapshotSmcSiCode;
  Fault.err_code = SnapshotSmcRedispatch;
  F->WasmMemoryFaultAddress = Address;
}

void FinishMTrackWrite(Frame* F, MTrackWriteTransaction* Transaction,
                       uint32_t WrittenLength) noexcept {
  if (!Transaction || Transaction->active == 0u) return;
  const auto Result = kwfex_code_write_commit_v1(
      F, Transaction->token, Transaction->page.asid, Transaction->va,
      Transaction->page.phys_pfn, Transaction->page.mapping_gen,
      WrittenLength, Transaction->access_kind);
  Transaction->active = 0u;
  WafexFlushExternalMemoryCache(F);
  if (WrittenLength != 0u) {
    (void)Result;
    ArmMTrackPostStore(F, Transaction->va);
  }
}

int PrepareMTrackBulkWrite(Frame* F, uint64_t Address,
                           uint64_t TotalBytes) noexcept {
  if (!ExternalMMMTrackEnabled || TotalBytes == 0u) return 0;
  if (kwfex_code_describe_page_v1 == nullptr ||
      kwfex_code_write_begin_v1 == nullptr ||
      kwfex_code_write_commit_v1 == nullptr) {
    return -1;
  }
  if (Address > UINT64_MAX - (TotalBytes - 1u)) return -1;
  for (uint32_t Attempt = 0u; Attempt < 4u; ++Attempt) {
    WafexExternalMMPageDescV1 FirstDescriptor {};
    uint32_t HasFirstDescriptor = 0u;
    uint32_t HasGuard = 0u;
    uint32_t HasUnknownPage = 0u;
    bool RetryDescribe = false;
    const bool SpanVisited = WafexVisitExternalMTrackSpanPages(
        Address, TotalBytes, [&](uint64_t PageAddress) noexcept {
      WafexExternalMMPageDescV1 Page {};
      const int Described = kwfex_code_describe_page_v1(F, PageAddress, &Page);
      if (Described < 0) {
        RetryDescribe = true;
      } else if (Described == 0) {
        HasUnknownPage = 1u;
      } else {
        if (Page.va_page != (PageAddress & ~WasmMemoryPageMask) ||
            Page.phys_pfn == 0 || Page.phys_pfn == UINT64_MAX ||
            Page.reserved != 0 ||
            (Page.flags & ~(WAFEX_MTRACK_PAGE_CODE_GUARD |
                            WAFEX_MTRACK_PAGE_WRITE_PENDING)) != 0) {
          return false;
        }
        if (HasFirstDescriptor == 0u) {
          FirstDescriptor = Page;
          HasFirstDescriptor = 1u;
        } else if (Page.asid != FirstDescriptor.asid) {
          return false;
        }
        if (Page.flags & (WAFEX_MTRACK_PAGE_CODE_GUARD |
                          WAFEX_MTRACK_PAGE_WRITE_PENDING))
          HasGuard = 1u;
      }
      return true;
    });
    if (!SpanVisited) return -1;
    if (RetryDescribe) {
      WafexFlushExternalMemoryCache(F);
      continue;
    }
    if (HasGuard == 0u) return 0;
    if (HasFirstDescriptor == 0u || HasUnknownPage != 0u ||
        TotalBytes > UINT32_MAX) return -1;

    uint64_t Token = 0u;
    const auto Result = kwfex_code_write_begin_v1(
        F, FirstDescriptor.asid, Address, FirstDescriptor.phys_pfn,
        FirstDescriptor.mapping_gen, FirstDescriptor.content_gen,
        static_cast<uint32_t>(TotalBytes), WAFEX_MTRACK_ACCESS_MEMOP, &Token);
    if (Result == WAFEX_MTRACK_GUARD_TRANSIENT) {
      WafexFlushExternalMemoryCache(F);
      return 0;
    }
    if (Result == WAFEX_MTRACK_GUARD_RETRY_ONCE && Token != 0u) {
      // Bulk helpers cannot honor a one-store token. Cancel before any
      // destination byte changes and keep the request stopped.
      (void)kwfex_code_write_commit_v1(
          F, Token, FirstDescriptor.asid, Address, FirstDescriptor.phys_pfn,
          FirstDescriptor.mapping_gen, 0u, WAFEX_MTRACK_ACCESS_MEMOP);
      WafexFlushExternalMemoryCache(F);
      return -1;
    }
    if (Result != WAFEX_MTRACK_GUARD_REJECT) return -1;
    WafexFlushExternalMemoryCache(F);
  }
  return -1;
}

template<typename T>
inline __attribute__((always_inline)) T Control(Frame* F, unsigned Offset) {
  T Result;
  __builtin_memcpy(&Result, reinterpret_cast<uint8_t*>(F) + Offset, sizeof(T));
  return Result;
}

template<uint32_t NeedPerm>
inline __attribute__((always_inline)) bool LookupPageEntryHit(uint64_t Address, uint8_t*& OutHost) {
  const uint64_t Ep = EpochShifted;
  if (__builtin_expect(Ep == 0, 0)) {
    return false;
  }
  const uint64_t Page = Address & ~WasmMemoryPageMask;
  const auto& E = Cache.Entries[WasmMemoryPageCache::Index(Page)];
  // Little-endian layout: Perms (+16) and EntryEpoch (+20) form one u64 word
  // (matches IRCompiler.cpp:3081). Epoch != 0 && E.EntryEpoch == Epoch already
  // guarantees E.GuestPage != 0 and E.HostPage != 0 because Resolve() rejects
  // null Host and never caches GuestPage == 0, and Clear() zeroes EntryEpoch.
  static_assert(offsetof(WasmMemoryPageCacheEntry, EntryEpoch) ==
                offsetof(WasmMemoryPageCacheEntry, Perms) + sizeof(uint32_t));
  uint64_t PermEpoch = 0;
  __builtin_memcpy(&PermEpoch, &E.Perms, sizeof(PermEpoch));
  const uint64_t Want = Ep | NeedPerm;
  if (__builtin_expect((PermEpoch & (0xffffffff00000000ULL | NeedPerm)) == Want &&
                           E.GuestPage == Page,
                       1)) {
    OutHost = reinterpret_cast<uint8_t*>(E.HostPage) + (Address & WasmMemoryPageMask);
    return true;
  }
  return false;
}

template<bool Write>
inline __attribute__((always_inline)) bool FastSamePageHit(uint64_t Address, uint32_t Width, uint8_t*& OutHost) {
  if (__builtin_expect(static_cast<uint32_t>(Address & WasmMemoryPageMask) >
                           WasmMemoryPageSize - Width,
                       0)) {
    return false;
  }
  return LookupPageEntryHit<Write ? 2u : 1u>(Address, OutHost);
}

// Calls never enter Linux or yield. On a missing translation the dispatcher
// will return the precise fault, dropping all page grants on Linux re-entry.
template<bool Write, bool ReadWrite, bool ArmSmc = Write>
uint8_t* Resolve(Frame* F, uint64_t Address) {
  constexpr uint32_t NeedPerm = ReadWrite ? 3u : Write ? 2u : 1u;
  const uint64_t Page = Address & ~WasmMemoryPageMask;
  uint8_t* Hit = nullptr;
  if (LookupPageEntryHit<NeedPerm>(Address, Hit)) {
    return Hit;
  }
  auto* Run = Control<WafexRun*>(F, SnapshotOwner);
  auto Kind = ReadWrite ? WafexReadWrite : Write ? WafexWrite : WafexRead;
  bool GuardedReadForWrite = false;
  if constexpr (ReadWrite && !ArmSmc) {
    if (ExternalMMMTrackEnabled != 0u &&
        kwfex_code_describe_page_v1 != nullptr) {
      WafexExternalMMPageDescV1 MTrackPage {};
      if (kwfex_code_describe_page_v1(F, Address, &MTrackPage) > 0 &&
          (MTrackPage.flags & WAFEX_MTRACK_PAGE_CODE_GUARD) != 0u &&
          (MTrackPage.flags & WAFEX_MTRACK_PAGE_WRITE_PENDING) == 0u) {
        // RMW's read half may observe a guarded page, but it cannot retain a
        // read+write grant. The later store helper enters write_begin first.
        Kind = WafexRead;
        GuardedReadForWrite = true;
      }
    }
  }
  const auto Grant = Run->resolve(Run->opaque, Address, Kind,
      Control<uint64_t>(F, SnapshotAccessPC), Control<uint32_t>(F, SnapshotCompleted));
  auto* Host = static_cast<uint8_t*>(Grant.base);
  if (!Host) {
    Run->fault_access = Kind;
    Run->fault_present = Grant.present;
    auto& Fault = F->SynchronousFaultData;
    Fault = {};
    Fault.FaultToTopAndGeneratedException = true;
    Fault.TrapNo = 14;
    Fault.err_code = (Write ? 6 : 4) | (Grant.present != 0);
    F->WasmMemoryFaultAddress = Address;
    return nullptr;
  }
  const uint64_t Base = reinterpret_cast<uintptr_t>(Host);
  if (Base & WasmMemoryPageMask) __builtin_trap();
  if (GuardedReadForWrite) {
    if (Page) {
      auto& E = Cache.Entries[WasmMemoryPageCache::Index(Page)];
      if (E.GuestPage == Page) E = {};
      ++Run->refills;
    }
    return Host + (Address & WasmMemoryPageMask);
  }
  // Case B dual-VA SMC: Grant.present == 2 on a write grant signals that the
  // backing PFN holds active executable code. Never cache this write grant in
  // Cache.Entries[] so subsequent writes re-enter resolve(), and evict any
  // stale entry for this guest page.
  if constexpr (Write) {
    if (__builtin_expect(Grant.present == 2, 0)) {
      static_assert(SnapshotSmcSiCode <= 0xffu, "si_code must fit in uint8_t");
      static_assert(SnapshotSmcRedispatch <= 0xffffu && (SnapshotSmcRedispatch & 2u) != 0,
                    "err_code sentinel must fit in uint16_t and preserve isolated_rmw write bit");
      if (Page) {
        auto& E = Cache.Entries[WasmMemoryPageCache::Index(Page)];
        if (E.GuestPage == Page) E = {};
        ++Run->refills;
      }
      // Only actual writes/atomics arm post-store SMC redispatch. ReadForWrite
      // loads (and non-mutating write-permission probes) still evict and skip
      // caching the grant, but must let the RMW store execute before exiting.
      if constexpr (ArmSmc) {
        // Request non-faulting post-store SMC redispatch after the store commits.
        // Zero hot-path hit instructions added; cross-page real faults overwrite
        // Fault with TrapNo=14 so real page faults always win.
        auto& Fault = F->SynchronousFaultData;
        Fault = {};
        Fault.FaultToTopAndGeneratedException = true;
        Fault.Signal = 0;
        Fault.TrapNo = 0;
        Fault.si_code = SnapshotSmcSiCode;
        Fault.err_code = SnapshotSmcRedispatch;
        F->WasmMemoryFaultAddress = Address;
      }
      return Host + (Address & WasmMemoryPageMask);
    }
    if (ExternalMMMTrackEnabled != 0u &&
        kwfex_code_describe_page_v1 != nullptr) {
      WafexExternalMMPageDescV1 MTrackPage {};
      if (kwfex_code_describe_page_v1(F, Address, &MTrackPage) > 0 &&
          (MTrackPage.flags & WAFEX_MTRACK_PAGE_WRITE_PENDING) != 0u) {
        // A one-store token is never retained in the software TLB. The
        // matching helper commits and flushes after the actual byte write.
        if (Page) {
          auto& E = Cache.Entries[WasmMemoryPageCache::Index(Page)];
          if (E.GuestPage == Page) E = {};
          ++Run->refills;
        }
        return Host + (Address & WasmMemoryPageMask);
      }
    }
  }
  if (Page) {
    // Keep only permissions positively granted for this mapping in this
    // slice. No SoftwareMM dirty tracking applies to kernel-owned pages.
    auto& E = Cache.Entries[WasmMemoryPageCache::Index(Page)];
    // The x86 adapter checks R+W on a write grant. Record both for RMW
    // so later aligned atomics can take FastMem's ProbeWriteSpan path.
    uint32_t Perm = NeedPerm;
    const uint32_t Ep32 = static_cast<uint32_t>(EpochShifted >> 32);
    if (E.EntryEpoch == Ep32 && E.GuestPage == Page && E.HostPage == Base) Perm |= E.Perms;
    E = {Page, Base, Perm, Ep32, Base - Page};
    ++Run->refills;
  }
  return Host + (Address & WasmMemoryPageMask);
}

// Clear non-faulting SnapshotSmcRedispatch when an atomic operation does
// not actually mutate memory (e.g. failed CMPXCHG / CMPXCHG16B).
inline void ClearUncommittedSmcFault(Frame* F) noexcept {
  auto& Fault = F->SynchronousFaultData;
  if (__builtin_expect(Fault.FaultToTopAndGeneratedException &&
                       Fault.Signal == 0 &&
                       Fault.TrapNo == 0 &&
                       Fault.si_code == SnapshotSmcSiCode &&
                       Fault.err_code == SnapshotSmcRedispatch, 0)) {
    Fault = {};
    F->WasmMemoryFaultAddress = 0;
  }
}

struct FragmentPair {
  uint8_t *First, *Second;
  uint32_t Remaining;
  uint8_t& operator[](unsigned i) const {
    return i < Remaining ? First[i] : Second[i - Remaining];
  }
};

// Resolve both pages before modifying either one. They need not be
// physically adjacent and either page may require Linux COW.
template<bool Write, bool ReadWrite = false, bool ArmSmc = Write>
FragmentPair Translate(Frame* F, uint64_t Address, uint32_t Width) {
  static_assert(!ReadWrite || Write);
  uint8_t* First = Resolve<Write, ReadWrite, ArmSmc>(F, Address);
  if (!First) return {};
  const uint32_t Remaining = WasmMemoryPageSize - (Address & WasmMemoryPageMask);
  uint8_t* Second = nullptr;
  if (Width > Remaining) {
    Second = Resolve<Write, ReadWrite, ArmSmc>(F, Address + Remaining);
    if (!Second) return {};
  }
  return {First, Second, Remaining};
}

template<bool Write, bool Atomic = false, bool ReadForWrite = false>
uint64_t Access(uint64_t Address, uint64_t Value, Frame* F, uint32_t Width,
                uint64_t Expected = 0, uint32_t Operation = 0) {
  if (Width != 1 && Width != 2 && Width != 4 && Width != 8) __builtin_trap();
  MTrackWriteTransaction Transaction {};
  if constexpr (Write) {
    const int Begin = BeginMTrackWrite(
        F, Address, Width, Atomic ? WAFEX_MTRACK_ACCESS_ATOMIC
                                  : WAFEX_MTRACK_ACCESS_SCALAR,
        &Transaction);
    if (Begin < 0) {
      RejectMTrackWrite(F, Address);
      return 0;
    }
  }
  auto Bytes = Translate<Write || ReadForWrite, Atomic || ReadForWrite, Write || Atomic>(F, Address, Width);
  if (!Bytes.First) {
    FinishMTrackWrite(F, &Transaction, 0u);
    return 0;
  }
  if constexpr (Atomic) {
    if (!(Address & (Width - 1))) {
      const uintptr_t Host = reinterpret_cast<uintptr_t>(Bytes.First);
      using GuestAtomic::ExecuteFastPathAtomic;
      uint64_t Result = 0;
      switch (Width) {
      case 1: Result = ExecuteFastPathAtomic<uint8_t>(Host, Value, Expected, Operation); break;
      case 2: Result = ExecuteFastPathAtomic<uint16_t>(Host, Value, Expected, Operation); break;
      case 4: Result = ExecuteFastPathAtomic<uint32_t>(Host, Value, Expected, Operation); break;
      case 8: Result = ExecuteFastPathAtomic<uint64_t>(Host, Value, Expected, Operation); break;
      }
      const bool DidWrite = GuestAtomic::ShouldWriteAtomic(
          Result, Expected, Width, Operation);
      if (!DidWrite) {
        ClearUncommittedSmcFault(F);
      }
      FinishMTrackWrite(F, &Transaction, DidWrite ? Width : 0u);
      return Result;
    }
  }
  uint64_t Old = 0;
  if constexpr (!Write || Atomic) {
    for (unsigned i = 0; i < Width; ++i) Old |= uint64_t{Bytes[i]} << (8 * i);
  }
  if constexpr (Atomic) {
    // A misaligned Wasm atomic would trap. This fallback requires exclusive
    // UP execution with no callbacks or yields between the read and write.
    if (!GuestAtomic::ShouldWriteAtomic(Old, Expected, Width, Operation)) {
      ClearUncommittedSmcFault(F);
      FinishMTrackWrite(F, &Transaction, 0u);
      return Old;
    }
    Value = GuestAtomic::ApplyAtomicOperation(Old, Value, Expected, Width, Operation);
  }
  if constexpr (Write) {
    for (unsigned i = 0; i < Width; ++i) Bytes[i] = static_cast<uint8_t>(Value >> (8 * i));
    FinishMTrackWrite(F, &Transaction, Width);
  }
  return Old;
}

template<bool Write>
WasmGuestMemoryVector VectorAccess(uint64_t Address, WasmGuestMemoryVector Value, Frame* F, uint32_t Width) {
  if (!Width || Width > sizeof(Value) || (Width & (Width - 1))) __builtin_trap();
  MTrackWriteTransaction Transaction {};
  if constexpr (Write) {
    const int Begin = BeginMTrackWrite(
        F, Address, Width, WAFEX_MTRACK_ACCESS_VECTOR, &Transaction);
    if (Begin < 0) {
      RejectMTrackWrite(F, Address);
      return {};
    }
  }
  auto Bytes = Translate<Write>(F, Address, Width);
  if (!Bytes.First) {
    FinishMTrackWrite(F, &Transaction, 0u);
    return {};
  }
  // Z2-w297: Direct __builtin_memcpy fast path (single v128 load/store on same-page,
  // two-slice memcpy on cross-page) replacing byte-by-byte ternary loop.
  auto* Lanes = reinterpret_cast<unsigned char*>(&Value);
  if (__builtin_expect(!Bytes.Second, 1)) {
    if constexpr (Write) __builtin_memcpy(Bytes.First, Lanes, Width);
    else __builtin_memcpy(Lanes, Bytes.First, Width);
    if constexpr (Write) FinishMTrackWrite(F, &Transaction, Width);
    return Value;
  }
  const unsigned FirstLen = Bytes.Remaining < Width ? Bytes.Remaining : Width;
  const unsigned SecondLen = Width - FirstLen;
  if constexpr (Write) {
    __builtin_memcpy(Bytes.First, Lanes, FirstLen);
    __builtin_memcpy(Bytes.Second, Lanes + FirstLen, SecondLen);
    FinishMTrackWrite(F, &Transaction, Width);
  } else {
    __builtin_memcpy(Lanes, Bytes.First, FirstLen);
    __builtin_memcpy(Lanes + FirstLen, Bytes.Second, SecondLen);
  }
  return Value;
}
} // namespace

template<bool Write, bool Atomic = false, bool ReadForWrite = false>
__attribute__((noinline, cold))
uint64_t AccessSlow(uint64_t Address, uint64_t Value, Frame* F, uint32_t Width,
                    uint64_t Expected = 0, uint32_t Operation = 0) {
  return Access<Write, Atomic, ReadForWrite>(Address, Value, F, Width, Expected, Operation);
}

__attribute__((noinline, cold))
void StoreSlow(uint64_t Address, uint64_t Value, Frame* F, uint32_t Width) {
  if (Width > 8 && Width <= 1024) {
    // Pre-commit write-permission probe for split multi-store instructions
    // (FSTPT=10, 256-bit VMOVDQU/VMOVUPS=32, FXSAVE<=512, XSAVE/XSAVEOPT<=832). Validates every
    // page spanned by [Address, Address + Width) without mutating memory
    // or arming SMC redispatch.
    if (PrepareMTrackBulkWrite(F, Address, Width) < 0) {
      RejectMTrackWrite(F, Address);
      return;
    }
    (void)Translate<true, false, false>(F, Address, Width);
    return;
  }
  if (Control<uint32_t>(F, SnapshotReadForWrite)) {
    Access<true, false, true>(Address, Value, F, Width);
    return;
  }
  Access<true>(Address, Value, F, Width);
}

extern "C" __attribute__((export_name("WafexFlushExternalMemoryCache")))
void WafexFlushExternalMemoryCache(void* Storage) {
  auto* F = static_cast<Frame*>(Storage);
  EpochShifted += (1ULL << 32);
  if (EpochShifted == 0) {
    Cache.Clear();
    EpochShifted = (1ULL << 32);
  }
  F->Pointers.DispatcherLoopTopEnterEC = reinterpret_cast<uintptr_t>(&Cache);
  F->Pointers.DispatcherLoopTopEnterECFillSRA = EpochShifted | 1;
}

extern "C" void WafexBindExternalMemory(WafexRun* Run, void* Storage) {
  if (!Run->resolve) __builtin_trap();
  __builtin_memcpy(static_cast<uint8_t*>(Storage) + SnapshotOwner, &Run, sizeof Run);
  WafexFlushExternalMemoryCache(Storage);
}

extern "C" __attribute__((export_name("WafexFlushExternalMemoryTlb")))
void WafexFlushExternalMemoryTlb(void) {
  EpochShifted += (1ULL << 32);
  if (EpochShifted == 0) {
    EpochShifted = (1ULL << 32);
  }
  // Clear all entries (EntryEpoch = 0) so even an in-flight FastMem SeqReadTag
  // holding the previous Epoch in Frame immediately misses and re-calls Resolve().
  Cache.Clear();
}

extern "C" __attribute__((export_name("WafexSetExternalMMMTrackEnabledV1")))
int WafexSetExternalMMMTrackEnabledV1(uint32_t Enabled) {
  Enabled = Enabled != 0u ? 1u : 0u;
  if (Enabled != 0u &&
      (kwfex_code_describe_page_v1 == nullptr ||
       kwfex_code_write_begin_v1 == nullptr ||
       kwfex_code_write_commit_v1 == nullptr)) {
    return 0;
  }
  if (ExternalMMMTrackCodegenStarted != 0u &&
      Enabled != ExternalMMMTrackEnabled) {
    return 0;
  }
  if (Enabled != ExternalMMMTrackEnabled) {
    ExternalMMMTrackEnabled = Enabled;
    WafexFlushExternalMemoryTlb();
  }
  return 1;
}

extern "C" __attribute__((export_name("WafexExternalMMMTrackEnabledV1")))
uint32_t WafexExternalMMMTrackEnabledV1(void) {
  ExternalMMMTrackCodegenStarted = 1u;
  return ExternalMMMTrackEnabled;
}

// Carry the export names in memory.o. The external linker only needs
// the provider object, even when the set of imported helpers grows.
extern "C" __attribute__((export_name("WafexMemoryLoad")))
uint64_t WafexMemoryLoad(uint64_t Address, Frame* F, uint32_t Width) {
  if (__builtin_expect(Control<uint32_t>(F, SnapshotReadForWrite) == 0, 1)) {
    uint8_t* Host = nullptr;
    if (__builtin_expect(Width <= 8 && FastSamePageHit<false>(Address, Width, Host), 1)) {
      if (Width == 8) { uint64_t V; __builtin_memcpy(&V, Host, 8); return V; }
      if (Width == 4) { uint32_t V; __builtin_memcpy(&V, Host, 4); return V; }
      if (Width == 2) { uint16_t V; __builtin_memcpy(&V, Host, 2); return V; }
      if (Width == 1) { uint8_t V; __builtin_memcpy(&V, Host, 1); return V; }
    }
    return AccessSlow<false>(Address, 0, F, Width);
  }
  return AccessSlow<false, false, true>(Address, 0, F, Width);
}
extern "C" __attribute__((export_name("WafexMemoryStore")))
void WafexMemoryStore(uint64_t Address, uint64_t Value, Frame* F, uint32_t Width) {
  if (__builtin_expect(Control<uint32_t>(F, SnapshotReadForWrite) == 0, 1)) {
    uint8_t* Host = nullptr;
    if (__builtin_expect(ExternalMMMTrackEnabled == 0u && Width <= 8 &&
                         FastSamePageHit<true>(Address, Width, Host), 1)) {
      if (Width == 8) { __builtin_memcpy(Host, &Value, 8); return; }
      if (Width == 4) { uint32_t V = Value; __builtin_memcpy(Host, &V, 4); return; }
      if (Width == 2) { uint16_t V = Value; __builtin_memcpy(Host, &V, 2); return; }
      if (Width == 1) { uint8_t V = Value; __builtin_memcpy(Host, &V, 1); return; }
    }
  }
  StoreSlow(Address, Value, F, Width);
}
template<bool Write>
inline __attribute__((always_inline)) bool FastSamePageVectorHit(uint64_t Address, uint32_t Width, uint8_t*& OutHost) {
  if (__builtin_expect(Width > 16 || static_cast<uint32_t>(Address & WasmMemoryPageMask) >
                           WasmMemoryPageSize - Width,
                       0)) {
    return false;
  }
  return LookupPageEntryHit<Write ? 2u : 1u>(Address, OutHost);
}

inline __attribute__((always_inline)) bool FastSamePageAtomicHit(uint64_t Address, uint32_t Width, uint8_t*& OutHost) {
  if (__builtin_expect((Width != 4 && Width != 8) || (Address & (Width - 1)) != 0 ||
                           static_cast<uint32_t>(Address & WasmMemoryPageMask) >
                               WasmMemoryPageSize - Width,
                       0)) {
    return false;
  }
  return LookupPageEntryHit<3u>(Address, OutHost);
}

template<bool Write>
__attribute__((noinline, cold))
WasmGuestMemoryVector VectorAccessSlow(uint64_t Address, WasmGuestMemoryVector Value, Frame* F, uint32_t Width) {
  return VectorAccess<Write>(Address, Value, F, Width);
}

extern "C" __attribute__((export_name("WafexMemoryLoadVector")))
WasmGuestMemoryVector WafexMemoryLoadVector(uint64_t Address, Frame* F, uint32_t Width) {
  uint8_t* Host = nullptr;
  if (__builtin_expect(FastSamePageVectorHit<false>(Address, Width, Host), 1)) {
    WasmGuestMemoryVector Out {};
    if (Width == 16) { __builtin_memcpy(&Out, Host, 16); return Out; }
    if (Width == 8) { __builtin_memcpy(&Out, Host, 8); return Out; }
    if (Width == 4) { __builtin_memcpy(&Out, Host, 4); return Out; }
    if (Width == 2) { __builtin_memcpy(&Out, Host, 2); return Out; }
    if (Width == 1) { __builtin_memcpy(&Out, Host, 1); return Out; }
  }
  return VectorAccessSlow<false>(Address, {}, F, Width);
}
extern "C" __attribute__((export_name("WafexMemoryStoreVector")))
void WafexMemoryStoreVector(uint64_t Address, WasmGuestMemoryVector Value, Frame* F, uint32_t Width) {
  uint8_t* Host = nullptr;
  if (__builtin_expect(ExternalMMMTrackEnabled == 0u &&
                       FastSamePageVectorHit<true>(Address, Width, Host), 1)) {
    if (Width == 16) { __builtin_memcpy(Host, &Value, 16); return; }
    if (Width == 8) { __builtin_memcpy(Host, &Value, 8); return; }
    if (Width == 4) { __builtin_memcpy(Host, &Value, 4); return; }
    if (Width == 2) { __builtin_memcpy(Host, &Value, 2); return; }
    if (Width == 1) { __builtin_memcpy(Host, &Value, 1); return; }
  }
  (void)VectorAccessSlow<true>(Address, Value, F, Width);
}
extern "C" __attribute__((export_name("WafexMemoryAtomic")))
uint64_t WafexMemoryAtomic(uint64_t Address, uint64_t Value, uint64_t Expected,
                           Frame* F, uint32_t Width, uint32_t Operation) {
  if (__builtin_expect(!FEXCore::CPU::GuestAtomic::IsValidAtomicOperation(Operation), 0)) __builtin_trap();
  uint8_t* Host = nullptr;
  if (ExternalMMMTrackEnabled == 0u &&
      FastSamePageAtomicHit(Address, Width, Host)) {
    const uintptr_t HostAddr = reinterpret_cast<uintptr_t>(Host);
    if (Width == 8) {
      return FEXCore::CPU::GuestAtomic::ExecuteFastPathAtomic<uint64_t>(HostAddr, Value, Expected, Operation);
    }
    return FEXCore::CPU::GuestAtomic::ExecuteFastPathAtomic<uint32_t>(HostAddr, Value, Expected, Operation);
  }
  return AccessSlow<true, true>(Address, Value, F, Width, Expected, Operation);
}

extern "C" __attribute__((export_name("WafexMemoryCAS128")))
WasmGuestMemoryVector WafexMemoryCAS128(uint64_t Address, WasmGuestMemoryVector Expected,
                                        WasmGuestMemoryVector Desired, Frame* F) {
  F->SynchronousFaultData = {};
  F->WasmMemoryFaultAddress = 0;
  if ((Address & 0xf) != 0) {
    auto& Fault = F->SynchronousFaultData;
    Fault.FaultToTopAndGeneratedException = true;
    Fault.Signal = 11; // SIGSEGV
    Fault.TrapNo = 13; // #GP
    Fault.si_code = 128; // SI_KERNEL
    Fault.err_code = 0;
    return {};
  }
  MTrackWriteTransaction Transaction {};
  const int Begin = BeginMTrackWrite(
      F, Address, 16u, WAFEX_MTRACK_ACCESS_ATOMIC, &Transaction);
  if (Begin < 0) {
    RejectMTrackWrite(F, Address);
    return {};
  }
  auto Bytes = Translate<true, true>(F, Address, 16);
  if (!Bytes.First) {
    FinishMTrackWrite(F, &Transaction, 0u);
    return {};
  }
  WasmGuestMemoryVector Old {};
  auto* OldBytes = reinterpret_cast<unsigned char*>(&Old);
  auto* ExpBytes = reinterpret_cast<unsigned char*>(&Expected);
  auto* DesBytes = reinterpret_cast<unsigned char*>(&Desired);
  bool Match = true;
  for (unsigned i = 0; i < 16; ++i) {
    OldBytes[i] = Bytes[i];
    if (OldBytes[i] != ExpBytes[i]) Match = false;
  }
  if (Match) {
    for (unsigned i = 0; i < 16; ++i) Bytes[i] = DesBytes[i];
    FinishMTrackWrite(F, &Transaction, 16u);
  } else {
    ClearUncommittedSmcFault(F);
    FinishMTrackWrite(F, &Transaction, 0u);
  }
  return Old;
}

extern "C" __attribute__((export_name("WafexMemoryBulkSet")))
uint64_t WafexMemoryBulkSet(uint64_t DstAddr, uint64_t Value, uint64_t Count,
                            uint32_t ElemWidth, Frame* F) noexcept {
  F->SynchronousFaultData = {};
  F->WasmMemoryFaultAddress = 0;
  // C3-w119: Bit 31 selects DF=1 backward fill with zero import-ABI change.
  const bool Backward = (ElemWidth & 0x80000000u) != 0u;
  ElemWidth &= 0x7fffffffu;
  if (ElemWidth != 1 && ElemWidth != 2 && ElemWidth != 4 && ElemWidth != 8) __builtin_trap();
  if (Count == 0) return 0;
  // A single REP element is one architectural store and can use the normal
  // begin/write/commit token. Larger bulk runs stay on the full-span
  // preflight path below because they cannot be represented by one token.
  if (ExternalMMMTrackEnabled != 0u && Count == 1u) {
    MTrackWriteTransaction Transaction {};
    if (BeginMTrackWrite(F, DstAddr, ElemWidth, WAFEX_MTRACK_ACCESS_MEMOP,
                         &Transaction) < 0) {
      RejectMTrackWrite(F, DstAddr);
      return Count;
    }
    auto Bytes = Translate<true>(F, DstAddr, ElemWidth);
    if (!Bytes.First) {
      FinishMTrackWrite(F, &Transaction, 0u);
      return Count;
    }
    for (uint32_t i = 0u; i < ElemWidth; ++i)
      Bytes[i] = static_cast<uint8_t>(Value >> (8u * i));
    FinishMTrackWrite(F, &Transaction, ElemWidth);
    return 0;
  }
  if (Count > UINT64_MAX / ElemWidth ||
      PrepareMTrackBulkWrite(F, DstAddr, Count * ElemWidth) < 0) {
    RejectMTrackWrite(F, DstAddr);
    return Count;
  }

  // C3-w120: Scalar uniform detection + shared unrolled SIMD128/u64 pattern fill for DF=0 and DF=1.
  const uint8_t FirstByte = static_cast<uint8_t>(Value & 0xFFu);
  const uint64_t RepByte64 = uint64_t{FirstByte} * UINT64_C(0x0101010101010101);
  bool UniformBytes = false;
  uint64_t FillWord = Value;
  if (ElemWidth == 1) {
    UniformBytes = true;
  } else if (ElemWidth == 2) {
    const uint16_t V16 = static_cast<uint16_t>(Value);
    FillWord = uint64_t{V16} * UINT64_C(0x0001000100010001);
    UniformBytes = (FillWord == RepByte64);
  } else if (ElemWidth == 4) {
    const uint32_t V32 = static_cast<uint32_t>(Value);
    FillWord = uint64_t{V32} | (uint64_t{V32} << 32);
    UniformBytes = (FillWord == RepByte64);
  } else {
    UniformBytes = (Value == RepByte64);
  }

  auto FillChunk = [UniformBytes, FirstByte, RepByte64, FillWord, ElemWidth](uint8_t* Dst, uint32_t ChunkBytes) {
    if (UniformBytes) {
#if defined(__wasm_simd128__)
      // Z2-w308: Unrolled 64B 4xv128 uniform fill for <=256B chunks (avoids call overhead),
      // delegating larger spans to __builtin_memset / bulk memory.fill.
      if (ChunkBytes <= 256) {
        using V128U64 = uint64_t __attribute__((vector_size(16)));
        const V128U64 Vec = {RepByte64, RepByte64};
        uint8_t* P = Dst;
        uint32_t Rem = ChunkBytes;
        while (Rem >= 64) {
          __builtin_memcpy(P + 0, &Vec, 16);
          __builtin_memcpy(P + 16, &Vec, 16);
          __builtin_memcpy(P + 32, &Vec, 16);
          __builtin_memcpy(P + 48, &Vec, 16);
          P += 64; Rem -= 64;
        }
        // Z2-w319: Single overlapping 16B v128 tail store for uniform chunks >=16B.
        if (ChunkBytes >= 16) {
          while (Rem >= 16) { __builtin_memcpy(P, &Vec, 16); P += 16; Rem -= 16; }
          if (Rem > 0) { __builtin_memcpy(Dst + ChunkBytes - 16, &Vec, 16); }
          return;
        }
        while (Rem >= 8) { __builtin_memcpy(P, &RepByte64, 8); P += 8; Rem -= 8; }
        if (Rem >= 4) { const uint32_t V32 = static_cast<uint32_t>(RepByte64); __builtin_memcpy(P, &V32, 4); P += 4; Rem -= 4; }
        if (Rem >= 2) { const uint16_t V16 = static_cast<uint16_t>(RepByte64); __builtin_memcpy(P, &V16, 2); P += 2; Rem -= 2; }
        if (Rem) { *P = FirstByte; }
        return;
      }
#else
      (void)RepByte64;
#endif
      __builtin_memset(Dst, FirstByte, ChunkBytes);
      return;
    }
    uint8_t* P = Dst;
    uint32_t Bytes = ChunkBytes;
#if defined(__wasm_simd128__)
    using V128U64 = uint64_t __attribute__((vector_size(16)));
    const V128U64 Vec = {FillWord, FillWord};
    while (Bytes >= 64) {
      __builtin_memcpy(P + 0, &Vec, 16);
      __builtin_memcpy(P + 16, &Vec, 16);
      __builtin_memcpy(P + 32, &Vec, 16);
      __builtin_memcpy(P + 48, &Vec, 16);
      P += 64;
      Bytes -= 64;
    }
    while (Bytes >= 16) {
      __builtin_memcpy(P, &Vec, 16);
      P += 16;
      Bytes -= 16;
    }
#else
    while (Bytes >= 32) {
      __builtin_memcpy(P + 0, &FillWord, 8);
      __builtin_memcpy(P + 8, &FillWord, 8);
      __builtin_memcpy(P + 16, &FillWord, 8);
      __builtin_memcpy(P + 24, &FillWord, 8);
      P += 32;
      Bytes -= 32;
    }
#endif
    while (Bytes >= 8) {
      __builtin_memcpy(P, &FillWord, 8);
      P += 8;
      Bytes -= 8;
    }
    if (Bytes >= 4) {
      const uint32_t V32 = static_cast<uint32_t>(FillWord);
      __builtin_memcpy(P, &V32, 4);
      P += 4;
      Bytes -= 4;
    }
    if (Bytes >= 2) {
      const uint16_t V16 = static_cast<uint16_t>(FillWord);
      __builtin_memcpy(P, &V16, 2);
    }
    (void)ElemWidth;
  };

  // Z2-w308: Power-of-two Shift replaces 64-bit div/mul per page chunk.
  const uint32_t Shift = (ElemWidth == 1) ? 0u : (ElemWidth == 2) ? 1u : (ElemWidth == 4) ? 2u : 3u;
  uint64_t Remaining = Count;
  uint64_t CurDst = DstAddr;
  if (Backward) {
    const uint64_t MaxU64 = ~uint64_t{0};
    while (Remaining > 0) {
      const uint64_t PageOff = CurDst & WasmMemoryPageMask;
      if (PageOff <= WasmMemoryPageSize - ElemWidth) {
        const uint64_t MaxElemsOnPage = (PageOff + ElemWidth) >> Shift;
        const uint64_t ChunkElems = Remaining < MaxElemsOnPage ? Remaining : MaxElemsOnPage;
        const uint32_t ChunkBytes = static_cast<uint32_t>(ChunkElems << Shift);
        if (ChunkElems > 0 && CurDst <= MaxU64 - ElemWidth && CurDst + ElemWidth >= ChunkBytes) {
          const uint64_t DstStart = CurDst + ElemWidth - ChunkBytes;
          auto Bytes = Translate<true>(F, DstStart, ChunkBytes);
          if (!Bytes.First) return Remaining;
          FillChunk(Bytes.First, ChunkBytes);
          CurDst -= ChunkBytes;
          Remaining -= ChunkElems;
          continue;
        }
      }
      auto Bytes = Translate<true>(F, CurDst, ElemWidth);
      if (!Bytes.First) return Remaining;
      for (uint32_t b = 0; b < ElemWidth; ++b) Bytes[b] = static_cast<uint8_t>(Value >> (8 * b));
      CurDst -= ElemWidth;
      --Remaining;
    }
    return 0;
  }

  while (Remaining > 0) {
    const uint64_t PageOff = CurDst & WasmMemoryPageMask;
    const uint64_t MaxElemsOnPage = (WasmMemoryPageSize - PageOff) >> Shift;
    if (MaxElemsOnPage > 0) {
      const uint64_t ChunkElems = Remaining < MaxElemsOnPage ? Remaining : MaxElemsOnPage;
      const uint32_t ChunkBytes = static_cast<uint32_t>(ChunkElems << Shift);
      auto Bytes = Translate<true>(F, CurDst, ChunkBytes);
      if (!Bytes.First) return Remaining;
      FillChunk(Bytes.First, ChunkBytes);
      CurDst += ChunkBytes;
      Remaining -= ChunkElems;
      continue;
    }
    auto Bytes = Translate<true>(F, CurDst, ElemWidth);
    if (!Bytes.First) return Remaining;
    for (uint32_t b = 0; b < ElemWidth; ++b) Bytes[b] = static_cast<uint8_t>(Value >> (8 * b));
    CurDst += ElemWidth;
    --Remaining;
  }
  return 0;
}

extern "C" __attribute__((export_name("WafexMemoryBulkCopy")))
uint64_t WafexMemoryBulkCopy(uint64_t DstAddr, uint64_t SrcAddr, uint64_t Count,
                             uint32_t ElemWidth, Frame* F) noexcept {
  F->SynchronousFaultData = {};
  F->WasmMemoryFaultAddress = 0;
  // C3-w118 / H3-w217: Bit 31 selects DF=1 backward copy with zero import-ABI change.
  const bool Backward = (ElemWidth & 0x80000000u) != 0u;
  ElemWidth &= 0x7fffffffu;
  if (ElemWidth != 1 && ElemWidth != 2 && ElemWidth != 4 && ElemWidth != 8) __builtin_trap();
  if (Count == 0) return 0;

  // C3-w123: Compute TotalBytes overflow via shift (eliminates __multi3 call & 16 B stack frame).
  const uint64_t MaxU64 = ~uint64_t{0};
  const uint32_t Shift = (ElemWidth == 1) ? 0u : (ElemWidth == 2) ? 1u : (ElemWidth == 4) ? 2u : 3u;
  const bool HasTotalBytes = Count <= (MaxU64 >> Shift);
  const uint64_t TotalBytes = HasTotalBytes ? (Count << Shift) : 0;
  // Keep the one-element MOVS case on the exact token path. Capture the source
  // before beginning the destination transaction so overlap and source faults
  // cannot leave a partially committed destination.
  if (ExternalMMMTrackEnabled != 0u && Count == 1u && HasTotalBytes) {
    auto Source = Translate<false>(F, SrcAddr, ElemWidth);
    if (!Source.First) return Count;
    uint8_t SourceBytes[8] {};
    for (uint32_t i = 0u; i < ElemWidth; ++i) SourceBytes[i] = Source[i];
    MTrackWriteTransaction Transaction {};
    if (BeginMTrackWrite(F, DstAddr, ElemWidth, WAFEX_MTRACK_ACCESS_MEMOP,
                         &Transaction) < 0) {
      RejectMTrackWrite(F, DstAddr);
      return Count;
    }
    auto Destination = Translate<true>(F, DstAddr, ElemWidth);
    if (!Destination.First) {
      FinishMTrackWrite(F, &Transaction, 0u);
      return Count;
    }
    for (uint32_t i = 0u; i < ElemWidth; ++i) Destination[i] = SourceBytes[i];
    FinishMTrackWrite(F, &Transaction, ElemWidth);
    return 0;
  }
  if (!HasTotalBytes || PrepareMTrackBulkWrite(F, DstAddr, TotalBytes) < 0) {
    RejectMTrackWrite(F, DstAddr);
    return Count;
  }

  // Z2-w299: Streaming SIMD128 periodic fill for Gap in {2,4,8} (zero RAW doubling chain),
  // retaining exact log2-doubling for arbitrary periods (DF=0 & DF=1).
  auto FillWordPattern = [](uint8_t* Dst, uint64_t Pat64, uint32_t ChunkBytes) noexcept {
    uint8_t* P = Dst;
    uint32_t Rem = ChunkBytes;
#if defined(__wasm_simd128__)
    using V128U64 = uint64_t __attribute__((vector_size(16)));
    const V128U64 Vec = {Pat64, Pat64};
    while (Rem >= 64) {
      __builtin_memcpy(P + 0, &Vec, 16);
      __builtin_memcpy(P + 16, &Vec, 16);
      __builtin_memcpy(P + 32, &Vec, 16);
      __builtin_memcpy(P + 48, &Vec, 16);
      P += 64; Rem -= 64;
    }
    while (Rem >= 16) { __builtin_memcpy(P, &Vec, 16); P += 16; Rem -= 16; }
    // Z2-w321: Single overlapping 16B v128 tail store with phase-rotated splat (Pat64 period divides 8,
    // so byte k of Dst == Pat64 byte (k & 7)); replaces up to 4 scalar 8/4/2/1 tail branches+stores.
    if (Rem > 0 && ChunkBytes >= 16) {
      const uint32_t RotBits = (ChunkBytes & 7u) * 8u;
      const uint64_t TailPat = RotBits ? ((Pat64 >> RotBits) | (Pat64 << (64u - RotBits))) : Pat64;
      const V128U64 TailVec = {TailPat, TailPat};
      __builtin_memcpy(Dst + ChunkBytes - 16, &TailVec, 16);
      return;
    }
#endif
    while (Rem >= 8) { __builtin_memcpy(P, &Pat64, 8); P += 8; Rem -= 8; }
    if (Rem >= 4) { uint32_t V32 = static_cast<uint32_t>(Pat64); __builtin_memcpy(P, &V32, 4); P += 4; Rem -= 4; Pat64 >>= 32; }
    if (Rem >= 2) { uint16_t V16 = static_cast<uint16_t>(Pat64); __builtin_memcpy(P, &V16, 2); P += 2; Rem -= 2; Pat64 >>= 16; }
    if (Rem) { *P = static_cast<uint8_t>(Pat64); }
  };
#if defined(__wasm_simd128__)
  auto FillV128Pattern = [](uint8_t* Dst, const void* Pat16Ptr, uint32_t ChunkBytes) noexcept {
    using V128U8 = uint8_t __attribute__((vector_size(16)));
    V128U8 Vec;
    __builtin_memcpy(&Vec, Pat16Ptr, 16);
    uint8_t* P = Dst;
    uint32_t Rem = ChunkBytes;
    while (Rem >= 64) {
      __builtin_memcpy(P + 0, &Vec, 16);
      __builtin_memcpy(P + 16, &Vec, 16);
      __builtin_memcpy(P + 32, &Vec, 16);
      __builtin_memcpy(P + 48, &Vec, 16);
      P += 64; Rem -= 64;
    }
    while (Rem >= 16) { __builtin_memcpy(P, &Vec, 16); P += 16; Rem -= 16; }
    if (Rem > 0) {
      if (ChunkBytes >= 16) {
        // Z2-w321: Phase-rotated overlapping 16B v128 tail store (byte k of Dst == Vec[k & 15]),
        // replacing the variable-length memcpy (memory.copy / libcall) on 1..15 B remainders.
        uint8_t Dbl[32];
        __builtin_memcpy(Dbl, &Vec, 16);
        __builtin_memcpy(Dbl + 16, &Vec, 16);
        V128U8 TailVec;
        __builtin_memcpy(&TailVec, Dbl + (ChunkBytes & 15u), 16);
        __builtin_memcpy(Dst + ChunkBytes - 16, &TailVec, 16);
      } else {
        __builtin_memcpy(P, &Vec, Rem);
      }
    }
  };
#endif
  auto FillPeriodicForward = [&FillWordPattern
#if defined(__wasm_simd128__)
                              , &FillV128Pattern
#endif
  ](uint8_t* Dst, const uint8_t* Src, uint32_t ChunkBytes, uint64_t Gap) noexcept {
    if (Gap == 1) {
      __builtin_memset(Dst, Src[0], ChunkBytes);
      return;
    }
#if defined(__wasm_simd128__)
    if (Gap == 16 && ChunkBytes >= 16) {
      FillV128Pattern(Dst, Src, ChunkBytes);
      return;
    }
#endif
    if ((Gap == 2 || Gap == 4 || Gap == 8) && ChunkBytes >= Gap) {
      uint64_t Pat = 0;
      if (Gap == 2) { uint16_t v; __builtin_memcpy(&v, Src, 2); Pat = uint64_t{v} * UINT64_C(0x0001000100010001); }
      else if (Gap == 4) { uint32_t v; __builtin_memcpy(&v, Src, 4); Pat = uint64_t{v} | (uint64_t{v} << 32); }
      else { __builtin_memcpy(&Pat, Src, 8); }
      FillWordPattern(Dst, Pat, ChunkBytes);
      return;
    }
    const uint32_t First = (Gap < ChunkBytes) ? static_cast<uint32_t>(Gap) : ChunkBytes;
    __builtin_memcpy(Dst, Src, First);
    for (uint32_t Done = First; Done < ChunkBytes; ) {
      const uint32_t Rem = ChunkBytes - Done;
      const uint32_t Copy = (Done < Rem) ? Done : Rem;
      __builtin_memcpy(Dst + Done, Dst, Copy);
      Done += Copy;
    }
  };
  auto FillPeriodicBackward = [&FillWordPattern
#if defined(__wasm_simd128__)
                               , &FillV128Pattern
#endif
  ](uint8_t* Dst, const uint8_t* Src, uint32_t ChunkBytes, uint64_t Gap) noexcept {
    if (Gap == 1) {
      __builtin_memset(Dst, Src[ChunkBytes - 1], ChunkBytes);
      return;
    }
#if defined(__wasm_simd128__)
    // Z2-w318: Symmetric 64B 4xv128 periodic fill for DF=1 Gap==16 with phase rotation.
    if (Gap == 16 && ChunkBytes >= 16) {
      const uint8_t* Tail = Src + ChunkBytes - 16;
      const uint32_t TailRem = ChunkBytes & 15u;
      if (TailRem == 0) {
        FillV128Pattern(Dst, Tail, ChunkBytes);
        return;
      }
      const uint32_t RotBytes = 16u - TailRem;
      uint8_t Align[16];
      __builtin_memcpy(Align, Tail + RotBytes, TailRem);
      __builtin_memcpy(Align + TailRem, Tail, RotBytes);
      FillV128Pattern(Dst, Align, ChunkBytes);
      return;
    }
#endif
    if ((Gap == 2 || Gap == 4 || Gap == 8) && ChunkBytes >= Gap) {
      const uint8_t* Tail = Src + ChunkBytes - Gap;
      uint64_t Pat = 0;
      if (Gap == 2) { uint16_t v; __builtin_memcpy(&v, Tail, 2); Pat = uint64_t{v} * UINT64_C(0x0001000100010001); }
      else if (Gap == 4) { uint32_t v; __builtin_memcpy(&v, Tail, 4); Pat = uint64_t{v} | (uint64_t{v} << 32); }
      else { __builtin_memcpy(&Pat, Tail, 8); }
      const uint32_t TailRem = ChunkBytes & static_cast<uint32_t>(Gap - 1);
      if (TailRem == 0) {
        FillWordPattern(Dst, Pat, ChunkBytes);
        return;
      }
      // Shift pattern so byte 0 of Dst aligns to the backward period phase.
      const uint32_t RotBytes = static_cast<uint32_t>(Gap) - TailRem;
      const uint32_t RotBits = (RotBytes & 7u) * 8u;
      const uint64_t AlignPat = RotBits ? ((Pat >> RotBits) | (Pat << (64u - RotBits))) : Pat;
      FillWordPattern(Dst, AlignPat, ChunkBytes);
      return;
    }
    const uint32_t First = (Gap < ChunkBytes) ? static_cast<uint32_t>(Gap) : ChunkBytes;
    uint8_t* DstEnd = Dst + ChunkBytes;
    __builtin_memcpy(DstEnd - First, Src + ChunkBytes - First, First);
    for (uint32_t Done = First; Done < ChunkBytes; ) {
      const uint32_t Rem = ChunkBytes - Done;
      const uint32_t Copy = (Done < Rem) ? Done : Rem;
      __builtin_memcpy(DstEnd - Done - Copy, DstEnd - Copy, Copy);
      Done += Copy;
    }
  };
  // Z2-w294: Fast non-overlapping copy path (no-op on identical Dst==Src after
  // Translate() permission checks, unrolled SIMD128 for <=128B, __builtin_memcpy
  // for disjoint >128B, __builtin_memmove fallback when same-chunk overlap exists).
  auto CopyChunk = [](uint8_t* Dst, const uint8_t* Src, uint32_t ChunkBytes) noexcept {
    if (__builtin_expect(Dst == Src, 0)) {
      return;
    }
    const uintptr_t DA = reinterpret_cast<uintptr_t>(Dst);
    const uintptr_t SA = reinterpret_cast<uintptr_t>(Src);
    const uintptr_t Dist = (DA > SA) ? (DA - SA) : (SA - DA);
    if (__builtin_expect(Dist < ChunkBytes, 0)) {
      // Z2-w304: Overlap-safe streaming SIMD128 64B/16B loop (load-before-store).
#if defined(__wasm_simd128__)
      using V128U8 = uint8_t __attribute__((vector_size(16)));
      if (DA > SA) {
        uint8_t* D = Dst + ChunkBytes;
        const uint8_t* S = Src + ChunkBytes;
        uint32_t Rem = ChunkBytes;
        while (Rem >= 64) {
          V128U8 v0, v1, v2, v3;
          __builtin_memcpy(&v0, S - 16, 16);
          __builtin_memcpy(&v1, S - 32, 16);
          __builtin_memcpy(&v2, S - 48, 16);
          __builtin_memcpy(&v3, S - 64, 16);
          __builtin_memcpy(D - 16, &v0, 16);
          __builtin_memcpy(D - 32, &v1, 16);
          __builtin_memcpy(D - 48, &v2, 16);
          __builtin_memcpy(D - 64, &v3, 16);
          S -= 64; D -= 64; Rem -= 64;
        }
        while (Rem >= 16) {
          V128U8 v;
          __builtin_memcpy(&v, S - 16, 16);
          __builtin_memcpy(D - 16, &v, 16);
          S -= 16; D -= 16; Rem -= 16;
        }
        // Z2-w320: Low 16B v128 tail safe for DA>SA overlap whenever Dist>=16 (Src+16 <= Dst).
        if (Rem > 0 && Dist >= 16 && ChunkBytes >= 16) {
          V128U8 vt;
          __builtin_memcpy(&vt, Src, 16);
          __builtin_memcpy(Dst, &vt, 16);
          return;
        }
        while (Rem >= 8) {
          uint64_t v; __builtin_memcpy(&v, S - 8, 8); __builtin_memcpy(D - 8, &v, 8);
          S -= 8; D -= 8; Rem -= 8;
        }
        if (Rem >= 4) { uint32_t v; __builtin_memcpy(&v, S - 4, 4); __builtin_memcpy(D - 4, &v, 4); S -= 4; D -= 4; Rem -= 4; }
        if (Rem >= 2) { uint16_t v; __builtin_memcpy(&v, S - 2, 2); __builtin_memcpy(D - 2, &v, 2); S -= 2; D -= 2; Rem -= 2; }
        if (Rem) { *(D - 1) = *(S - 1); }
        return;
      }
      // Z2-w317: Shared load-before-store forward 4xv128 loop (overlap DA<SA and disjoint <=256B).
      goto simd_forward_copy;
#else
      __builtin_memmove(Dst, Src, ChunkBytes);
      return;
#endif
    }
#if defined(__wasm_simd128__)
    if (ChunkBytes <= 256) {
    simd_forward_copy:
      using V128U8 = uint8_t __attribute__((vector_size(16)));
      uint8_t* D = Dst;
      const uint8_t* S = Src;
      uint32_t Rem = ChunkBytes;
      while (Rem >= 64) {
        V128U8 v0, v1, v2, v3;
        __builtin_memcpy(&v0, S + 0, 16);
        __builtin_memcpy(&v1, S + 16, 16);
        __builtin_memcpy(&v2, S + 32, 16);
        __builtin_memcpy(&v3, S + 48, 16);
        __builtin_memcpy(D + 0, &v0, 16);
        __builtin_memcpy(D + 16, &v1, 16);
        __builtin_memcpy(D + 32, &v2, 16);
        __builtin_memcpy(D + 48, &v3, 16);
        S += 64; D += 64; Rem -= 64;
      }
      while (Rem >= 16) {
        V128U8 v;
        __builtin_memcpy(&v, S, 16);
        __builtin_memcpy(D, &v, 16);
        S += 16; D += 16; Rem -= 16;
      }
      // Z2-w320: High 16B v128 tail safe whenever Dist>=16 (prior writes < Dst+ChunkBytes-Rem <= Src+ChunkBytes-16).
      if (Rem > 0 && Dist >= 16 && ChunkBytes >= 16) {
        V128U8 vt;
        __builtin_memcpy(&vt, Src + ChunkBytes - 16, 16);
        __builtin_memcpy(Dst + ChunkBytes - 16, &vt, 16);
        return;
      }
      while (Rem >= 8) {
        uint64_t v; __builtin_memcpy(&v, S, 8); __builtin_memcpy(D, &v, 8);
        S += 8; D += 8; Rem -= 8;
      }
      if (Rem >= 4) { uint32_t v; __builtin_memcpy(&v, S, 4); __builtin_memcpy(D, &v, 4); S += 4; D += 4; Rem -= 4; }
      if (Rem >= 2) { uint16_t v; __builtin_memcpy(&v, S, 2); __builtin_memcpy(D, &v, 2); S += 2; D += 2; Rem -= 2; }
      if (Rem) { *D = *S; }
      return;
    }
#endif
    __builtin_memcpy(Dst, Src, ChunkBytes);
  };

  uint64_t Remaining = Count;
  uint64_t CurDst = DstAddr;
  uint64_t CurSrc = SrcAddr;

  if (Backward) {
    // For DF=1 (high-to-low), Src > Dst overlapping overwrites unread source bytes
    // (repeating-pattern fill with period Gap = SrcAddr - DstAddr).
    const bool OverlapBackward =
      SrcAddr > DstAddr && (!HasTotalBytes || (DstAddr > MaxU64 - TotalBytes) || SrcAddr < DstAddr + TotalBytes);
    const uint64_t Gap = OverlapBackward ? (SrcAddr - DstAddr) : 0;
    const bool PeriodicBackward = OverlapBackward && Gap >= ElemWidth && ((Gap & (ElemWidth - 1)) == 0);
    while (Remaining > 0) {
      if (!OverlapBackward || PeriodicBackward) {
        const uint64_t SrcOff = CurSrc & WasmMemoryPageMask;
        const uint64_t DstOff = CurDst & WasmMemoryPageMask;
        if (SrcOff <= WasmMemoryPageSize - ElemWidth && DstOff <= WasmMemoryPageSize - ElemWidth) {
          const uint64_t SrcRem = SrcOff + ElemWidth;
          const uint64_t DstRem = DstOff + ElemWidth;
          const uint64_t MaxPageBytes = SrcRem < DstRem ? SrcRem : DstRem;
          const uint64_t MaxElems = MaxPageBytes >> Shift;
          const uint64_t ChunkElems = Remaining < MaxElems ? Remaining : MaxElems;
          const uint32_t ChunkBytes = static_cast<uint32_t>(ChunkElems << Shift);
          if (ChunkElems > 0 && CurSrc <= MaxU64 - ElemWidth && CurDst <= MaxU64 - ElemWidth &&
              CurSrc + ElemWidth >= ChunkBytes && CurDst + ElemWidth >= ChunkBytes) {
            const uint64_t SrcStart = CurSrc + ElemWidth - ChunkBytes;
            const uint64_t DstStart = CurDst + ElemWidth - ChunkBytes;
            auto Src = Translate<false>(F, SrcStart, ChunkBytes);
            if (!Src.First) return Remaining;
            auto Dst = Translate<true>(F, DstStart, ChunkBytes);
            if (!Dst.First) return Remaining;
            if (PeriodicBackward) {
              FillPeriodicBackward(Dst.First, Src.First, ChunkBytes, Gap);
            } else {
              CopyChunk(Dst.First, Src.First, ChunkBytes);
            }
            CurSrc -= ChunkBytes;
            CurDst -= ChunkBytes;
            Remaining -= ChunkElems;
            continue;
          }
        }
      }
      auto Src = Translate<false>(F, CurSrc, ElemWidth);
      if (!Src.First) return Remaining;
      uint64_t Val = 0;
      for (uint32_t b = 0; b < ElemWidth; ++b) Val |= uint64_t{Src[b]} << (8 * b);
      auto Dst = Translate<true>(F, CurDst, ElemWidth);
      if (!Dst.First) return Remaining;
      for (uint32_t b = 0; b < ElemWidth; ++b) Dst[b] = static_cast<uint8_t>(Val >> (8 * b));
      CurSrc -= ElemWidth;
      CurDst -= ElemWidth;
      --Remaining;
    }
    return 0;
  }

  const bool OverlapForward =
    DstAddr > SrcAddr && (!HasTotalBytes || (SrcAddr > MaxU64 - TotalBytes) || DstAddr < SrcAddr + TotalBytes);
  const uint64_t Gap = OverlapForward ? (DstAddr - SrcAddr) : 0;
  const bool PeriodicForward = OverlapForward && Gap >= ElemWidth && ((Gap & (ElemWidth - 1)) == 0);

  while (Remaining > 0) {
    if (!OverlapForward || PeriodicForward) {
      const uint64_t SrcRem = WasmMemoryPageSize - (CurSrc & WasmMemoryPageMask);
      const uint64_t DstRem = WasmMemoryPageSize - (CurDst & WasmMemoryPageMask);
      const uint64_t MaxPageBytes = SrcRem < DstRem ? SrcRem : DstRem;
      const uint64_t MaxElems = MaxPageBytes >> Shift;
      if (MaxElems > 0) {
        const uint64_t ChunkElems = Remaining < MaxElems ? Remaining : MaxElems;
        const uint32_t ChunkBytes = static_cast<uint32_t>(ChunkElems << Shift);
        auto Src = Translate<false>(F, CurSrc, ChunkBytes);
        if (!Src.First) return Remaining;
        auto Dst = Translate<true>(F, CurDst, ChunkBytes);
        if (!Dst.First) return Remaining;
        if (PeriodicForward) {
          FillPeriodicForward(Dst.First, Src.First, ChunkBytes, Gap);
        } else {
          CopyChunk(Dst.First, Src.First, ChunkBytes);
        }
        CurSrc += ChunkBytes;
        CurDst += ChunkBytes;
        Remaining -= ChunkElems;
        continue;
      }
    }
    auto Src = Translate<false>(F, CurSrc, ElemWidth);
    if (!Src.First) return Remaining;
    uint64_t Val = 0;
    for (uint32_t b = 0; b < ElemWidth; ++b) Val |= uint64_t{Src[b]} << (8 * b);
    auto Dst = Translate<true>(F, CurDst, ElemWidth);
    if (!Dst.First) return Remaining;
    for (uint32_t b = 0; b < ElemWidth; ++b) Dst[b] = static_cast<uint8_t>(Val >> (8 * b));
    CurSrc += ElemWidth;
    CurDst += ElemWidth;
    --Remaining;
  }
  return 0;
}

namespace FEXCore::CPU {
bool AccessWasmGuestIntegerStore(uint64_t Address, uint64_t Value, Frame* F, uint32_t Width, bool Write) {
  if (!F) __builtin_trap();
  if (!Write) {
    (void)Translate<true, false, false>(F, Address, Width);
    return !F->SynchronousFaultData.FaultToTopAndGeneratedException;
  }
  WafexMemoryStore(Address, Value, F, Width);
  return !F->SynchronousFaultData.FaultToTopAndGeneratedException;
}
} // namespace FEXCore::CPU

namespace FEXCore::Assert {
[[noreturn]] void ForcedAssert() {
  __builtin_trap();
}
} // namespace FEXCore::Assert

namespace LogMan::Msg {
void MFmtImpl(DebugLevels Level, const char* fmt, const fmt::format_args& args) {
  (void)fmt;
  (void)args;
  if (Level <= ASSERT) __builtin_trap();
}
} // namespace LogMan::Msg
