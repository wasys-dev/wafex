// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/PersistentBlockCache.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <random>
#include <sys/stat.h>
#include <unistd.h>

namespace FEXCore::CPU {
namespace {

constexpr uint8_t CacheMagic[8] = {'W', 'F', 'X', 'B', 'C', '0', '0', '1'};
constexpr uint32_t CacheFormatVersion = 1;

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

std::atomic<uint64_t> TempSeq {1};

bool WriteAll(int Fd, const uint8_t* Data, size_t Size) noexcept {
  size_t Written = 0;
  while (Written < Size) {
    const ssize_t N = ::write(Fd, Data + Written, Size - Written);
    if (N <= 0) {
      return false;
    }
    Written += static_cast<size_t>(N);
  }
  return true;
}

bool ReadAll(int Fd, uint8_t* Data, size_t Size) noexcept {
  size_t Read = 0;
  while (Read < Size) {
    const ssize_t N = ::read(Fd, Data + Read, Size - Read);
    if (N <= 0) {
      return false;
    }
    Read += static_cast<size_t>(N);
  }
  return true;
}

} // namespace

PersistentBlockCache::PersistentBlockCache(Config Cfg_) : Cfg(std::move(Cfg_)) {
  if (!Cfg.CacheDir.empty()) {
    (void)::mkdir(Cfg.CacheDir.c_str(), 0700);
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

std::string PersistentBlockCache::EntryPath(uint64_t KeyHi, uint64_t KeyLo, uint32_t GuestArch) const {
  char Buf[96];
  std::snprintf(Buf, sizeof(Buf), "/%u_%016llx%016llx.wfxbc",
                GuestArch,
                static_cast<unsigned long long>(KeyHi),
                static_cast<unsigned long long>(KeyLo));
  return Cfg.CacheDir + Buf;
}

bool PersistentBlockCache::ReadDiskEntry(const std::string& Path, uint64_t KeyHi, uint64_t KeyLo,
                                         uint32_t GuestArch, std::vector<uint8_t>& OutBytes) noexcept {
  const int Fd = ::open(Path.c_str(), O_RDONLY | O_CLOEXEC);
  if (Fd < 0) {
    return false;
  }
  RecordHeader Hdr {};
  if (!ReadAll(Fd, reinterpret_cast<uint8_t*>(&Hdr), sizeof(Hdr))) {
    ::close(Fd);
    return false;
  }
  if (std::memcmp(Hdr.Magic, CacheMagic, sizeof(CacheMagic)) != 0 ||
      Hdr.Version != CacheFormatVersion ||
      Hdr.GuestArch != GuestArch ||
      Hdr.KeyHi != KeyHi ||
      Hdr.KeyLo != KeyLo ||
      Hdr.PayloadSize == 0 ||
      Hdr.PayloadSize > Cfg.MaxEntryBytes) {
    ::close(Fd);
    std::lock_guard Lock(Mutex);
    ++Counters.CorruptRejections;
    return false;
  }

  std::vector<uint8_t> Payload(Hdr.PayloadSize);
  const bool Ok = ReadAll(Fd, Payload.data(), Payload.size());
  ::close(Fd);
  if (!Ok) {
    std::lock_guard Lock(Mutex);
    ++Counters.CorruptRejections;
    return false;
  }
  if (HashBytes64(Payload) != Hdr.PayloadHash) {
    std::lock_guard Lock(Mutex);
    ++Counters.CorruptRejections;
    return false;
  }
  OutBytes = std::move(Payload);
  return true;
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
  const CacheKey Key {KeyHi, KeyLo, GuestArch};
  {
    std::lock_guard Lock(Mutex);
    if (auto It = MemoryEntries.find(Key); It != MemoryEntries.end()) {
      OutBytes = It->second;
      ++Counters.MemoryHits;
      return true;
    }
  }
  if (!Enabled()) {
    std::lock_guard Lock(Mutex);
    ++Counters.Misses;
    return false;
  }
  const std::string Path = EntryPath(KeyHi, KeyLo, GuestArch);
  std::vector<uint8_t> Loaded;
  if (!ReadDiskEntry(Path, KeyHi, KeyLo, GuestArch, Loaded)) {
    std::lock_guard Lock(Mutex);
    ++Counters.Misses;
    return false;
  }
  OutBytes = Loaded;
  {
    std::lock_guard Lock(Mutex);
    ++Counters.DiskHits;
    InsertMemoryLocked(Key, std::move(Loaded));
  }
  return true;
}

bool PersistentBlockCache::Store(uint64_t KeyHi, uint64_t KeyLo, uint32_t GuestArch,
                                 std::span<const uint8_t> Bytes) noexcept {
  if (Bytes.empty() || Bytes.size() > Cfg.MaxEntryBytes) {
    return false;
  }
  const CacheKey Key {KeyHi, KeyLo, GuestArch};
  {
    std::lock_guard Lock(Mutex);
    InsertMemoryLocked(Key, std::vector<uint8_t>(Bytes.begin(), Bytes.end()));
    ++Counters.Stores;
  }
  if (!Enabled()) {
    return true;
  }

  const std::string FinalPath = EntryPath(KeyHi, KeyLo, GuestArch);
  thread_local std::mt19937_64 Rng {
      static_cast<uint64_t>(::getpid()) ^
      (reinterpret_cast<uintptr_t>(&FinalPath) * 0x9E3779B97F4A7C15ULL) ^
      (TempSeq.fetch_add(1, std::memory_order_relaxed) * 0xBF58476D1CE4E5B9ULL)};
  std::string TmpPath;
  int Fd = -1;
  for (int Attempt = 0; Attempt < 8; ++Attempt) {
    char RandBuf[20];
    std::snprintf(RandBuf, sizeof(RandBuf), "%016llx", static_cast<unsigned long long>(Rng()));
    TmpPath = FinalPath + ".tmp." + RandBuf;
    Fd = ::open(TmpPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (Fd >= 0) {
      break;
    }
    if (errno != EEXIST) {
      return false;
    }
  }
  if (Fd < 0) {
    return false;
  }
  const RecordHeader Hdr {
    .Magic = {'W', 'F', 'X', 'B', 'C', '0', '0', '1'},
    .Version = CacheFormatVersion,
    .GuestArch = GuestArch,
    .KeyHi = KeyHi,
    .KeyLo = KeyLo,
    .PayloadHash = HashBytes64(Bytes),
    .PayloadSize = static_cast<uint32_t>(Bytes.size()),
    .Reserved = 0,
  };
  const bool Ok = WriteAll(Fd, reinterpret_cast<const uint8_t*>(&Hdr), sizeof(Hdr)) &&
                  WriteAll(Fd, Bytes.data(), Bytes.size());
  ::close(Fd);
  if (!Ok || ::rename(TmpPath.c_str(), FinalPath.c_str()) != 0) {
    (void)::unlink(TmpPath.c_str());
    return false;
  }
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
