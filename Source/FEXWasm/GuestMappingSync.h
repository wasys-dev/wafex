// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <atomic>
#include <cstdint>
#include <ctime>
#include <vector>

#include "FEXWasm/GuestAddressSpace.h"

namespace FEXCore::Core {
struct CpuStateFrame;
}

// Implements x86-64 msync over the guest software-mapping snapshot.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestMsync64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, std::uint64_t Length, std::uint32_t Flags);

// Synchronizes managed shared mappings before syncing the file descriptor.
std::uint64_t FEXWasmGuestSyncFile(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, bool DataOnly);
std::uint64_t FEXWasmGuestSyncFileRange(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::int64_t Offset,
                                        std::int64_t Length, std::uint32_t Flags);

// Flushes dirty writable MAP_SHARED file pages before IPC send/write, and refreshes
// initialized MAP_SHARED file pages from host backing after IPC recv/read/mmap.
void FEXWasmSyncSharedMappingsForIpcSend(FEXCore::Core::CpuStateFrame* Frame) noexcept;
void FEXWasmRefreshSharedMappingsAfterIpcRecv(FEXCore::Core::CpuStateFrame* Frame) noexcept;
void FEXWasmRefreshSmallSharedMappingsIfDue(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t MinIntervalNs) noexcept;
void FEXWasmRefreshSmallSharedMappingsIfDueAt(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t MinIntervalNs,
                                             const struct timespec* MonotonicNow) noexcept;

namespace FEX::HLE {
namespace Detail {
// Positive per-thread cache of a completed shared-mapping refresh. A full
// refresh also satisfies a small-only request at the same tuple; the reverse
// is never true. Identity, snapshot, and VFS sequence changes invalidate it.
struct SharedMappingRefreshCompletedTuple final {
  std::atomic<std::uint64_t> AddressSpaceIdentity {0};
  std::atomic<std::uint64_t> SnapshotSeq {0};
  std::atomic<std::uint64_t> VfsWriteSeq {0};
  std::atomic<bool> FullRefreshCompleted {false};
  // Writers already hold SharedRefreshDedupMutex. The VFS sequence alone
  // cannot identify a publication: different address spaces can share it.
  std::atomic<std::uint64_t> Publication {0};

  [[nodiscard]] bool Matches(std::uint64_t Identity, std::uint64_t Snapshot,
                             std::uint64_t Seq, bool SmallOnly) const noexcept {
    const auto Before = Publication.load(std::memory_order_acquire);
    if (!Seq || (Before & 1)) {
      return false;
    }
    const bool Hit = AddressSpaceIdentity.load(std::memory_order_relaxed) == Identity &&
                     SnapshotSeq.load(std::memory_order_relaxed) == Snapshot &&
                     VfsWriteSeq.load(std::memory_order_relaxed) == Seq &&
                     (SmallOnly || FullRefreshCompleted.load(std::memory_order_relaxed));
    std::atomic_signal_fence(std::memory_order_seq_cst);
    return Hit && Publication.load(std::memory_order_relaxed) == Before;
  }

  void Record(std::uint64_t Identity, std::uint64_t Snapshot, std::uint64_t Seq,
              bool FullRefresh) noexcept {
    if (!Seq || Matches(Identity, Snapshot, Seq, !FullRefresh)) {
      return;
    }
    const auto Version = Publication.load(std::memory_order_relaxed);
    Publication.store(Version + 1, std::memory_order_relaxed);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    AddressSpaceIdentity.store(Identity, std::memory_order_relaxed);
    SnapshotSeq.store(Snapshot, std::memory_order_relaxed);
    VfsWriteSeq.store(Seq, std::memory_order_relaxed);
    FullRefreshCompleted.store(FullRefresh, std::memory_order_relaxed);
    Publication.store(Version + 2, std::memory_order_release);
  }
};
} // namespace Detail

// Flush guest-dirty bytes in mappings matching one regular-file range. The
// caller serializes VMA/file mutation; this routine never holds the guest
// memory guard while doing host I/O. Durable controls the final fsync and is
// false for buffered file-copy synchronization. IncludeWritableAuxiliary also
// flushes intersecting writable broker leases; each flush covers its complete
// 4 KiB lease and the broker performs fdatasync. It defaults to false so file
// mutation callers retain their existing chunk-only behavior.
std::uint64_t FEXWasmWriteBackSharedFileRange(
  const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Mappings, std::uint64_t Device, std::uint64_t Inode,
  std::uint64_t FileOffset, std::uint64_t Length, bool Durable, bool IncludeWritableAuxiliary = false) noexcept;
} // namespace FEX::HLE
