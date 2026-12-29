// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/PersistentBlockCache.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

void RemoveDirContents(const std::string& Dir) {
  DIR* D = ::opendir(Dir.c_str());
  if (!D) {
    return;
  }
  while (dirent* Ent = ::readdir(D)) {
    const std::string Name = Ent->d_name;
    if (Name == "." || Name == "..") {
      continue;
    }
    const std::string Path = Dir + "/" + Name;
    (void)::unlink(Path.c_str());
  }
  ::closedir(D);
  (void)::rmdir(Dir.c_str());
}

int CountTempFiles(const std::string& Dir) {
  DIR* D = ::opendir(Dir.c_str());
  if (!D) {
    return 0;
  }
  int Count = 0;
  while (dirent* Ent = ::readdir(D)) {
    const std::string Name = Ent->d_name;
    if (Name.find(".tmp.") != std::string::npos) {
      ++Count;
    }
  }
  ::closedir(D);
  return Count;
}

void FlipFirstPayloadByte(const std::string& Dir) {
  const std::string Path = Dir + "/cache-v1.wfxpack";
  const int Fd = ::open(Path.c_str(), O_RDWR);
  assert(Fd >= 0);
  uint8_t Byte = 0;
  const ssize_t R = ::pread(Fd, &Byte, 1, 48); // header is 48 bytes
  assert(R == 1);
  Byte ^= 0xFF;
  const ssize_t W = ::pwrite(Fd, &Byte, 1, 48);
  assert(W == 1);
  ::close(Fd);
}

void AppendGarbageTail(const std::string& Dir) {
  const std::string Path = Dir + "/cache-v1.wfxpack";
  const int Fd = ::open(Path.c_str(), O_WRONLY | O_APPEND);
  assert(Fd >= 0);
  const uint8_t Garbage[11] = {0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
  assert(::write(Fd, Garbage, sizeof(Garbage)) == sizeof(Garbage));
  ::close(Fd);
}

} // namespace

