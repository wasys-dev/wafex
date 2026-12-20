// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace FEXCore::CPU {

/**
 * @brief Bounded, corruption-safe cross-execve cache for compiled Wasm64 block modules.
 *
 * Keyed by a 128-bit digest (KeyHi, KeyLo) over guest code bytes, RIP, and guest mode,
 * tagged with GuestArch. Entries are persisted atomically via temp-file + rename when
 * a cache directory is configured (WAFEX_PERSISTENT_BLOCK_CACHE_DIR), allowing repeated
 * short-lived /FEX invocations (e.g. posix_spawnp /bin/busybox) to reuse compiled
 * Wasm64 module artifacts across processes.
 */
class PersistentBlockCache final {
public:
  struct Config final {
    std::string CacheDir;
    size_t MaxEntryBytes = 4u * 1024u * 1024u;
    size_t MaxMemoryBytes = 64u * 1024u * 1024u;
    size_t MaxPackBytes = 512u * 1024u * 1024u;
    // Cap eager full-pack preload at 32 MiB; larger packs stream via the 256 KiB read-ahead buffer
    // to avoid duplicating hundreds of MiB per FEX process in multi-process Wine/Blender runs.
    size_t MaxPreloadPackBytes = 32u * 1024u * 1024u;
    size_t MaxEntries = 65536u;
  };

  struct Stats final {
    uint64_t MemoryHits = 0;
    uint64_t DiskHits = 0;
    uint64_t Misses = 0;
    uint64_t Stores = 0;
    uint64_t CorruptRejections = 0;
  };

  PersistentBlockCache() = default;
  explicit PersistentBlockCache(Config Cfg);
  ~PersistentBlockCache();
  PersistentBlockCache(const PersistentBlockCache&) = delete;
  PersistentBlockCache& operator=(const PersistentBlockCache&) = delete;

  /**
   * @brief Lazily initialized process-wide cache configured from
   *        WAFEX_PERSISTENT_BLOCK_CACHE_DIR (disabled when unset/empty).
   */
  static PersistentBlockCache& Default();

  static uint64_t HashBytes64(std::span<const uint8_t> Data, uint64_t Seed = 0xCBF29CE484222325ULL) noexcept;

  bool Enabled() const noexcept { return !Cfg.CacheDir.empty(); }
  size_t MaxEntryBytes() const noexcept { return Cfg.MaxEntryBytes; }

  bool Lookup(uint64_t KeyHi, uint64_t KeyLo, uint32_t GuestArch,
              std::vector<uint8_t>& OutBytes) noexcept;

  bool Store(uint64_t KeyHi, uint64_t KeyLo, uint32_t GuestArch,
             std::span<const uint8_t> Bytes) noexcept;

  void ClearMemory() noexcept;

  Stats GetStats() const noexcept;

private:
  struct CacheKey final {
    uint64_t Hi = 0;
    uint64_t Lo = 0;
    uint32_t GuestArch = 0;
    bool operator==(const CacheKey& Other) const noexcept = default;
  };

  struct CacheKeyHash final {
    size_t operator()(const CacheKey& K) const noexcept {
      return static_cast<size_t>(K.Hi ^ (K.Lo * 0x9E3779B97F4A7C15ULL) ^ (uint64_t{K.GuestArch} << 32));
    }
  };

  struct DiskEntry final {
    uint64_t PayloadOffset = 0;
    uint32_t PayloadSize = 0;
    uint64_t PayloadHash = 0;
  };

  std::string PackPath() const;
  std::string IndexPath() const;
  void EnsurePackLoaded() noexcept;
  void InsertMemoryLocked(const CacheKey& Key, std::vector<uint8_t> Bytes) noexcept;
  void AppendIndexLocked(uint64_t KeyHi, uint64_t KeyLo, uint32_t GuestArch,
                         uint64_t PayloadOffset, uint64_t PayloadHash, uint32_t PayloadSize) noexcept;

  Config Cfg;
  mutable std::mutex Mutex;
  std::once_flag PackLoadOnce;
  std::unordered_map<CacheKey, std::vector<uint8_t>, CacheKeyHash> MemoryEntries;
  std::unordered_map<CacheKey, DiskEntry, CacheKeyHash> DiskIndex;
  static constexpr size_t ReadAheadCapacity = 256u * 1024u;
  std::vector<uint8_t> PackBytes;
  std::vector<uint8_t> ReadAheadBuf;
  uint64_t ReadAheadOffset = 0;
  size_t ReadAheadLen = 0;
  bool PackLoadedInMemory = false;
  size_t CurrentMemoryBytes = 0;
  size_t PackFileBytes = 0;
  int PackReadFd = -1;
  int PackFd = -1;
  int IndexFd = -1;
  Stats Counters {};
};

} // namespace FEXCore::CPU
