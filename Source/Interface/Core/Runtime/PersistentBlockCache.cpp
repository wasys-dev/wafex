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
size_t ReadExactOrPartial(int Fd, uint8_t* Data, size_t Size) noexcept {
  size_t Total = 0;
  while (Total < Size) {
    const ssize_t N = ::read(Fd, Data + Total, Size - Total);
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
    const int Fd = ::open(Path.c_str(), O_RDONLY | O_CLOEXEC);
    if (Fd < 0) {
      return;
    }
    size_t LocalFileBytes = 0;
    struct stat St {};
    if (::fstat(Fd, &St) == 0 && St.st_size > 0) {
      LocalFileBytes = static_cast<size_t>(St.st_size);
    }

    std::vector<std::pair<CacheKey, std::vector<uint8_t>>> Parsed;
    uint64_t LocalCorrupt = 0;
    std::vector<uint8_t> Payload;
    for (;;) {
      RecordHeader Hdr {};
      const size_t GotHdr = ReadExactOrPartial(Fd, reinterpret_cast<uint8_t*>(&Hdr), sizeof(Hdr));
      if (GotHdr == 0) {
        break; // clean EOF
      }
      if (GotHdr < sizeof(Hdr) ||
          std::memcmp(Hdr.Magic, CacheMagic, sizeof(CacheMagic)) != 0 ||
          Hdr.Version != CacheFormatVersion ||
          Hdr.PayloadSize == 0 ||
          Hdr.PayloadSize > Cfg.MaxEntryBytes) {
        ++LocalCorrupt;
        break;
      }
      Payload.resize(Hdr.PayloadSize);
      const size_t GotPayload = ReadExactOrPartial(Fd, Payload.data(), Payload.size());
      if (GotPayload != Payload.size() || HashBytes64(Payload) != Hdr.PayloadHash) {
        ++LocalCorrupt;
        break;
      }
      Parsed.emplace_back(CacheKey {Hdr.KeyHi, Hdr.KeyLo, Hdr.GuestArch},
                          std::vector<uint8_t>(Payload.begin(), Payload.end()));
    }
    ::close(Fd);

    std::lock_guard Lock(Mutex);
    PackFileBytes = LocalFileBytes;
    Counters.CorruptRejections += LocalCorrupt;
    for (auto& [Key, Bytes] : Parsed) {
      InsertMemoryLocked(Key, std::move(Bytes), /*FromDisk=*/true);
    }
  });
}

void PersistentBlockCache::InsertMemoryLocked(const CacheKey& Key, std::vector<uint8_t> Bytes, bool FromDisk) noexcept {
  if (Bytes.size() > Cfg.MaxMemoryBytes || Cfg.MaxEntries == 0) {
    return;
  }
  if (auto It = MemoryEntries.find(Key); It != MemoryEntries.end()) {
    CurrentMemoryBytes -= It->second.Bytes.size();
    CurrentMemoryBytes += Bytes.size();
    It->second.Bytes = std::move(Bytes);
    It->second.UnseenDiskEntry = FromDisk;
    return;
  }
  if (MemoryEntries.size() >= Cfg.MaxEntries || CurrentMemoryBytes + Bytes.size() > Cfg.MaxMemoryBytes) {
    MemoryEntries.clear();
    CurrentMemoryBytes = 0;
  }
  CurrentMemoryBytes += Bytes.size();
  MemoryEntries.emplace(Key, MemEntry {std::move(Bytes), FromDisk});
}

bool PersistentBlockCache::Lookup(uint64_t KeyHi, uint64_t KeyLo, uint32_t GuestArch,
                                  std::vector<uint8_t>& OutBytes) noexcept {
  if (Enabled()) {
    EnsurePackLoaded();
  }
  const CacheKey Key {KeyHi, KeyLo, GuestArch};
  std::lock_guard Lock(Mutex);
  if (auto It = MemoryEntries.find(Key); It != MemoryEntries.end()) {
    OutBytes = It->second.Bytes;
    if (It->second.UnseenDiskEntry) {
      It->second.UnseenDiskEntry = false;
      ++Counters.DiskHits;
    } else {
      ++Counters.MemoryHits;
    }
    return true;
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
  InsertMemoryLocked(Key, std::vector<uint8_t>(Bytes.begin(), Bytes.end()), /*FromDisk=*/false);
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
  }
  const RecordHeader Hdr {
    .Magic = {'W', 'F', 'X', 'P', 'K', '0', '0', '1'},
    .Version = CacheFormatVersion,
    .GuestArch = GuestArch,
    .KeyHi = KeyHi,
    .KeyLo = KeyLo,
    .PayloadHash = HashBytes64(Bytes),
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
