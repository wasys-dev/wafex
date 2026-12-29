// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/PersistentBlockCache.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace FEXCore::CPU {
namespace {

constexpr uint8_t CacheMagic[8] = {'W', 'F', 'X', 'P', 'K', '0', '0', '1'};
constexpr uint32_t CacheFormatVersion = 2;

constexpr uint8_t IndexMagic[8] = {'W', 'F', 'X', 'I', 'X', '0', '0', '1'};
constexpr uint32_t IndexFormatVersion = 1;

struct RecordHeader final {
  uint8_t Magic[8];
  uint32_t Version;
  uint32_t GuestArch;
  uint64_t KeyHi;
  uint64_t KeyLo;
  uint64_t PayloadHash;
  uint32_t PayloadSize;
  uint32_t Reserved;
};
static_assert(sizeof(RecordHeader) == 48);

struct IndexHeader final {
  uint8_t Magic[8];
  uint32_t Version;
  uint32_t Reserved;
};
static_assert(sizeof(IndexHeader) == 16);

struct IndexRecord final {
  uint64_t KeyHi;
  uint64_t KeyLo;
  uint64_t PayloadOffset;
  uint64_t PayloadHash;
  uint32_t PayloadSize;
  uint32_t GuestArch;
};
static_assert(sizeof(IndexRecord) == 40);

bool WriteAll(int Fd, const uint8_t* Data, size_t Size, size_t* OutWritten = nullptr) noexcept {
  size_t Written = 0;
  while (Written < Size) {
    const ssize_t N = ::write(Fd, Data + Written, Size - Written);
    if (N < 0 && errno == EINTR) {
      continue;
    }
    if (N <= 0) {
      if (OutWritten != nullptr) {
        *OutWritten = Written;
      }
      return false;
    }
    Written += static_cast<size_t>(N);
  }
  if (OutWritten != nullptr) {
    *OutWritten = Written;
  }
  return true;
}

// Returns number of bytes read (< Size only on EOF or hard error).
size_t PreadExactOrPartial(int Fd, uint8_t* Data, size_t Size, uint64_t Offset) noexcept {
  size_t Total = 0;
  while (Total < Size) {
    const ssize_t N = ::pread(Fd, Data + Total, Size - Total, static_cast<off_t>(Offset + Total));
    if (N < 0 && errno == EINTR) {
      continue;
    }
    if (N <= 0) {
      break;
    }
    Total += static_cast<size_t>(N);
  }
  return Total;
}

} // namespace

PersistentBlockCache::PersistentBlockCache(Config Cfg_) : Cfg(std::move(Cfg_)) {
  if (!Cfg.CacheDir.empty()) {
    (void)::mkdir(Cfg.CacheDir.c_str(), 0700);
  }
}

PersistentBlockCache::~PersistentBlockCache() {
  std::lock_guard Lock(Mutex);
  if (PackReadFd >= 0) {
    ::close(PackReadFd);
    PackReadFd = -1;
  }
  if (PackFd >= 0) {
    ::close(PackFd);
    PackFd = -1;
  }
  if (IndexFd >= 0) {
    ::close(IndexFd);
    IndexFd = -1;
  }
}

PersistentBlockCache& PersistentBlockCache::Default() {
  static PersistentBlockCache Instance = []() {
    Config Cfg;
    if (const char* Env = std::getenv("WAFEX_PERSISTENT_BLOCK_CACHE_DIR"); Env && Env[0] != '\0') {
      Cfg.CacheDir = Env;
    }
    return PersistentBlockCache(std::move(Cfg));
  }();
  return Instance;
}

uint64_t PersistentBlockCache::HashBytes64(std::span<const uint8_t> Data, uint64_t Seed) noexcept {
  uint64_t Hash = Seed;
  for (const uint8_t B : Data) {
    Hash ^= static_cast<uint64_t>(B);
    Hash *= 0x100000001B3ULL;
  }
  return Hash;
}

std::string PersistentBlockCache::PackPath() const {
  return Cfg.CacheDir + "/cache-v1.wfxpack";
}

std::string PersistentBlockCache::IndexPath() const {
  return Cfg.CacheDir + "/cache-v1.wfxidx";
}

