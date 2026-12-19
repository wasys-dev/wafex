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

bool WriteAll(int Fd, const uint8_t* Data, size_t Size) noexcept {
  size_t Written = 0;
  while (Written < Size) {
    const ssize_t N = ::write(Fd, Data + Written, Size - Written);
    if (N < 0 && errno == EINTR) {
      continue;
    }
    if (N <= 0) {
      return false;
    }
    Written += static_cast<size_t>(N);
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

void PersistentBlockCache::EnsurePackLoaded() noexcept {
  if (Cfg.CacheDir.empty()) {
    return;
  }
  std::call_once(PackLoadOnce, [this]() noexcept {
    // Parse cache-v1.wfxpack outside Mutex so SMP threads never stall on startup disk I/O.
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
    const size_t ScanLimit = (LocalFileBytes < Cfg.MaxPackBytes) ? LocalFileBytes : Cfg.MaxPackBytes;
    // Lazy DiskIndex: scan only 48-byte RecordHeaders via pread(); verify PayloadHash on Lookup().
    std::unordered_map<CacheKey, DiskEntry, CacheKeyHash> LocalIndex;
    uint64_t LocalCorrupt = 0;
    uint64_t Pos = 0;
    while (Pos < ScanLimit) {
      if (ScanLimit - Pos < sizeof(RecordHeader)) {
        ++LocalCorrupt;
        break;
      }
      RecordHeader Hdr {};
      const size_t GotHdr = PreadExactOrPartial(Fd, reinterpret_cast<uint8_t*>(&Hdr), sizeof(Hdr), Pos);
      if (GotHdr != sizeof(Hdr)) {
        ++LocalCorrupt;
        break;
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

    std::lock_guard Lock(Mutex);
    PackReadFd = Fd;
    PackFileBytes = LocalFileBytes;
    Counters.CorruptRejections += LocalCorrupt;
    DiskIndex = std::move(LocalIndex);
  });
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
  if (PackReadFd >= 0) {
    if (auto DiskIt = DiskIndex.find(Key); DiskIt != DiskIndex.end()) {
      const DiskEntry Entry = DiskIt->second;
      std::vector<uint8_t> Buf(Entry.PayloadSize);
      const size_t Got = PreadExactOrPartial(PackReadFd, Buf.data(), Entry.PayloadSize, Entry.PayloadOffset);
      if (Got != Entry.PayloadSize || HashBytes64(Buf) != Entry.PayloadHash) {
        DiskIndex.erase(DiskIt);
        ++Counters.CorruptRejections;
        ++Counters.Misses;
        return false;
      }
      OutBytes = Buf;
      InsertMemoryLocked(Key, std::move(Buf));
      ++Counters.DiskHits;
      return true;
    }
  }
  ++Counters.Misses;
  return false;
}

bool PersistentBlockCache::Store(uint64_t KeyHi, uint64_t KeyLo, uint32_t GuestArch,
                                 std::span<const uint8_t> Bytes) noexcept {
  if (Bytes.empty() || Bytes.size() > Cfg.MaxEntryBytes) {
    return false;
  }
  if (Enabled()) {
    EnsurePackLoaded();
  }
  const CacheKey Key {KeyHi, KeyLo, GuestArch};
  std::lock_guard Lock(Mutex);
  InsertMemoryLocked(Key, std::vector<uint8_t>(Bytes.begin(), Bytes.end()));
  ++Counters.Stores;
  if (!Enabled()) {
    return true;
  }

  const size_t RecordSize = sizeof(RecordHeader) + Bytes.size();
  if (PackFileBytes + RecordSize > Cfg.MaxPackBytes) {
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
  std::vector<uint8_t> Record(RecordSize);
  std::memcpy(Record.data(), &Hdr, sizeof(Hdr));
  std::memcpy(Record.data() + sizeof(Hdr), Bytes.data(), Bytes.size());
  if (!WriteAll(PackFd, Record.data(), Record.size())) {
    (void)::ftruncate(PackFd, static_cast<off_t>(PackFileBytes));
    return false;
  }
  const uint64_t PayloadOffset = static_cast<uint64_t>(PackFileBytes) + sizeof(RecordHeader);
  if (Cfg.MaxEntries > 0 && (DiskIndex.size() < Cfg.MaxEntries || DiskIndex.find(Key) != DiskIndex.end())) {
    DiskIndex.insert_or_assign(Key, DiskEntry {PayloadOffset, static_cast<uint32_t>(Bytes.size()), PayloadHash});
  }
  PackFileBytes += Record.size();
  return true;
}

void PersistentBlockCache::ClearMemory() noexcept {
  std::lock_guard Lock(Mutex);
  MemoryEntries.clear();
  CurrentMemoryBytes = 0;
}

PersistentBlockCache::Stats PersistentBlockCache::GetStats() const noexcept {
  std::lock_guard Lock(Mutex);
  return Counters;
}

} // namespace FEXCore::CPU
