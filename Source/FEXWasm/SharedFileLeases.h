// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <map>
#include <memory>

namespace FEXCore::CPU {
class WasmGuestFileSource;
class WasmSharedMemoryAccess;

// Private broker-owned read-only staging leases for fs-verity-protected
// regular-file pages. This loads data into auxiliary memory; it does not
// publish guest VMAs or integrate with mmap. One registry owns the entire
// auxiliary memory. The caller must serialize its operations and keep the
// memory alive for every lease.
class WasmSharedFileLeases final {
public:
  struct Lease {
    uint64_t Token {};
    uint64_t SharedOffset {};
    uint32_t ValidBytes {};
  };

  explicit WasmSharedFileLeases(WasmSharedMemoryAccess& Memory) noexcept;
  WasmSharedFileLeases(const WasmSharedFileLeases&) = delete;
  WasmSharedFileLeases& operator=(const WasmSharedFileLeases&) = delete;

  // Admission requires successful fs-verity proof on the retained file source.
  [[nodiscard]] int Acquire(uint64_t Owner, int FD, uint64_t FileOffset, Lease& Out) noexcept;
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

  using LeaseMap = std::map<uint64_t, LeaseRecord>;

  void ReleaseLease(LeaseMap::iterator It) noexcept;
  void AdvanceToken() noexcept;

  WasmSharedMemoryAccess& Memory;
  std::map<PageKey, PageRecord> PagesByKey;
  std::map<uint64_t, PageKey> PagesBySlot;
  LeaseMap Leases;
  uint64_t NextToken {1};
  bool TokensExhausted {};
};

} // namespace FEXCore::CPU
