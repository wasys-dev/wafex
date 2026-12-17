// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Runtime/GuestBacking.h"

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>
#include <cstddef>
#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace FEXCore::CPU {
class FEX_DEFAULT_VISIBILITY WasmGuestSharedFileChunk final {
public:
  static constexpr std::uint64_t GuestPageSize = 4096;
  static constexpr std::size_t DirtyWordCount = GuestPageSize / (sizeof(std::uint64_t) * 8);

  struct DirtyPageSnapshot {
    std::uint64_t Generation {};
    std::array<std::byte, GuestPageSize> Bytes {};
    std::array<std::uint64_t, DirtyWordCount> DirtyBytes {};
  };

  [[nodiscard]] bool HasDirtyPages() const noexcept {
    return DirtyPageCount.load(std::memory_order_acquire) != 0;
  }
  [[nodiscard]] std::uint32_t GetDirtyPageCount() const noexcept {
    return DirtyPageCount.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::shared_ptr<const WasmGuestFileSource> GetWritableFileSource(std::uint64_t FileOffset) const noexcept;

  // The caller holds WasmGuestMemoryGuard for all dirty-state methods. These
  // methods take the chunk mutex only while touching metadata/backing bytes;
  // callers must release both locks before file I/O.
  void MarkDirtyRange(std::uint64_t FileOffset, std::uint64_t Length) noexcept;
  [[nodiscard]] bool SnapshotDirtyRange(std::uint64_t PageFileOffset, std::uint64_t ByteOffset, std::uint64_t Length,
                                        DirtyPageSnapshot& Snapshot) const noexcept;
  void CompleteDirtyWriteback(std::uint64_t PageFileOffset, const DirtyPageSnapshot& Snapshot,
                              std::uint64_t ByteOffset, std::uint64_t WrittenLength) noexcept;

private:
  friend class WasmGuestSharedFileBacking;
  friend class WasmGuestAddressSpace;

  struct PageState {
    bool Initialized {};
    std::uint64_t DirtyGeneration {};
    std::array<std::uint64_t, DirtyWordCount> DirtyBytes {};
    std::shared_ptr<const WasmGuestFileSource> WritableFileSource;
  };

  WasmGuestSharedFileChunk(std::uint64_t BaseFileOffset, std::uint64_t HostPageSize, std::shared_ptr<WasmGuestBacking> Backing);
  // The address space holds a guest memory reader through validation and
  // commit. Serialize competing stores and the clean-to-dirty transition
  // with the chunk mutex. Never perform file I/O under either lock.
  bool TryStorePage(std::uint64_t FileOffset, std::uint64_t HostAddress, const FileBackingDetail::PageStore& Store,
                    std::atomic<std::uint64_t>& DirtyChunkCount) noexcept;
  bool MarkPageDirtyLocked(PageState& Page, std::uint64_t Begin, std::uint64_t End) noexcept;
  void UpdateDirtyPageCountOnClearLocked(bool WasDirty, const PageState& Page) noexcept;

  const std::uint64_t BaseFileOffset;
  const std::uint64_t HostPageSize;
  std::shared_ptr<WasmGuestBacking> Backing;
  mutable std::mutex Mutex;
  std::vector<PageState> Pages;
  std::atomic<std::uint32_t> DirtyPageCount {0};
};

// Per-address-space cache for FEX-managed MAP_SHARED regular-file pages.
// Entries are weak: a file chunk exists only while some published mapping
// retains it as its backing owner.
class FEX_DEFAULT_VISIBILITY WasmGuestSharedFileBacking final {
public:
  struct PageView {
    std::shared_ptr<WasmGuestSharedFileChunk> Owner;
    std::uint64_t HostAddress;
  };

  // Callers must not hold WasmGuestMemoryGuard: an uninitialized page may
  // require file I/O, and this method acquires the guard only for publication.
  // ValidBytes == 0 initializes a zero page without performing file I/O.
  std::optional<PageView>
  AcquirePage(const std::shared_ptr<const WasmGuestFileSource>& FileSource, std::uint64_t FileOffset, std::uint32_t ValidBytes) noexcept;

