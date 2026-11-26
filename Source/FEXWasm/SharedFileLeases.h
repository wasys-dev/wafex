// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>

namespace FEXCore::CPU {
class WasmGuestFileSource;
class WasmSharedMemoryAccess;

// One registry owns the entire auxiliary memory. The caller serializes its
// operations and keeps the memory alive for every lease. The default arena
// admits verified immutable files. A managed arena admits one pinned writable
// file; with live pages it accepts only growth that leaves every retained
// page's valid span unchanged outside a file-write transaction. EndFileWrite
// may extend an already leased page's valid span after append and refreshes its
// bytes from the pinned file. A shrink transaction is accepted only if every
// live page keeps the same valid span, and refreshes those slots from the
// pinned file before publishing the new size. While empty, it may rebase to the
// current size.
// Its owner must route mutations through the arena and synchronize page writes
// with transaction boundaries and retirement.
class WasmSharedFileLeases final {
public:
  struct Lease {
    uint64_t Token {};
    uint64_t SharedOffset {};
    uint32_t ValidBytes {};
  };

  explicit WasmSharedFileLeases(WasmSharedMemoryAccess& Memory,
                               std::shared_ptr<const WasmGuestFileSource> ManagedFile = {}) noexcept;
  WasmSharedFileLeases(const WasmSharedFileLeases&) = delete;
  WasmSharedFileLeases& operator=(const WasmSharedFileLeases&) = delete;

  [[nodiscard]] int Acquire(uint64_t Owner, int FD, uint64_t FileOffset, Lease& Out) noexcept;
  [[nodiscard]] int AcquireWritable(uint64_t Owner, int FD, uint64_t FileOffset, Lease& Out) noexcept;
  [[nodiscard]] int Flush(uint64_t Owner, uint64_t Token) noexcept;
  [[nodiscard]] int FlushFile(int FD) noexcept;
  [[nodiscard]] int BeginFileWrite(uint64_t Owner, int FD) noexcept;
  [[nodiscard]] int BeginFileShrink(uint64_t Owner, int FD, uint64_t ExpectedSize) noexcept;
  [[nodiscard]] int EndFileWrite(uint64_t Owner) noexcept;
  [[nodiscard]] int Release(uint64_t Owner, uint64_t Token) noexcept;
  void ReleaseOwner(uint64_t Owner) noexcept;

private:
  static constexpr uint64_t GuestPageSize = 4096;

  struct PageKey {
    uint64_t Device {};
    uint64_t Inode {};
    uint64_t FileOffset {};

    [[nodiscard]] bool operator<(const PageKey& Other) const noexcept {
      if (Device != Other.Device) return Device < Other.Device;
      if (Inode != Other.Inode) return Inode < Other.Inode;
      return FileOffset < Other.FileOffset;
    }
  };

  struct PageRecord {
    uint64_t Slot {};
    uint64_t LeaseCount {};
    uint32_t ValidBytes {};
    std::shared_ptr<const WasmGuestFileSource> FileSource;
  };

  struct LeaseRecord {
    uint64_t Owner {};
    PageKey Key;
  };

  struct FileShrinkPlan {
    uint64_t OriginalSize {};
    uint64_t ExpectedSize {};
  };

  using LeaseMap = std::map<uint64_t, LeaseRecord>;

  [[nodiscard]] int RefreshManagedSize(std::optional<uint64_t> ObservedSize) noexcept;
  int FlushPage(const PageKey& Key, const PageRecord& Page) noexcept;
  void ReleaseLease(LeaseMap::iterator It) noexcept;
  void AdvanceToken() noexcept;

  WasmSharedMemoryAccess& Memory;
  std::shared_ptr<const WasmGuestFileSource> ManagedFile;
  std::optional<uint64_t> ManagedSize;
  std::map<PageKey, PageRecord> PagesByKey;
  std::map<uint64_t, PageKey> PagesBySlot;
  LeaseMap Leases;
  uint64_t NextToken {1};
  bool TokensExhausted {};
  std::optional<uint64_t> ActiveFileWriteOwner;
  std::optional<FileShrinkPlan> ActiveFileShrink;
  bool WritebackFrozen {};
};

} // namespace FEXCore::CPU
