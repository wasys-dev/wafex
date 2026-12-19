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
  DIR* D = ::opendir(Dir.c_str());
  assert(D != nullptr);
  while (dirent* Ent = ::readdir(D)) {
    const std::string Name = Ent->d_name;
    if (Name.size() > 6 && Name.substr(Name.size() - 6) == ".wfxbc") {
      const std::string Path = Dir + "/" + Name;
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
  }
  ::closedir(D);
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

  // 5. Corruption detection rejects tampered payload cleanly.
  FlipFirstPayloadByte(Dir);
  {
    PersistentBlockCache Verify({.CacheDir = Dir, .MaxEntryBytes = 1024});
    std::vector<uint8_t> Out;
    assert(!Verify.Lookup(KeyHi, KeyLo, ArchX86, Out));
    const auto S = Verify.GetStats();
    assert(S.CorruptRejections == 1 && S.Misses == 1);
  }

  RemoveDirContents(Dir);
  std::printf("[PASS] PersistentBlockCache\n");
  return 0;
}
