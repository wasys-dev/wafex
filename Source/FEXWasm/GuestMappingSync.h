// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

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
  std::uint64_t AddressSpaceIdentity {};
  std::uint64_t SnapshotSeq {};
  std::uint64_t VfsWriteSeq {};
  bool FullRefreshCompleted {};

  [[nodiscard]] bool Matches(std::uint64_t Identity, std::uint64_t Snapshot,
                             std::uint64_t Seq, bool SmallOnly) const noexcept {
    return Seq != 0 && AddressSpaceIdentity == Identity && SnapshotSeq == Snapshot &&
           VfsWriteSeq == Seq && (SmallOnly || FullRefreshCompleted);
  }

  void Record(std::uint64_t Identity, std::uint64_t Snapshot, std::uint64_t Seq,
              bool FullRefresh) noexcept {
    if (Seq == 0) {
      return;
    }
    if (AddressSpaceIdentity != Identity || SnapshotSeq != Snapshot || VfsWriteSeq != Seq) {
      AddressSpaceIdentity = Identity;
      SnapshotSeq = Snapshot;
      VfsWriteSeq = Seq;
      FullRefreshCompleted = FullRefresh;
    } else if (FullRefresh) {
      FullRefreshCompleted = true;
    }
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