void PersistentBlockCache::EnsurePackLoaded() noexcept {
  if (Cfg.CacheDir.empty()) {
    return;
  }
  std::call_once(PackLoadOnce, [this]() noexcept {
    // Parse cache-v1.wfxidx / cache-v1.wfxpack outside Mutex so SMP threads never stall on startup disk I/O.
    const std::string Path = PackPath();
    const int Fd = ::open(Path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (Fd < 0) {
      return;
    }
    size_t LocalFileBytes = 0;
    struct stat St {};
    if (::fstat(Fd, &St) != 0 || !S_ISREG(St.st_mode)) {
      ::close(Fd);
      return;
    }
    if (St.st_size > 0) {
      LocalFileBytes = static_cast<size_t>(St.st_size);
    }
    const uint64_t ScanLimit = (LocalFileBytes < Cfg.MaxPackBytes) ? LocalFileBytes : Cfg.MaxPackBytes;
    std::unordered_map<CacheKey, DiskEntry, CacheKeyHash> LocalIndex;
    uint64_t LocalCorrupt = 0;
    uint64_t ScanStart = 0;
    bool LoadedFromIndex = false;

    // Fast path: single-shot sequential read of companion cache-v1.wfxidx (40 B/entry).
    const std::string IdxPath = IndexPath();
    const int IdxFd = ::open(IdxPath.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (IdxFd >= 0) {
      struct stat IdxSt {};
      const uint64_t MaxIdxBytes =
        sizeof(IndexHeader) + static_cast<uint64_t>(Cfg.MaxEntries) * sizeof(IndexRecord);
      if (::fstat(IdxFd, &IdxSt) == 0 && S_ISREG(IdxSt.st_mode) &&
          IdxSt.st_size >= static_cast<off_t>(sizeof(IndexHeader))) {
        const size_t ReadBytes = static_cast<size_t>(
          static_cast<uint64_t>(IdxSt.st_size) < MaxIdxBytes ? static_cast<uint64_t>(IdxSt.st_size) : MaxIdxBytes);
        std::vector<uint8_t> IdxBuf(ReadBytes);
        const size_t GotIdx = PreadExactOrPartial(IdxFd, IdxBuf.data(), ReadBytes, 0);
        if (GotIdx == ReadBytes && ((GotIdx - sizeof(IndexHeader)) % sizeof(IndexRecord)) == 0) {
          IndexHeader IdxHdr {};
          std::memcpy(&IdxHdr, IdxBuf.data(), sizeof(IdxHdr));
          if (std::memcmp(IdxHdr.Magic, IndexMagic, sizeof(IndexMagic)) == 0 &&
              IdxHdr.Version == IndexFormatVersion) {
            bool IdxOk = true;
            uint64_t MaxIndexedEnd = 0;
            const size_t EstEntries = (IdxBuf.size() - sizeof(IndexHeader)) / sizeof(IndexRecord);
            LocalIndex.reserve(EstEntries < Cfg.MaxEntries ? EstEntries : Cfg.MaxEntries);
            for (size_t Off = sizeof(IndexHeader); Off + sizeof(IndexRecord) <= IdxBuf.size(); Off += sizeof(IndexRecord)) {
              IndexRecord Rec {};
              std::memcpy(&Rec, IdxBuf.data() + Off, sizeof(Rec));
              if (Rec.PayloadSize == 0 ||
                  Rec.PayloadSize > Cfg.MaxEntryBytes ||
                  Rec.PayloadOffset < sizeof(RecordHeader) ||
                  Rec.PayloadOffset > ScanLimit ||
                  Rec.PayloadSize > ScanLimit - Rec.PayloadOffset) {
                IdxOk = false;
                break;
              }
              const CacheKey Key {Rec.KeyHi, Rec.KeyLo, Rec.GuestArch};
              if (Cfg.MaxEntries > 0) {
                const DiskEntry NewEntry {Rec.PayloadOffset, Rec.PayloadSize, Rec.PayloadHash};
                if (LocalIndex.size() < Cfg.MaxEntries) {
                  LocalIndex.insert_or_assign(Key, NewEntry);
                } else if (auto It = LocalIndex.find(Key); It != LocalIndex.end()) {
                  It->second = NewEntry;
                }
              }
              const uint64_t RecEnd = Rec.PayloadOffset + Rec.PayloadSize;
              if (RecEnd > MaxIndexedEnd) {
                MaxIndexedEnd = RecEnd;
              }
            }
            if (IdxOk) {
              ScanStart = MaxIndexedEnd;
              LoadedFromIndex = true;
            }
          }
        }
      }
      ::close(IdxFd);
    }
    if (!LoadedFromIndex) {
      LocalIndex.clear();
      ScanStart = 0;
    }

    // Fast path: single-shot sequential read of cache-v1.wfxpack when within MaxPackBytes
    // so Lookup() never issues per-block pread() syscalls under Mutex.
    std::vector<uint8_t> LocalPackBytes;
    bool LocalPackInMemory = false;
    if (LocalFileBytes > 0 && LocalFileBytes <= Cfg.MaxPackBytes &&
        LocalFileBytes <= Cfg.MaxPreloadPackBytes && ScanLimit == LocalFileBytes) {
      LocalPackBytes.resize(LocalFileBytes);
      if (PreadExactOrPartial(Fd, LocalPackBytes.data(), LocalFileBytes, 0) == LocalFileBytes) {
        LocalPackInMemory = true;
      } else {
        LocalPackBytes.clear();
        LocalPackBytes.shrink_to_fit();
      }
    }

    // Scan either the full pack (index missing/corrupt) or ONLY trailing unindexed records.
    uint64_t Pos = ScanStart;
    while (Pos < ScanLimit) {
      if (ScanLimit - Pos < sizeof(RecordHeader)) {
        ++LocalCorrupt;
        break;
      }
      RecordHeader Hdr {};
      if (LocalPackInMemory) {
        std::memcpy(&Hdr, LocalPackBytes.data() + Pos, sizeof(Hdr));
      } else {
        const size_t GotHdr = PreadExactOrPartial(Fd, reinterpret_cast<uint8_t*>(&Hdr), sizeof(Hdr), Pos);
        if (GotHdr != sizeof(Hdr)) {
          ++LocalCorrupt;
          break;
        }
      }
      const uint64_t PayloadOffset = Pos + sizeof(Hdr);
      if (std::memcmp(Hdr.Magic, CacheMagic, sizeof(CacheMagic)) != 0 ||
          Hdr.Version != CacheFormatVersion ||
          Hdr.PayloadSize == 0 ||
          Hdr.PayloadSize > Cfg.MaxEntryBytes ||
          Hdr.PayloadSize > ScanLimit - PayloadOffset) {
        ++LocalCorrupt;
        break;
      }
      const CacheKey Key {Hdr.KeyHi, Hdr.KeyLo, Hdr.GuestArch};
      if (Cfg.MaxEntries > 0 && (LocalIndex.size() < Cfg.MaxEntries || LocalIndex.find(Key) != LocalIndex.end())) {
        LocalIndex.insert_or_assign(Key, DiskEntry {PayloadOffset, Hdr.PayloadSize, Hdr.PayloadHash});
      }
      Pos = PayloadOffset + Hdr.PayloadSize;
    }

    if (LocalPackInMemory) {
      ::close(Fd);
    }
    std::lock_guard Lock(Mutex);
    PackReadFd = LocalPackInMemory ? -1 : Fd;
    ReadAheadOffset = 0;
    ReadAheadLen = 0;
    PackBytes = std::move(LocalPackBytes);
    PackLoadedInMemory = LocalPackInMemory;
    PackFileBytes = LocalFileBytes;
    Counters.CorruptRejections += LocalCorrupt;
    DiskIndex = std::move(LocalIndex);
  });
}

void PersistentBlockCache::AppendIndexLocked(uint64_t KeyHi, uint64_t KeyLo, uint32_t GuestArch,
                                             uint64_t PayloadOffset, uint64_t PayloadHash,
                                             uint32_t PayloadSize) noexcept {
  if (IndexFd < 0) {
    const std::string IdxPath = IndexPath();
    const int Fd = ::open(IdxPath.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    if (Fd < 0) {
      return;
    }
    struct stat IdxSt {};
    if (::fstat(Fd, &IdxSt) != 0 || !S_ISREG(IdxSt.st_mode)) {
      ::close(Fd);
      return;
    }
    if (IdxSt.st_size == 0 && PayloadOffset != sizeof(RecordHeader)) {
      // .wfxpack already has earlier unindexed records; creating a partial
      // .wfxidx starting here would cause EnsurePackLoaded() to skip them.
      ::close(Fd);
      return;
    }
    IndexFd = Fd;
    if (IdxSt.st_size == 0) {
      const IndexHeader IdxHdr {
        .Magic = {'W', 'F', 'X', 'I', 'X', '0', '0', '1'},
        .Version = IndexFormatVersion,
        .Reserved = 0,
      };
      if (!WriteAll(IndexFd, reinterpret_cast<const uint8_t*>(&IdxHdr), sizeof(IdxHdr))) {
        (void)::ftruncate(IndexFd, 0);
        ::close(IndexFd);
        IndexFd = -1;
        return;
      }
    }
  }
  const IndexRecord Rec {
    .KeyHi = KeyHi,
    .KeyLo = KeyLo,
    .PayloadOffset = PayloadOffset,
    .PayloadHash = PayloadHash,
    .PayloadSize = PayloadSize,
    .GuestArch = GuestArch,
  };
  (void)WriteAll(IndexFd, reinterpret_cast<const uint8_t*>(&Rec), sizeof(Rec));
}

void PersistentBlockCache::InsertMemoryLocked(const CacheKey& Key, std::vector<uint8_t> Bytes) noexcept {
  if (Bytes.size() > Cfg.MaxMemoryBytes || Cfg.MaxEntries == 0) {
    return;
  }
  if (auto It = MemoryEntries.find(Key); It != MemoryEntries.end()) {
    CurrentMemoryBytes -= It->second.size();
    CurrentMemoryBytes += Bytes.size();
    It->second = std::move(Bytes);
    return;
  }
  if (MemoryEntries.size() >= Cfg.MaxEntries || CurrentMemoryBytes + Bytes.size() > Cfg.MaxMemoryBytes) {
    MemoryEntries.clear();
    CurrentMemoryBytes = 0;
  }
  CurrentMemoryBytes += Bytes.size();
  MemoryEntries.emplace(Key, std::move(Bytes));
}

bool PersistentBlockCache::Lookup(uint64_t KeyHi, uint64_t KeyLo, uint32_t GuestArch,
                                  std::vector<uint8_t>& OutBytes) noexcept {
  if (Enabled()) {
    EnsurePackLoaded();
  }
  const CacheKey Key {KeyHi, KeyLo, GuestArch};
  std::lock_guard Lock(Mutex);
  if (auto It = MemoryEntries.find(Key); It != MemoryEntries.end()) {
    OutBytes = It->second;
    ++Counters.MemoryHits;
    return true;
  }
  if (PackLoadedInMemory || PackReadFd >= 0) {
    if (auto DiskIt = DiskIndex.find(Key); DiskIt != DiskIndex.end()) {
      const DiskEntry Entry = DiskIt->second;
      if (PackLoadedInMemory) {
        const bool InPreload =
          Entry.PayloadOffset <= PackBytes.size() &&
          Entry.PayloadSize <= PackBytes.size() - Entry.PayloadOffset;
        if (InPreload) {
          const std::span<const uint8_t> View {PackBytes.data() + Entry.PayloadOffset, Entry.PayloadSize};
          if (HashBytes64(View) != Entry.PayloadHash) {
            DiskIndex.erase(DiskIt);
            ++Counters.CorruptRejections;
            ++Counters.Misses;
            return false;
          }
          OutBytes.assign(View.begin(), View.end());
          if (Cfg.MaxEntries != 0 && OutBytes.size() <= Cfg.MaxMemoryBytes) {
            InsertMemoryLocked(Key, OutBytes);
          }
          ++Counters.DiskHits;
          return true;
        }
        // Entries appended via Store() after EnsurePackLoaded() live past PackBytes;
        // fall through to PackReadFd instead of falsely rejecting them as corrupt.
        if (PackReadFd < 0) {
          DiskIndex.erase(DiskIt);
          ++Counters.CorruptRejections;
          ++Counters.Misses;
          return false;
        }
      }
      if (Entry.PayloadSize <= ReadAheadCapacity) {
        if (ReadAheadBuf.empty()) {
          ReadAheadBuf.resize(ReadAheadCapacity);
        }
        const bool InWindow =
          Entry.PayloadOffset >= ReadAheadOffset &&
          Entry.PayloadOffset - ReadAheadOffset <= ReadAheadLen &&
          Entry.PayloadSize <= ReadAheadLen - static_cast<size_t>(Entry.PayloadOffset - ReadAheadOffset);
        size_t ViewOffset = 0;
        bool HaveBytes = false;
        if (InWindow) {
          ViewOffset = static_cast<size_t>(Entry.PayloadOffset - ReadAheadOffset);
          HaveBytes = true;
        } else {
          ReadAheadOffset = Entry.PayloadOffset;
          ReadAheadLen = PreadExactOrPartial(PackReadFd, ReadAheadBuf.data(), ReadAheadBuf.size(), ReadAheadOffset);
          HaveBytes = ReadAheadLen >= Entry.PayloadSize;
        }
        if (!HaveBytes) {
          DiskIndex.erase(DiskIt);
          ++Counters.CorruptRejections;
          ++Counters.Misses;
          return false;
        }
        const std::span<const uint8_t> View {ReadAheadBuf.data() + ViewOffset, Entry.PayloadSize};
        if (HashBytes64(View) != Entry.PayloadHash) {
          DiskIndex.erase(DiskIt);
          ++Counters.CorruptRejections;
          ++Counters.Misses;
          return false;
        }
        OutBytes.assign(View.begin(), View.end());
        if (Cfg.MaxEntries != 0 && OutBytes.size() <= Cfg.MaxMemoryBytes) {
          InsertMemoryLocked(Key, OutBytes);
        }
        ++Counters.DiskHits;
        return true;
      }
      OutBytes.resize(Entry.PayloadSize);
      const size_t Got = PreadExactOrPartial(PackReadFd, OutBytes.data(), Entry.PayloadSize, Entry.PayloadOffset);
      if (Got != Entry.PayloadSize || HashBytes64(OutBytes) != Entry.PayloadHash) {
        OutBytes.clear();
        DiskIndex.erase(DiskIt);
        ++Counters.CorruptRejections;
        ++Counters.Misses;
        return false;
      }
      if (Cfg.MaxEntries != 0 && OutBytes.size() <= Cfg.MaxMemoryBytes) {
        InsertMemoryLocked(Key, OutBytes);
      }
      ++Counters.DiskHits;
      return true;
    }
  }
  ++Counters.Misses;
  return false;
}

bool PersistentBlockCache::Store(uint64_t KeyHi, uint64_t KeyLo, uint32_t GuestArch,
                                 std::span<const uint8_t> Bytes) noexcept {
  if (Bytes.empty() || Bytes.size() > Cfg.MaxEntryBytes ||
      Bytes.size() > static_cast<size_t>(UINT32_MAX) ||
      Bytes.size() > SIZE_MAX - sizeof(RecordHeader)) {
    return false;
  }
  if (Enabled()) {
    EnsurePackLoaded();
  }
  const CacheKey Key {KeyHi, KeyLo, GuestArch};
  std::lock_guard Lock(Mutex);
  if (Cfg.MaxEntries != 0 && Bytes.size() <= Cfg.MaxMemoryBytes) {
    InsertMemoryLocked(Key, std::vector<uint8_t>(Bytes.begin(), Bytes.end()));
  }
  ++Counters.Stores;
  if (!Enabled()) {
    return true;
  }

  const size_t RecordSize = sizeof(RecordHeader) + Bytes.size();
  if (RecordSize > Cfg.MaxPackBytes || PackFileBytes > Cfg.MaxPackBytes - RecordSize) {
    return false;
  }
  if (PackFd < 0) {
    const std::string Path = PackPath();
    PackFd = ::open(Path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (PackFd < 0) {
      return false;
    }
    struct stat St {};
    if (::fstat(PackFd, &St) == 0 && St.st_size > 0) {
      PackFileBytes = static_cast<size_t>(St.st_size);
    }
    if (PackFileBytes > Cfg.MaxPackBytes - RecordSize) {
      return false;
    }
    if (PackReadFd < 0) {
      const int RdFd = ::open(Path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
      if (RdFd >= 0) {
        struct stat RdSt {};
        if (::fstat(RdFd, &RdSt) == 0 && S_ISREG(RdSt.st_mode)) {
          PackReadFd = RdFd;
        } else {
          ::close(RdFd);
        }
      }
    }
  }
  const uint64_t PayloadHash = HashBytes64(Bytes);
  const RecordHeader Hdr {
    .Magic = {'W', 'F', 'X', 'P', 'K', '0', '0', '1'},
    .Version = CacheFormatVersion,
    .GuestArch = GuestArch,
    .KeyHi = KeyHi,
    .KeyLo = KeyLo,
    .PayloadHash = PayloadHash,
    .PayloadSize = static_cast<uint32_t>(Bytes.size()),
    .Reserved = 0,
  };
  // Single contiguous write() per record minimizes guest syscall & dentry overhead.
  // Use a 4 KiB stack buffer for typical Wasm64 blocks to avoid per-Store heap allocation.
  uint8_t StackRecord[4096];
  std::vector<uint8_t> HeapRecord;
  uint8_t* RecordData = StackRecord;
  if (RecordSize > sizeof(StackRecord)) {
    HeapRecord.resize(RecordSize);
    RecordData = HeapRecord.data();
  }
  std::memcpy(RecordData, &Hdr, sizeof(Hdr));
  std::memcpy(RecordData + sizeof(Hdr), Bytes.data(), Bytes.size());
  const off_t BeforeEnd = ::lseek(PackFd, 0, SEEK_END);
  size_t BytesWritten = 0;
  if (!WriteAll(PackFd, RecordData, RecordSize, &BytesWritten)) {
    // Only truncate our own partial write; never clobber bytes appended by another process.
    if (BeforeEnd >= 0) {
      const off_t NowEnd = ::lseek(PackFd, 0, SEEK_END);
      if (NowEnd == BeforeEnd + static_cast<off_t>(BytesWritten)) {
        (void)::ftruncate(PackFd, BeforeEnd);
      }
    }
    return false;
  }
  const off_t AfterEnd = ::lseek(PackFd, 0, SEEK_END);
  ReadAheadOffset = 0;
  ReadAheadLen = 0;
  if (BeforeEnd >= 0 && AfterEnd == BeforeEnd + static_cast<off_t>(RecordSize)) {
    const uint64_t PayloadOffset = static_cast<uint64_t>(BeforeEnd) + sizeof(RecordHeader);
    PackFileBytes = static_cast<size_t>(AfterEnd);
    if (Cfg.MaxEntries > 0) {
      const DiskEntry NewEntry {PayloadOffset, static_cast<uint32_t>(Bytes.size()), PayloadHash};
      if (DiskIndex.size() < Cfg.MaxEntries) {
        DiskIndex.insert_or_assign(Key, NewEntry);
      } else if (auto It = DiskIndex.find(Key); It != DiskIndex.end()) {
        It->second = NewEntry;
      }
    }
    AppendIndexLocked(KeyHi, KeyLo, GuestArch, PayloadOffset, PayloadHash, static_cast<uint32_t>(Bytes.size()));
  } else if (AfterEnd >= 0) {
    // Another process interleaved between BeforeEnd and AfterEnd: omit appending to .wfxidx
    // so the next EnsurePackLoaded() catch-up scan indexes the exact record offset cleanly.
    PackFileBytes = static_cast<size_t>(AfterEnd);
  }
  return true;
}

void PersistentBlockCache::ClearMemory() noexcept {
  std::lock_guard Lock(Mutex);
  MemoryEntries.clear();
  CurrentMemoryBytes = 0;
  ReadAheadOffset = 0;
  ReadAheadLen = 0;
}

PersistentBlockCache::Stats PersistentBlockCache::GetStats() const noexcept {
  std::lock_guard Lock(Mutex);
  return Counters;
}

} // namespace FEXCore::CPU