int main() {
  using FEXCore::CPU::PersistentBlockCache;

  // 1. Default() is cleanly disabled when env var is unset.
  assert(!PersistentBlockCache::Default().Enabled());

  char Template[] = "/tmp/wafex-pbc-test-XXXXXX";
  char* RawDir = ::mkdtemp(Template);
  assert(RawDir != nullptr);
  const std::string Dir = RawDir;

  const std::vector<uint8_t> SampleModule = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00, 0xDE, 0xAD, 0xBE, 0xEF};
  constexpr uint64_t KeyHi = 0x1122334455667788ULL;
  constexpr uint64_t KeyLo = 0x99AABBCCDDEEFF00ULL;
  constexpr uint32_t ArchX86 = 1;
  constexpr uint32_t ArchArm64 = 2;

  // 2. Miss -> Store -> Memory Hit.
  {
    PersistentBlockCache Cache({.CacheDir = Dir, .MaxEntryBytes = 1024});
    assert(Cache.Enabled());
    std::vector<uint8_t> Out;
    assert(!Cache.Lookup(KeyHi, KeyLo, ArchX86, Out));
    assert(Cache.Store(KeyHi, KeyLo, ArchX86, SampleModule));
    assert(CountTempFiles(Dir) == 0);
    assert(Cache.Lookup(KeyHi, KeyLo, ArchX86, Out));
    assert(Out == SampleModule);
    assert(!Cache.Lookup(KeyHi, KeyLo, ArchArm64, Out)); // Arch mismatch -> miss
    const auto S = Cache.GetStats();
    assert(S.MemoryHits == 1 && S.Misses == 2 && S.Stores == 1);
  }

  // 3. Fresh instance simulates cross-execve cold reload -> Disk Hit -> promoted to Memory Hit.
  {
    PersistentBlockCache Reloaded({.CacheDir = Dir, .MaxEntryBytes = 1024});
    std::vector<uint8_t> Out;
    assert(Reloaded.Lookup(KeyHi, KeyLo, ArchX86, Out));
    assert(Out == SampleModule);
    assert(Reloaded.Lookup(KeyHi, KeyLo, ArchX86, Out));
    assert(Out == SampleModule);
    const auto S = Reloaded.GetStats();
    assert(S.DiskHits == 1 && S.MemoryHits == 1);
  }

  // 4. MaxEntryBytes rejection.
  {
    PersistentBlockCache Tiny({.CacheDir = Dir, .MaxEntryBytes = 4});
    assert(!Tiny.Store(1, 2, ArchX86, SampleModule));
  }

  // 5. Duplicate-key overwrite: later append wins on reload.
  const std::vector<uint8_t> UpdatedModule = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00, 0xCA, 0xFE, 0xBA, 0xBE};
  {
    PersistentBlockCache Writer({.CacheDir = Dir, .MaxEntryBytes = 1024});
    assert(Writer.Store(KeyHi, KeyLo, ArchX86, UpdatedModule));
    PersistentBlockCache Reloaded({.CacheDir = Dir, .MaxEntryBytes = 1024});
    std::vector<uint8_t> Out;
    assert(Reloaded.Lookup(KeyHi, KeyLo, ArchX86, Out));
    assert(Out == UpdatedModule);
  }

  // 6. Truncated tail crash recovery: valid prefix survives, partial tail rejected cleanly.
  AppendGarbageTail(Dir);
  {
    PersistentBlockCache Recovered({.CacheDir = Dir, .MaxEntryBytes = 1024});
    std::vector<uint8_t> Out;
    assert(Recovered.Lookup(KeyHi, KeyLo, ArchX86, Out));
    assert(Out == UpdatedModule);
    assert(Recovered.GetStats().CorruptRejections == 1);
  }

  // 7. Corruption detection rejects tampered payload cleanly (lazy hash verify on Lookup).
  RemoveDirContents(Dir);
  {
    PersistentBlockCache Seed({.CacheDir = Dir, .MaxEntryBytes = 1024});
    assert(Seed.Store(KeyHi, KeyLo, ArchX86, SampleModule));
  }
  FlipFirstPayloadByte(Dir);
  {
    PersistentBlockCache Verify({.CacheDir = Dir, .MaxEntryBytes = 1024});
    std::vector<uint8_t> Out;
    assert(!Verify.Lookup(KeyHi, KeyLo, ArchX86, Out));
    const auto S = Verify.GetStats();
    assert(S.CorruptRejections == 1 && S.Misses == 1);
  }

  // 8. Companion cache-v1.wfxidx fast-load + (b) trailing unindexed pack record catch-up + (c) corrupt index fallback.
  RemoveDirContents(Dir);
  const std::string IdxPath = Dir + "/cache-v1.wfxidx";
  const std::vector<uint8_t> ModuleA = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00, 0xAA, 0x11};
  const std::vector<uint8_t> ModuleB = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00, 0xBB, 0x22, 0x33};
  const std::vector<uint8_t> ModuleC = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00, 0xCC, 0x44, 0x55, 0x66};
  {
    // Multi-instance concurrent-style append offset correctness (d).
    PersistentBlockCache Writer1({.CacheDir = Dir, .MaxEntryBytes = 1024});
    PersistentBlockCache Writer2({.CacheDir = Dir, .MaxEntryBytes = 1024});
    assert(Writer1.Store(0x101ULL, 0x201ULL, ArchX86, ModuleA));
    assert(Writer2.Store(0x102ULL, 0x202ULL, ArchX86, ModuleB));
    assert(Writer1.Store(0x103ULL, 0x203ULL, ArchX86, ModuleC));
  }
  {
    // (a) Verify cache-v1.wfxidx exists with 16B header + 3 * 40B records.
    const int StatFd = ::open(IdxPath.c_str(), O_RDONLY);
    assert(StatFd >= 0);
    assert(::lseek(StatFd, 0, SEEK_END) == static_cast<off_t>(16 + 3 * 40));
    ::close(StatFd);
    PersistentBlockCache FastLoad({.CacheDir = Dir, .MaxEntryBytes = 1024});
    std::vector<uint8_t> Out;
    assert(FastLoad.Lookup(0x101ULL, 0x201ULL, ArchX86, Out) && Out == ModuleA);
    assert(FastLoad.Lookup(0x102ULL, 0x202ULL, ArchX86, Out) && Out == ModuleB);
    assert(FastLoad.Lookup(0x103ULL, 0x203ULL, ArchX86, Out) && Out == ModuleC);
  }
  {
    // (b) Drop last 40B record from .wfxidx -> trailing unindexed pack record catch-up finds ModuleC.
    assert(::truncate(IdxPath.c_str(), static_cast<off_t>(16 + 2 * 40)) == 0);
    PersistentBlockCache CatchUp({.CacheDir = Dir, .MaxEntryBytes = 1024});
    std::vector<uint8_t> Out;
    assert(CatchUp.Lookup(0x101ULL, 0x201ULL, ArchX86, Out) && Out == ModuleA);
    assert(CatchUp.Lookup(0x102ULL, 0x202ULL, ArchX86, Out) && Out == ModuleB);
    assert(CatchUp.Lookup(0x103ULL, 0x203ULL, ArchX86, Out) && Out == ModuleC);
    assert(CatchUp.GetStats().CorruptRejections == 0);
  }
  {
    // (c) Truncate .wfxidx to partial record -> fallback cleanly to full .wfxpack scan.
    assert(::truncate(IdxPath.c_str(), static_cast<off_t>(16 + 17)) == 0);
    PersistentBlockCache Fallback({.CacheDir = Dir, .MaxEntryBytes = 1024});
    std::vector<uint8_t> Out;
    assert(Fallback.Lookup(0x101ULL, 0x201ULL, ArchX86, Out) && Out == ModuleA);
    assert(Fallback.Lookup(0x102ULL, 0x202ULL, ArchX86, Out) && Out == ModuleB);
    assert(Fallback.Lookup(0x103ULL, 0x203ULL, ArchX86, Out) && Out == ModuleC);
    assert(Fallback.GetStats().CorruptRejections == 0);
  }
  {
    // (c2) Corrupt .wfxidx magic -> fallback cleanly to full .wfxpack scan.
    const int IdxFd = ::open(IdxPath.c_str(), O_RDWR);
    assert(IdxFd >= 0);
    const uint8_t BadMagic[4] = {'X', 'X', 'X', 'X'};
    assert(::pwrite(IdxFd, BadMagic, sizeof(BadMagic), 0) == static_cast<ssize_t>(sizeof(BadMagic)));
    ::close(IdxFd);
    PersistentBlockCache BadIdxFallback({.CacheDir = Dir, .MaxEntryBytes = 1024});
    std::vector<uint8_t> Out;
    assert(BadIdxFallback.Lookup(0x101ULL, 0x201ULL, ArchX86, Out) && Out == ModuleA);
    assert(BadIdxFallback.Lookup(0x102ULL, 0x202ULL, ArchX86, Out) && Out == ModuleB);
    assert(BadIdxFallback.Lookup(0x103ULL, 0x203ULL, ArchX86, Out) && Out == ModuleC);
    assert(BadIdxFallback.GetStats().CorruptRejections == 0);
  }

  // 9. 256 KiB sliding read-ahead buffer: sequential hits, backward/jump refill,
  //    >256 KiB direct pread fallback, and invalidation after Store() overwrite / ClearMemory().
  RemoveDirContents(Dir);
  {
    const std::vector<uint8_t> BigModule(300u * 1024u, 0x5A);
    std::vector<std::vector<uint8_t>> SmallModules;
    SmallModules.reserve(6);
    for (size_t I = 0; I < 6; ++I) {
      std::vector<uint8_t> M(1024u, static_cast<uint8_t>(0x10 + I));
      M[0] = static_cast<uint8_t>(I);
      SmallModules.push_back(std::move(M));
    }
    PersistentBlockCache Seed({.CacheDir = Dir, .MaxEntryBytes = 4u * 1024u * 1024u});
    for (size_t I = 0; I < 6; ++I) {
      assert(Seed.Store(0x900ULL + I, 0xA00ULL + I, ArchX86, SmallModules[I]));
    }
    assert(Seed.Store(0x999ULL, 0xAAAULL, ArchX86, BigModule));

    // Disable full-pack preload & memory cache so every Lookup exercises PackReadFd + ReadAheadBuf.
    PersistentBlockCache Stream({
      .CacheDir = Dir,
      .MaxEntryBytes = 4u * 1024u * 1024u,
      .MaxMemoryBytes = 0,
      .MaxPreloadPackBytes = 0,
    });
    std::vector<uint8_t> Out;
    // Sequential reads share the 256 KiB window.
    for (size_t I = 0; I < 6; ++I) {
      assert(Stream.Lookup(0x900ULL + I, 0xA00ULL + I, ArchX86, Out));
      assert(Out == SmallModules[I]);
    }
    // Backward jump refills read-ahead cleanly.
    assert(Stream.Lookup(0x900ULL, 0xA00ULL, ArchX86, Out) && Out == SmallModules[0]);
    assert(Stream.Lookup(0x905ULL, 0xA05ULL, ArchX86, Out) && Out == SmallModules[5]);
    // >256 KiB entry falls back to direct pread.
    assert(Stream.Lookup(0x999ULL, 0xAAAULL, ArchX86, Out) && Out == BigModule);
    // Invalidation after Store() overwrite and ClearMemory().
    const std::vector<uint8_t> Replaced(1024u, 0xE7);
    assert(Stream.Store(0x900ULL, 0xA00ULL, ArchX86, Replaced));
    assert(Stream.Lookup(0x900ULL, 0xA00ULL, ArchX86, Out) && Out == Replaced);
    Stream.ClearMemory();
    assert(Stream.Lookup(0x900ULL, 0xA00ULL, ArchX86, Out) && Out == Replaced);
    assert(Stream.Lookup(0x903ULL, 0xA03ULL, ArchX86, Out) && Out == SmallModules[3]);
    assert(Stream.GetStats().DiskHits == 12 && Stream.GetStats().CorruptRejections == 0);
  }

  // Regression: Store() appended after eager preload must remain readable via
  // PackReadFd after ClearMemory() without triggering false CorruptRejections,
  // and MaxPackBytes must be enforced against existing on-disk pack size on open.
  RemoveDirContents(Dir);
  {
    const std::vector<uint8_t> SeedBytes(128u, 0x3C);
    const std::vector<uint8_t> PostLoadBytes(256u, 0x5A);
    {
      PersistentBlockCache Seed({.CacheDir = Dir});
      assert(Seed.Store(0xB01ULL, 0xC01ULL, ArchX86, SeedBytes));
    }
    {
      PersistentBlockCache Preloaded({.CacheDir = Dir});
      std::vector<uint8_t> Out;
      assert(Preloaded.Lookup(0xB01ULL, 0xC01ULL, ArchX86, Out) && Out == SeedBytes);
      assert(Preloaded.Store(0xB02ULL, 0xC02ULL, ArchX86, PostLoadBytes));
      Preloaded.ClearMemory();
      assert(Preloaded.Lookup(0xB02ULL, 0xC02ULL, ArchX86, Out) && Out == PostLoadBytes);
      assert(Preloaded.Lookup(0xB01ULL, 0xC01ULL, ArchX86, Out) && Out == SeedBytes);
      const auto S = Preloaded.GetStats();
      assert(S.CorruptRejections == 0 && S.DiskHits == 3);
    }
    {
      PersistentBlockCache Capped({
        .CacheDir = Dir,
        .MaxPackBytes = 48u + SeedBytes.size() + 48u + PostLoadBytes.size() + 16u,
      });
      const std::vector<uint8_t> ExtraBytes(64u, 0x77);
      assert(!Capped.Store(0xB03ULL, 0xC03ULL, ArchX86, ExtraBytes));
    }
  }

  // Regression: missing .wfxidx + Store() onto an existing .wfxpack must not
  // create a partial index that orphans earlier records on reload.
  RemoveDirContents(Dir);
  {
    const std::vector<uint8_t> FirstBytes(96u, 0xA5);
    const std::vector<uint8_t> SecondBytes(112u, 0x5A);
    {
      PersistentBlockCache Seed({.CacheDir = Dir});
      assert(Seed.Store(0xD01ULL, 0xE01ULL, ArchX86, FirstBytes));
    }
    const std::string IdxFile = Dir + "/cache-v1.wfxidx";
    assert(::unlink(IdxFile.c_str()) == 0);
    {
      PersistentBlockCache AfterIdxLoss({.CacheDir = Dir});
      assert(AfterIdxLoss.Store(0xD02ULL, 0xE02ULL, ArchX86, SecondBytes));
    }
    PersistentBlockCache Reloaded({.CacheDir = Dir});
    std::vector<uint8_t> Out;
    assert(Reloaded.Lookup(0xD01ULL, 0xE01ULL, ArchX86, Out) && Out == FirstBytes);
    assert(Reloaded.Lookup(0xD02ULL, 0xE02ULL, ArchX86, Out) && Out == SecondBytes);
    assert(Reloaded.GetStats().CorruptRejections == 0);
  }

  RemoveDirContents(Dir);
  std::printf("[PASS] PersistentBlockCache\n");
  return 0;
}