  // Keep every live chunk for this file alive across a size-change transaction.
  // Call before changing the host file; the output may allocate and returns a
  // negative errno on failure.
  int CollectFileChunks(std::uint64_t Device, std::uint64_t Inode,
                        std::vector<std::shared_ptr<WasmGuestSharedFileChunk>>& Out) noexcept;

  // Retain just the host chunks intersecting the half-open file byte range.
  // As for full-file collection, perform the lookup before starting file I/O.
  int CollectFileChunksInRange(std::uint64_t Device, std::uint64_t Inode, std::uint64_t Begin, std::uint64_t End,
                               std::vector<std::shared_ptr<WasmGuestSharedFileChunk>>& Out) noexcept;

  // Update only pages that have already been populated in the retained chunks.
  // Callers must hold WasmGuestMemoryGuard so mmap writes, truncate commits,
  // and cache updates cannot race the byte copies.
  void UpdateInitializedBytes(std::span<const std::shared_ptr<WasmGuestSharedFileChunk>> FileChunks,
                              std::uint64_t FileOffset, std::span<const std::byte> Bytes) noexcept;

  // Merge host readback into initialized pages without replacing guest-dirty
  // bytes or clearing their dirty state. Callers hold WasmGuestMemoryGuard.
  void MergeInitializedBytesPreservingDirty(std::span<const std::shared_ptr<WasmGuestSharedFileChunk>> FileChunks,
                                             std::uint64_t FileOffset, std::span<const std::byte> Bytes) noexcept;

  // Zero an initialized file range by walking retained chunks/pages only.
  // Callers must hold WasmGuestMemoryGuard, like UpdateInitializedBytes.
  void ZeroInitializedRange(std::span<const std::shared_ptr<WasmGuestSharedFileChunk>> FileChunks,
                            std::uint64_t FileBegin, std::uint64_t FileEnd) noexcept;

  // Discard pages temporarily initialized while preparing an unpublished
  // file-growth overlay. The range must be guest-page aligned and is used
  // after a failed/short transaction or to retire the unused prepared suffix.
  // Callers hold WasmGuestMemoryGuard.
  void ResetInitializedPages(std::span<const std::shared_ptr<WasmGuestSharedFileChunk>> FileChunks,
                             std::uint64_t FileBegin, std::uint64_t FileEnd) noexcept;
  // Allocation-free rollback form used when preparing the page-owner list
  // itself failed. It visits only this file's already-published weak entries.
  void ResetPreparedFileGrowth(std::uint64_t Device, std::uint64_t Inode,
                               std::uint64_t FileBegin, std::uint64_t FileEnd) noexcept;

  // Commit the cache effects of a successful truncate. All chunks and their
  // owners must have been collected before the host file is changed. This does
  // not allocate and must run while guest memory accesses are excluded.
  void CommitFileSizeChange(std::span<const std::shared_ptr<WasmGuestSharedFileChunk>> FileChunks,
                            std::uint64_t OldSize, std::uint64_t NewSize, std::uint64_t RoundedNewSize,
                            bool ZeroNewlyExposedBytes) noexcept;

private:
  struct CacheKey {
    std::uint64_t Device;
    std::uint64_t Inode;
    std::uint64_t BaseFileOffset;

    [[nodiscard]] bool operator<(const CacheKey& Other) const noexcept {
      if (Device != Other.Device) {
        return Device < Other.Device;
      }
      if (Inode != Other.Inode) {
        return Inode < Other.Inode;
      }
      return BaseFileOffset < Other.BaseFileOffset;
    }
  };

  std::mutex Mutex;
  std::uint64_t HostPageSize {};
  std::map<CacheKey, std::weak_ptr<WasmGuestSharedFileChunk>> Chunks;
};
} // namespace FEXCore::CPU
