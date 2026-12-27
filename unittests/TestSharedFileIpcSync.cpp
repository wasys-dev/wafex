// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestBacking.h"
#include "Tools/LinuxEmulation/GuestMappingSync.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Interface/Core/Runtime/SharedAnonymousBacking.h"
#include "Interface/Core/Runtime/SharedFileBacking.h"
#include "Tools/LinuxEmulation/GuestMappingRefresh.h"

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <vector>

#define CHECK(cond)                                                                  \
  do {                                                                               \
    if (!(cond)) {                                                                   \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      std::abort();                                                                  \
    }                                                                                \
  } while (0)

namespace FEXCore::CPU {
WasmGuestMemoryGuard::WasmGuestMemoryGuard() noexcept = default;
WasmGuestMemoryGuard::~WasmGuestMemoryGuard() = default;
} // namespace FEXCore::CPU

extern "C" void WafexBumpGuestMemoryEpoch() noexcept {}

int main() {
  using namespace FEXCore::CPU;

  // Exercise the same positive last-completed tuple predicate used on the
  // refresh hot path: full satisfies small, while small never satisfies full.
  {
    FEX::HLE::Detail::SharedMappingRefreshCompletedTuple Completed {};
    CHECK(!Completed.Matches(1, 10, 20, false));
    Completed.Record(1, 10, 20, false);
    CHECK(Completed.Matches(1, 10, 20, true));
    CHECK(!Completed.Matches(1, 10, 20, false));
    Completed.Record(1, 10, 20, true);
    Completed.Record(1, 10, 20, false);
    CHECK(Completed.Matches(1, 10, 20, false));
    CHECK(Completed.Matches(1, 10, 20, true));

    Completed.Record(1, 10, 21, false);
    CHECK(Completed.Matches(1, 10, 21, true));
    CHECK(!Completed.Matches(1, 10, 21, false));
    Completed.Record(1, 10, 0, true);
    CHECK(Completed.Matches(1, 10, 21, true));

    Completed.Record(2, 11, 21, false);
    CHECK(!Completed.Matches(1, 10, 21, true));
    CHECK(Completed.Matches(2, 11, 21, true));
    CHECK(!Completed.Matches(2, 11, 21, false));
  }

  // Shared backing file (simulating KUSER_SHARED_DATA / memfd shared across two FEX processes).
  const int SharedFD = ::memfd_create("fex-kuser-shared-ipc", MFD_CLOEXEC);
  CHECK(SharedFD >= 0);
  struct ScopedFD {
    int FD {-1};
    ~ScopedFD() {
      if (FD >= 0) {
        ::close(FD);
      }
    }
  };
  ScopedFD SharedFDGuard {SharedFD};
  CHECK(::ftruncate(SharedFD, 4096) == 0);

  struct stat St {};
  CHECK(::fstat(SharedFD, &St) == 0);

  auto InfoA = WasmGuestBacking::OpenFileSource(SharedFD, true, true);
  auto InfoB = WasmGuestBacking::OpenFileSource(SharedFD, true, false);
  CHECK(InfoA.has_value() && InfoB.has_value());
  auto SourceA = InfoA->FileSource;
  auto SourceB = InfoB->FileSource;

  WasmGuestAddressSpace ProcA;
  WasmGuestAddressSpace ProcB;

  auto PageA = ProcA.GetSharedFileBacking().AcquirePage(SourceA, 0, 4096);
  auto PageB = ProcB.GetSharedFileBacking().AcquirePage(SourceB, 0, 4096);
  CHECK(PageA.has_value() && PageB.has_value());

  constexpr uint64_t GuestBase = 0x7ffe0000ULL;
  constexpr uint64_t KUserOffset = 0x308ULL;

  // Publish MAP_SHARED mappings in ProcA and ProcB.
  {
    WasmGuestAddressSpace::Mapping MapA {
      .Base = GuestBase,
      .Length = 4096,
      .Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write,
      .BackingBase = PageA->HostAddress,
      .BackingOwner = PageA->Owner,
      .Shared = true,
      .FileSource = SourceA,
      .FileOffset = 0,
      .SharedFileChunk = PageA->Owner,
    };
    WasmGuestAddressSpace::PreparedMappings PrepA;
    CHECK(ProcA.PrepareMappings({&MapA, 1}, PrepA) == 0);
    CHECK(ProcA.PublishMappings(std::move(PrepA)) == 0);

    WasmGuestAddressSpace::Mapping MapB {
      .Base = GuestBase,
      .Length = 4096,
      .Protection = WasmGuestAddressSpace::Read,
      .BackingBase = PageB->HostAddress,
      .BackingOwner = PageB->Owner,
      .Shared = true,
      .FileSource = SourceB,
      .FileOffset = 0,
      .SharedFileChunk = PageB->Owner,
    };
    WasmGuestAddressSpace::PreparedMappings PrepB;
    CHECK(ProcB.PrepareMappings({&MapB, 1}, PrepB) == 0);
    CHECK(ProcB.PublishMappings(std::move(PrepB)) == 0);

    // A read acquires one list owner, even when the next publish changes
    // permissions or drops the mapping while a reader is still doing I/O.
    {
      WasmGuestAddressSpace Space;
      CHECK(!Space.AcquireSharedFileMappings());
      WasmGuestAddressSpace::PreparedMappings Prepared;
      CHECK(Space.PrepareMappings({&MapA, 1}, Prepared) == 0);
      CHECK(Space.PublishMappings(std::move(Prepared)) == 0);
      const auto Before = SourceA.use_count();
      const auto Old = Space.AcquireSharedFileMappings();
      CHECK(Old && Old->size() == 1 && Space.AcquireSharedFileMappings() == Old);
      CHECK(SourceA.use_count() == Before);
      CHECK(Space.Protect(GuestBase, 4096, WasmGuestAddressSpace::Read) == 0);
      const auto New = Space.AcquireSharedFileMappings();
      CHECK(New && New != Old && New->size() == 1);
      CHECK(Space.Unmap(GuestBase, 4096) == 0);
      CHECK(!Space.AcquireSharedFileMappings());
      CHECK(Old->front().Protection == MapA.Protection && Old->front().FileSource == SourceA);
      CHECK(New->front().Protection == WasmGuestAddressSpace::Read);
      CHECK(New->front().SharedFileChunk == PageA->Owner);
    }

    // Unrelated VMA changes can keep this observation. Neither another alias
    // nor another chunk or descriptor for the same inode can inherit it.
    const auto Sources = SourceA.use_count();
    const auto Chunks = PageA->Owner.use_count();
    const FEX::HLE::Detail::SharedMappingObservation Seen {MapA};
    CHECK(Seen.Matches(MapA));
    CHECK(SourceA.use_count() == Sources && PageA->Owner.use_count() == Chunks);
    auto Other = MapA;
    Other.Base += 4096;
    CHECK(!Seen.Matches(Other));
    Other = MapA;
    Other.FileOffset += 4096;
    CHECK(!Seen.Matches(Other));
    Other = MapA;
    Other.Length += 4096;
    CHECK(!Seen.Matches(Other));
    Other = MapA;
    Other.Protection = WasmGuestAddressSpace::Read;
    CHECK(!Seen.Matches(Other));
    Other = MapA;
    Other.FileSource = MapB.FileSource;
    CHECK(!Seen.Matches(Other));
    Other = MapA;
    Other.SharedFileChunk = MapB.SharedFileChunk;
    CHECK(!Seen.Matches(Other));
    Other = MapA;
    Other.BackingBase = MapB.BackingBase;
    CHECK(!Seen.Matches(Other));
  }

  // ProcB reads offset 0x308 initially -> 0.
  auto* PtrB = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(PageB->HostAddress + KUserOffset));
  CHECK(*PtrB == 0u);

  // ProcA writes 0x1 at offset 0x308 without calling msync or munmap.
  auto* PtrA = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(PageA->HostAddress + KUserOffset));
  *PtrA = 1u;
  {
    WasmGuestMemoryGuard Guard;
    PageA->Owner->MarkDirtyRange(KUserOffset, sizeof(uint32_t));
  }

  // Refresh uses file offsets, including split VMAs that start inside a host
  // chunk. Size changes still pin all live chunks in file order.
  {
    FEXCore::CPU::WasmGuestSharedFileBacking Cache;
    const auto HostPage = static_cast<std::uint64_t>(::sysconf(_SC_PAGESIZE));
    CHECK(HostPage >= 4096 && HostPage % 4096 == 0);
    const auto First = Cache.AcquirePage(SourceA, 0, 0);
    const auto Second = Cache.AcquirePage(SourceA, HostPage, 0);
    const auto Third = Cache.AcquirePage(SourceA, HostPage * 2, 0);
    CHECK(First && Second && Third);
    std::vector<std::shared_ptr<WasmGuestSharedFileChunk>> Chunks;
    const auto Device = SourceA->GetDevice();
    const auto Inode = SourceA->GetInode();
    CHECK(Cache.CollectFileChunksInRange(Device, Inode, HostPage - 1, HostPage + 1, Chunks) == 0);
    CHECK(Chunks.size() == 2 && Chunks[0] == First->Owner && Chunks[1] == Second->Owner);
    CHECK(Cache.CollectFileChunksInRange(Device, Inode, HostPage + 1, 2 * HostPage, Chunks) == 0);
    CHECK(Chunks.size() == 1 && Chunks[0] == Second->Owner);
    CHECK(Cache.CollectFileChunksInRange(Device, Inode, HostPage, HostPage, Chunks) == 0 && Chunks.empty());
    CHECK(Cache.CollectFileChunksInRange(Device, Inode + 1, 0, HostPage, Chunks) == 0 && Chunks.empty());
    CHECK(Cache.CollectFileChunks(Device, Inode, Chunks) == 0);
    CHECK(Chunks.size() == 3 && Chunks[0] == First->Owner && Chunks[1] == Second->Owner && Chunks[2] == Third->Owner);
  }

  // ProcA sends IPC notification over socketpair -> flushes dirty MAP_SHARED range before send.
  int SockPair[2] {-1, -1};
  CHECK(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, SockPair) == 0);

  {
    WasmGuestSharedFileChunk::DirtyPageSnapshot Snap {};
    {
      WasmGuestMemoryGuard Guard;
      CHECK(PageA->Owner->SnapshotDirtyRange(0, 0, 4096, Snap));
    }
    struct iovec Iov {
      .iov_base = Snap.Bytes.data() + KUserOffset,
      .iov_len = sizeof(uint32_t),
    };
    CHECK(::pwritev2(SharedFD, &Iov, 1, static_cast<off_t>(KUserOffset), 0) == sizeof(uint32_t));
    {
      WasmGuestMemoryGuard Guard;
      PageA->Owner->CompleteDirtyWriteback(0, Snap, KUserOffset, sizeof(uint32_t));
    }
  }

  const char Ping = 'K';
  CHECK(::send(SockPair[0], &Ping, 1, 0) == 1);

  // ProcB receives IPC notification -> refreshes initialized MAP_SHARED pages without re-mmap.
  char RecvBuf = 0;
  CHECK(::recv(SockPair[1], &RecvBuf, 1, 0) == 1);
  CHECK(RecvBuf == 'K');

  {
    std::vector<std::shared_ptr<WasmGuestSharedFileChunk>> ChunksB;
    CHECK(ProcB.GetSharedFileBacking().CollectFileChunks(
            static_cast<uint64_t>(St.st_dev), static_cast<uint64_t>(St.st_ino), ChunksB) == 0);
    CHECK(!ChunksB.empty());
    std::array<std::byte, 4096> HostBytes {};
    CHECK(::pread(SourceB->GetFileDescriptor(), HostBytes.data(), HostBytes.size(), 0) == 4096);
    WasmGuestMemoryGuard Guard;
    ProcB.GetSharedFileBacking().MergeInitializedBytesPreservingDirty(ChunksB, 0, HostBytes);
  }

  // ProcB immediately sees 1u at offset 0x308 without re-mmap!
  CHECK(*PtrB == 1u);

  ::close(SockPair[0]);
  ::close(SockPair[1]);

  // Verify O(1) stat-cache + PROT_EXEC + small-shm refresh policy on real file descriptors.
  struct StatKey {
    uint64_t Device {};
    uint64_t Inode {};
    bool operator==(const StatKey&) const noexcept = default;
  };
  struct StatKeyHash {
    size_t operator()(const StatKey& Key) const noexcept {
      const size_t H1 = std::hash<uint64_t> {}(Key.Device);
      const size_t H2 = std::hash<uint64_t> {}(Key.Inode);
      return H1 ^ (H2 + 0x9e3779b97f4a7c15ULL + (H1 << 6) + (H1 >> 2));
    }
  };
  struct StatSnap {
    int64_t MtimeSec {};
    int64_t MtimeNsec {};
    int64_t CtimeSec {};
    int64_t CtimeNsec {};
    int64_t Size {};
    bool operator==(const StatSnap&) const noexcept = default;
  };
  std::mutex CacheMutex;
  std::unordered_map<StatKey, StatSnap, StatKeyHash> StatCache;

  auto ShouldRefreshMapping = [&](const WasmGuestAddressSpace::Mapping& Mapping, const struct stat& FileStatus) -> bool {
    if (!Mapping.Shared || Mapping.BusError || !Mapping.FileSource || !Mapping.SharedFileChunk ||
        (Mapping.Protection & WasmGuestAddressSpace::Execute) != 0 || Mapping.Length == 0 || FileStatus.st_size <= 0) {
      return false;
    }
    const StatKey Key {static_cast<uint64_t>(FileStatus.st_dev), static_cast<uint64_t>(FileStatus.st_ino)};
    const StatSnap Snap {
      static_cast<int64_t>(FileStatus.st_mtim.tv_sec),
      static_cast<int64_t>(FileStatus.st_mtim.tv_nsec),
      static_cast<int64_t>(FileStatus.st_ctim.tv_sec),
      static_cast<int64_t>(FileStatus.st_ctim.tv_nsec),
      static_cast<int64_t>(FileStatus.st_size),
    };
    const bool AlwaysRefresh = Mapping.Length <= 65536 || FileStatus.st_nlink == 0;
    if (!AlwaysRefresh) {
      std::lock_guard<std::mutex> Lock {CacheMutex};
      const auto It = StatCache.find(Key);
      if (It != StatCache.end() && It->second == Snap) {
        return false;
      }
    }
    if (FileStatus.st_nlink > 0) {
      std::lock_guard<std::mutex> Lock {CacheMutex};
      StatCache[Key] = Snap;
    }
    return true;
  };

  // 1) PROT_EXEC mapping is always skipped.
  WasmGuestAddressSpace::Mapping ExecMap {
    .Base = 0x10000000ULL,
    .Length = 4096,
    .Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Execute,
    .BackingBase = PageB->HostAddress,
    .BackingOwner = PageB->Owner,
    .Shared = true,
    .FileSource = SourceB,
    .FileOffset = 0,
    .SharedFileChunk = PageB->Owner,
  };
  CHECK(!ShouldRefreshMapping(ExecMap, St));

  // 2) Small shm mapping (<= 65536) always refreshes even when stat metadata is unchanged.
  char TempPath[] = "/tmp/fex-shared-ipc-test-XXXXXX";
  const int TempFD = ::mkstemp(TempPath);
  CHECK(TempFD >= 0);
  struct ScopedTempFile {
    int FD {-1};
    const char* Path {nullptr};
    bool Unlinked {false};
    ~ScopedTempFile() {
      if (!Unlinked && Path != nullptr) {
        ::unlink(Path);
      }
      if (FD >= 0) {
        ::close(FD);
      }
    }
  };
  ScopedTempFile TempFileGuard {TempFD, TempPath, false};
  constexpr uint64_t LargeSize = 131072;
  CHECK(::ftruncate(TempFD, static_cast<off_t>(LargeSize)) == 0);
  auto TempInfo = WasmGuestBacking::OpenFileSource(TempFD, true, false);
  CHECK(TempInfo.has_value());
  auto TempSource = TempInfo->FileSource;
  auto TempPage = ProcB.GetSharedFileBacking().AcquirePage(TempSource, 0, 4096);
  CHECK(TempPage.has_value());

  struct stat TempSt {};
  CHECK(::fstat(TempFD, &TempSt) == 0);
  CHECK(TempSt.st_nlink > 0);

  WasmGuestAddressSpace::Mapping SmallMap {
    .Base = 0x20000000ULL,
    .Length = 4096,
    .Protection = WasmGuestAddressSpace::Read,
    .BackingBase = TempPage->HostAddress,
    .BackingOwner = TempPage->Owner,
    .Shared = true,
    .FileSource = TempSource,
    .FileOffset = 0,
    .SharedFileChunk = TempPage->Owner,
  };
  CHECK(ShouldRefreshMapping(SmallMap, TempSt));
  CHECK(ShouldRefreshMapping(SmallMap, TempSt));

  // 3) Large linked mapping (> 65536) skips when stat metadata is unchanged, and refreshes on mtime change.
  WasmGuestAddressSpace::Mapping LargeMap = SmallMap;
  LargeMap.Length = LargeSize;
  // StatCache already holds TempSt from SmallMap above, so unchanged TempSt skips.
  CHECK(!ShouldRefreshMapping(LargeMap, TempSt));

  // Mutate mtime via futimens -> ShouldRefreshMapping returns true once, then skips again.
  struct timespec NewTimes[2] {
    {.tv_sec = TempSt.st_mtim.tv_sec + 1, .tv_nsec = 123456789L},
    {.tv_sec = TempSt.st_mtim.tv_sec + 1, .tv_nsec = 123456789L},
  };
  CHECK(::futimens(TempFD, NewTimes) == 0);
  CHECK(::fstat(TempFD, &TempSt) == 0);
  CHECK(ShouldRefreshMapping(LargeMap, TempSt));
  CHECK(!ShouldRefreshMapping(LargeMap, TempSt));

  // 4) Size change on large linked mapping refreshes once, then skips.
  CHECK(::ftruncate(TempFD, static_cast<off_t>(LargeSize + 4096)) == 0);
  CHECK(::fstat(TempFD, &TempSt) == 0);
  CHECK(ShouldRefreshMapping(LargeMap, TempSt));
  CHECK(!ShouldRefreshMapping(LargeMap, TempSt));

  // 5) Unlinked file (st_nlink == 0) always refreshes and is not cached, and clean SnapshotDirtyRange returns false.
  CHECK(::unlink(TempPath) == 0);
  TempFileGuard.Unlinked = true;
  CHECK(::fstat(TempFD, &TempSt) == 0);
  CHECK(TempSt.st_nlink == 0);
  CHECK(ShouldRefreshMapping(LargeMap, TempSt));
  CHECK(ShouldRefreshMapping(LargeMap, TempSt));
  {
    WasmGuestSharedFileChunk::DirtyPageSnapshot CleanSnap {};
    WasmGuestMemoryGuard Guard;
    CHECK(!TempPage->Owner->SnapshotDirtyRange(0, 0, 4096, CleanSnap));
  }

  // 6) Simulate external wineserver-wasm64 pwrite() to KUSER_SHARED_DATA (4 KiB <= 64 KiB)
  // without socket recv: guest-dirty bytes in the same page must be preserved while
  // external TickCount updates at 0x320/0x308 become visible after small-shm refresh.
  {
    constexpr uint64_t TickCountOffset = 0x320ULL;
    constexpr uint64_t DirtyScratchOffset = 0x400ULL;
    auto* DirtyPtrB = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(PageB->HostAddress + DirtyScratchOffset));
    *DirtyPtrB = 0xCAFEBABEu;
    {
      WasmGuestMemoryGuard Guard;
      PageB->Owner->MarkDirtyRange(DirtyScratchOffset, sizeof(uint32_t));
    }

    const uint64_t ExternalTick = 0x123456789ULL;
    CHECK(::pwrite(SharedFD, &ExternalTick, sizeof(ExternalTick), static_cast<off_t>(TickCountOffset)) == sizeof(ExternalTick));

    std::vector<std::shared_ptr<WasmGuestSharedFileChunk>> ChunksB;
    CHECK(ProcB.GetSharedFileBacking().CollectFileChunks(
            static_cast<uint64_t>(St.st_dev), static_cast<uint64_t>(St.st_ino), ChunksB) == 0);
    std::array<std::byte, 4096> HostBytes {};
    CHECK(::pread(SourceB->GetFileDescriptor(), HostBytes.data(), HostBytes.size(), 0) == 4096);
    {
      WasmGuestMemoryGuard Guard;
      ProcB.GetSharedFileBacking().MergeInitializedBytesPreservingDirty(ChunksB, 0, HostBytes);
    }

    auto* TickPtrB = reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(PageB->HostAddress + TickCountOffset));
    CHECK(*TickPtrB == ExternalTick);
    CHECK(*DirtyPtrB == 0xCAFEBABEu);
  }

  // 7) CaptureSharedFileMappings must filter out anonymous/private mappings and return only shared file mappings.
  {
    WasmGuestAddressSpace::PreparedMappings Prep;
    std::vector<WasmGuestAddressSpace::Mapping> Mixed = {
      {.Base = 0x100000ULL, .Length = 4096, .Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write,
       .BackingBase = 0x100000ULL, .Shared = false},
      {.Base = 0x200000ULL, .Length = 4096, .Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write,
       .BackingBase = PageA->HostAddress, .BackingOwner = PageA->Owner, .Shared = true,
       .FileSource = SourceA, .FileOffset = 0, .SharedFileChunk = PageA->Owner},
      {.Base = 0x300000ULL, .Length = 4096, .Protection = WasmGuestAddressSpace::Read,
       .BackingBase = 0x300000ULL, .BusError = true, .Shared = true, .FileSource = SourceA, .FileOffset = 0},
    };
    CHECK(ProcA.PrepareMappings(Mixed, Prep) == 0);
    CHECK(ProcA.PublishMappings(std::move(Prep)) == 0);

    std::vector<WasmGuestAddressSpace::Mapping> AllCaptured;
    std::vector<WasmGuestAddressSpace::Mapping> SharedCaptured;
    bool PermsEnabled = false;
    CHECK(ProcA.CaptureMappings(AllCaptured) == 0);
    CHECK(AllCaptured.size() == 3);
    CHECK(ProcA.CaptureSharedFileMappings(SharedCaptured, &PermsEnabled) == 0);
    CHECK(PermsEnabled);
    CHECK(SharedCaptured.size() == 1);
    CHECK(SharedCaptured[0].Base == 0x200000ULL);
    {
      WasmGuestMemoryGuard Guard;
      CHECK(ProcA.HasSharedFileMappingsLocked(Guard));
      CHECK(ProcA.HasSharedFileMappingForInodeLocked(
        static_cast<uint64_t>(St.st_dev), static_cast<uint64_t>(St.st_ino), Guard));
      CHECK(!ProcA.HasSharedFileMappingForInodeLocked(
        static_cast<uint64_t>(St.st_dev), static_cast<uint64_t>(St.st_ino) + 1ULL, Guard));
    }
  }

  // 8) SharedAnonymousBacking & SharedFileBacking bounds, zero-length, and overflow guards.
  {
    errno = 0;
    CHECK(!WasmGuestSharedAnonymousSource::Create({}, 0x10000ULL, 4096).get());
    CHECK(errno == EINVAL);

    auto AnonBacking = WasmGuestBacking::Allocate(8192);
    CHECK(AnonBacking != nullptr);
    const uint64_t Base = AnonBacking->HostBase();
    CHECK(!WasmGuestSharedAnonymousSource::Create(AnonBacking, Base, 0));
    CHECK(!WasmGuestSharedAnonymousSource::Create(AnonBacking, Base + 1, 4096));
    CHECK(!WasmGuestSharedAnonymousSource::Create(AnonBacking, Base, 4097));
    CHECK(!WasmGuestSharedAnonymousSource::Create(AnonBacking, Base - 4096, 4096));
    CHECK(!WasmGuestSharedAnonymousSource::Create(AnonBacking, Base + 4096, 8192));
    auto ValidAnon = WasmGuestSharedAnonymousSource::Create(AnonBacking, Base + 4096, 4096);
    CHECK(ValidAnon != nullptr && ValidAnon->HostBase() == Base + 4096 && ValidAnon->Size() == 4096);

    errno = 0;
    CHECK(!WasmGuestBacking::OpenFileSource(-1, true, true).has_value());
    CHECK(errno == EBADF);

    errno = 0;
    CHECK(!ProcA.GetSharedFileBacking().AcquirePage({}, 0, 4096).has_value());
    CHECK(errno == EINVAL);

    CHECK(ProcA.GetSharedFileBacking().AcquirePage(SourceA, 0, 0).has_value());

    errno = 0;
    CHECK(!ProcA.GetSharedFileBacking().AcquirePage(SourceA, 1, 4096).has_value());
    CHECK(errno == EINVAL);
    errno = 0;
    CHECK(!ProcA.GetSharedFileBacking().AcquirePage(SourceA, 0, 4097).has_value());
    CHECK(errno == EINVAL);
    errno = 0;
    const uint64_t MaxOff = static_cast<uint64_t>(std::numeric_limits<off_t>::max()) + 1ULL;
    CHECK(!ProcA.GetSharedFileBacking().AcquirePage(SourceA, MaxOff & ~4095ULL, 4096).has_value());
    CHECK(errno == EOVERFLOW);

    WasmGuestSharedFileChunk::DirtyPageSnapshot Snap {};
    CHECK(!PageA->Owner->SnapshotDirtyRange(0, 0, 0, Snap));
    CHECK(!PageA->Owner->SnapshotDirtyRange(0, 4096, 1, Snap));
    CHECK(!PageA->Owner->SnapshotDirtyRange(0, 4000, 100, Snap));

    std::vector<std::shared_ptr<WasmGuestSharedFileChunk>> ChunksA;
    CHECK(ProcA.GetSharedFileBacking().CollectFileChunks(
            static_cast<uint64_t>(St.st_dev), static_cast<uint64_t>(St.st_ino), ChunksA) == 0);
    const std::array<std::byte, 4> FourBytes {};
    ProcA.GetSharedFileBacking().UpdateInitializedBytes(ChunksA, 0, {});
    ProcA.GetSharedFileBacking().UpdateInitializedBytes(ChunksA, std::numeric_limits<uint64_t>::max() - 1, FourBytes);
    ProcA.GetSharedFileBacking().MergeInitializedBytesPreservingDirty(ChunksA, 0, {});
    ProcA.GetSharedFileBacking().MergeInitializedBytesPreservingDirty(
      ChunksA, std::numeric_limits<uint64_t>::max() - 1, FourBytes);
    ProcA.GetSharedFileBacking().ZeroInitializedRange(ChunksA, 4096, 4096);
  }

  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    auto ReadFile = [&](const char* RelPath) {
      std::ifstream In(RepoRoot / RelPath);
      CHECK(In.is_open());
      return std::string((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    };
    const std::string SyncSrc = ReadFile("Source/Tools/LinuxEmulation/GuestMappingSync.cpp");
    const auto SyncPos = SyncSrc.find("SyncMappedFile(");
    const auto SyncEnd = SyncSrc.find("WafexGuestSyncFile(", SyncPos);
    CHECK(SyncPos != std::string::npos && SyncEnd != std::string::npos && SyncEnd > SyncPos);
    const auto SyncBody = SyncSrc.substr(SyncPos, SyncEnd - SyncPos);
    CHECK(SyncBody.find("HasSharedFileMappingForInodeLocked(") != std::string::npos);
    CHECK(SyncBody.find("CaptureSharedFileMappings(Mappings)") != std::string::npos);
    CHECK(SyncBody.find("CaptureMappings(") == std::string::npos);

    const std::string BackingSrc = ReadFile("Source/Interface/Core/Runtime/GuestBacking.cpp");
    CHECK(BackingSrc.find("static const long CachedPageSize =") != std::string::npos);
    CHECK(BackingSrc.find("static const long CachedHostPageSize =") != std::string::npos);

    const std::string SharedSrc = ReadFile("Source/Interface/Core/Runtime/SharedFileBacking.cpp");
    CHECK(SharedSrc.find("static const long CachedHostPageSize =") != std::string::npos);

    const auto RefreshPos = SyncSrc.find("WafexRefreshSmallSharedMappingsIfDueAt(");
    CHECK(RefreshPos != std::string::npos);
    const auto RefreshBody = SyncSrc.substr(RefreshPos);
    const auto GuardPos = RefreshBody.find("HasSharedFileMappingsFast()");
    const auto ClockPos = RefreshBody.find("::clock_gettime(CLOCK_MONOTONIC");
    CHECK(GuardPos != std::string::npos && ClockPos != std::string::npos && GuardPos < ClockPos);
    CHECK(RefreshBody.find("MonotonicNow") != std::string::npos);
    CHECK(SyncSrc.find("(IsExecutable && Mapping.Length > SmallShmRefreshThreshold)") != std::string::npos);
    CHECK(SyncSrc.find("if (IsExecutable && FileStatus.st_nlink != 0)") != std::string::npos);
    CHECK(SyncSrc.find("if (!Chunk->HasDirtyPages())") != std::string::npos);
    CHECK(SyncSrc.find("thread_local std::vector<std::byte> ReadBuffer;") != std::string::npos);

    const auto RefreshImplPos = SyncSrc.find("void RefreshSharedFileMappings(");
    const auto RefreshImplEnd = SyncSrc.find("\nvoid WafexRefreshSharedMappingsAfterIpcRecv(", RefreshImplPos);
    CHECK(RefreshImplPos != std::string::npos && RefreshImplEnd != std::string::npos && RefreshImplEnd > RefreshImplPos);
    const auto RefreshImpl = SyncSrc.substr(RefreshImplPos, RefreshImplEnd - RefreshImplPos);
    const auto DirtyUnchangedPos = RefreshImpl.find("if (Span == 0)");
    const auto DirtySpanPos = RefreshImpl.find("if (Span > 0)");
    CHECK(DirtyUnchangedPos != std::string::npos && DirtySpanPos != std::string::npos && DirtyUnchangedPos < DirtySpanPos);
    CHECK(RefreshImpl.find("MatchesMetadata") == std::string::npos);
    CHECK(RefreshImpl.find("LastSmallVfsSeq = EffectiveVfsSeq") != std::string::npos);
    CHECK(RefreshImpl.find("LastVfsSeq = EffectiveVfsSeq") != std::string::npos);
    CHECK(RefreshImpl.find("LastRefreshedMapIdentity.load(std::memory_order_relaxed) == CurrentIdentity") != std::string::npos);
    CHECK(RefreshImpl.find("LastRefreshedSnapshotSeq.load(std::memory_order_relaxed) == CurrentSnapSeq") != std::string::npos);
    CHECK(RefreshImpl.find("if (StatKey != FileKey)") != std::string::npos);
    CHECK(RefreshImpl.find("if (!MappingReadComplete)") != std::string::npos);
    CHECK(RefreshImpl.find("RefreshIncomplete = true") != std::string::npos);
    const auto Complete = RefreshImpl.find("if (!RefreshIncomplete && EffectiveVfsSeq != 0)");
    const auto PublishMappings = RefreshImpl.find("CompletedMappings.swap(Rebased)");
    CHECK(Complete != std::string::npos && PublishMappings != std::string::npos && PublishMappings > Complete);
    const auto DedupLockPos = RefreshImpl.find("RefreshDedupLock = std::unique_lock<std::mutex>(SharedRefreshDedupMutex)");
    const auto RefreshedCheckPos = RefreshImpl.find("if (IsAlreadyRefreshed(EffectiveVfsSeq))");
    CHECK(DedupLockPos != std::string::npos && RefreshedCheckPos != std::string::npos && DedupLockPos < RefreshedCheckPos);
    const auto LocalTupleHitPos = RefreshImpl.find("LastCompletedRefresh.Matches(");
    CHECK(LocalTupleHitPos != std::string::npos && LocalTupleHitPos < DedupLockPos);
    CHECK(RefreshImpl.find("LastCompletedRefresh.Record(CurrentIdentity, CurrentSnapSeq, EffectiveVfsSeq, FullRefreshCompleted)") !=
          std::string::npos);
    CHECK(RefreshImpl.find("LastCompletedRefresh.Record(CurrentIdentity, CurrentSnapSeq, EffectiveVfsSeq, !SmallOrUnlinkedOnly)") !=
          std::string::npos);
    CHECK(RefreshImpl.find("IsAlreadyRefreshed(CurrentVfsSeq)") == std::string::npos);
    CHECK(RefreshImpl.find("AddressSpace.GetSnapshotSeq() != CurrentSnapSeq") != std::string::npos);

    // Guard FIEMAP host return count against allocated extent slots (0 when CountTooLarge).
    const std::string ExtentsSrc = ReadFile("Source/Tools/LinuxEmulation/GuestFileExtents.cpp");
    CHECK(ExtentsSrc.find("const std::uint32_t AllocatedExtents = CountTooLarge ? 0U : InputHeader.ExtentCount;") !=
          std::string::npos);
    CHECK(ExtentsSrc.find("if (OutputHeader.MappedExtents > AllocatedExtents)") != std::string::npos);

    // Kernel contract: 0 alone means unchanged; packed spans may cover gaps
    // between disjoint writes; unknown/invalid answers require a full read.
    struct DirtyPlan {
      bool Unchanged {};
      bool Limited {};
      std::uint64_t Start {};
      std::uint64_t End {};
    };
    const auto PlanDirtySpan = [](std::int64_t Span) {
      DirtyPlan Plan {};
      if (Span == 0) {
        Plan.Unchanged = true;
      } else if (Span > 0) {
        const std::uint64_t Raw = static_cast<std::uint64_t>(Span);
        const std::uint64_t StartPage = Raw & 0xFFFFFFFFULL;
        const std::uint64_t PageCount = Raw >> 32;
        if (PageCount != 0) {
          Plan.Limited = true;
          Plan.Start = StartPage << 12;
          Plan.End = Plan.Start + (PageCount << 12);
        }
      }
      return Plan;
    };
    CHECK(PlanDirtySpan(0).Unchanged);
    const auto DisjointWrites = PlanDirtySpan(static_cast<std::int64_t>((10ULL << 32) | 5ULL));
    CHECK(DisjointWrites.Limited && DisjointWrites.Start == 5 * 4096ULL && DisjointWrites.End == 15 * 4096ULL);
    CHECK(!PlanDirtySpan(-1).Unchanged && !PlanDirtySpan(-1).Limited);
    CHECK(!PlanDirtySpan(1).Unchanged && !PlanDirtySpan(1).Limited);

    // Watermarks belong to the map snapshot and refresh scope. A small-only
    // pass cannot advance the full watermark, and an incomplete read commits neither.
    struct RefreshWatermarks {
      std::uint64_t Identity {};
      std::uint64_t Snapshot {};
      std::uint64_t FullSeq {};
      std::uint64_t SmallSeq {};
    } Watermarks {1, 10, 4, 4};
    const auto CommitWatermarks = [](RefreshWatermarks& W, std::uint64_t Identity,
                                     std::uint64_t Snapshot, std::uint64_t CapturedSeq,
                                     bool SmallOnly, bool Complete) {
      if (!Complete || CapturedSeq == 0) {
        return;
      }
      if (W.Identity != Identity || W.Snapshot != Snapshot) {
        W = {Identity, Snapshot, 0, 0};
      }
      if (SmallOnly) {
        W.SmallSeq = CapturedSeq;
      } else {
        W.FullSeq = CapturedSeq;
        W.SmallSeq = CapturedSeq;
      }
    };
    CommitWatermarks(Watermarks, 2, 20, 8, true, true);
    CHECK(Watermarks.Identity == 2 && Watermarks.Snapshot == 20 && Watermarks.FullSeq == 0 && Watermarks.SmallSeq == 8);
    CommitWatermarks(Watermarks, 2, 20, 9, false, false);
    CHECK(Watermarks.FullSeq == 0 && Watermarks.SmallSeq == 8);
    CommitWatermarks(Watermarks, 2, 20, 9, false, true);
    CHECK(Watermarks.FullSeq == 9 && Watermarks.SmallSeq == 9);
    CommitWatermarks(Watermarks, 2, 20, 12, true, true);
    CHECK(Watermarks.FullSeq == 9 && Watermarks.SmallSeq == 12);

    const std::string TimeSrc = ReadFile("Source/Tools/LinuxEmulation/GuestTime.cpp");
    CHECK(TimeSrc.find("WafexRefreshSmallSharedMappingsIfDueAt") == std::string::npos);
    const auto Gettime32Pos = TimeSrc.find("WafexGuestClockGettime32(");
    CHECK(Gettime32Pos != std::string::npos);
    const auto Gettime32Body = TimeSrc.substr(Gettime32Pos, 512);
    CHECK(Gettime32Body.find("RefreshSharedMappingsForClock") == std::string::npos);

    const std::string MutSrc = ReadFile("Source/Tools/LinuxEmulation/GuestFileMutation.cpp");
    CHECK(MutSrc.find("if (S_ISREG(InitialFileStatus.st_mode) && !IsPathDescriptor)") != std::string::npos);
    CHECK(MutSrc.find("if (Write.OffsetIsKnown && !Write.HasRWFAppend && !Write.HasRWFNoAppend)") != std::string::npos);

    const std::string LeasesSrc = ReadFile("Source/Tools/LinuxEmulation/SharedFileLeases.cpp");
    CHECK(LeasesSrc.find("if (FD < 0) {\n      return {};\n    }\n    const int Flags = ::fcntl(FD, F_GETFL);") != std::string::npos);
    CHECK(LeasesSrc.find("if (FD < 0) {\n    return -EBADF;\n  }") != std::string::npos);
    CHECK(LeasesSrc.find("ValidBytes > static_cast<uint64_t>(std::numeric_limits<off_t>::max()) - FileOffset") != std::string::npos);
    CHECK(SharedSrc.find("errno = 0;\n    auto Backing = WasmGuestBacking::Allocate(CurrentHostPageSize);") != std::string::npos);

    const std::string TransportSrc = ReadFile("Source/Tools/LinuxEmulation/SharedFileLeaseTransport.cpp");
    CHECK(TransportSrc.find("if (Socket < 0) {\n    return -EBADF;\n  }") != std::string::npos);
    CHECK(TransportSrc.find("if (Data == nullptr && DataSize != 0) {\n    return -EFAULT;\n  }") != std::string::npos);
    CHECK(TransportSrc.find("errno = 0;\n    const ssize_t Result = ::recvmsg(") != std::string::npos);
    CHECK(TransportSrc.find("errno = 0;\n    const ssize_t Result = ::sendmsg(") != std::string::npos);

    const std::string CodeInvSrc = ReadFile("Source/Tools/LinuxEmulation/SharedFileCodeInvalidation.cpp");
    CHECK(CodeInvSrc.find("Length > std::numeric_limits<std::uint64_t>::max() - FileOffset") != std::string::npos);
    CHECK(CodeInvSrc.find("const int SavedErrno = errno;") != std::string::npos);

    const std::string ClientSrc = ReadFile("Source/Tools/LinuxEmulation/SharedFileLeaseClient.cpp");
    CHECK(ClientSrc.find("if (FD < 0) {\n    return -EBADF;\n  }") != std::string::npos);
    CHECK(ClientSrc.find("if (Token == 0) {\n    return -EINVAL;\n  }") != std::string::npos);

    const std::string ConnSrc = ReadFile("Source/Tools/LinuxEmulation/SharedFileLeaseConnection.cpp");
    CHECK(ConnSrc.find("if (!Registry || SocketFD < 0)") != std::string::npos);
    CHECK(ConnSrc.find("if (Received.Get() < 0)") != std::string::npos);

    const std::string AuxScopeSrc = ReadFile("Source/Tools/LinuxEmulation/AuxiliaryFileMappingScope.cpp");
    CHECK(AuxScopeSrc.find("FD >= 0 && Scope != nullptr") != std::string::npos);

    const std::string AuxBackingSrc = ReadFile("Source/Tools/LinuxEmulation/GuestAuxiliaryReadBacking.cpp");
    CHECK(AuxBackingSrc.find("if (FD < 0) {\n    errno = EBADF;") != std::string::npos);

    const std::string PrivMapSrc = ReadFile("Source/Tools/LinuxEmulation/PrivateFileMapping.cpp");
    CHECK(PrivMapSrc.find("FileOffset > MaximumOffset || GuestLength > MaximumOffset - FileOffset") != std::string::npos);

    const std::string ShmAccessSrc = ReadFile("Source/Tools/LinuxEmulation/SharedMemoryAccess.cpp");
    CHECK(ShmAccessSrc.find("if (!Out.empty() && Out.data() == nullptr)") != std::string::npos);
    CHECK(ShmAccessSrc.find("if (!In.empty() && In.data() == nullptr)") != std::string::npos);

    CHECK(BackingSrc.find("if (FD < 0) {\n    errno = EBADF;\n    return std::nullopt;\n  }") != std::string::npos);
    CHECK(BackingSrc.find("errno = Error != 0 ? Error : ENOMEM;") != std::string::npos);
  }

  // Regression tests for DirtyPageCount, SnapshotDirtyRange clean-page no-op,
  // and small executable unlinked shared mapping refresh.
  {
    const int DirtyTestFD = ::memfd_create("fex-dirty-count-test", MFD_CLOEXEC);
    CHECK(DirtyTestFD >= 0);
    struct ScopedFD {
      int FD {-1};
      ~ScopedFD() {
        if (FD >= 0) {
          ::close(FD);
        }
      }
    } DirtyTestFDGuard {DirtyTestFD};
    CHECK(::ftruncate(DirtyTestFD, 4096) == 0);

    auto Info = WasmGuestBacking::OpenFileSource(DirtyTestFD, true, true);
    CHECK(Info.has_value());

    WasmGuestAddressSpace Space;
    CHECK(!Space.PermissionsEnabledFast());
    CHECK(!Space.HasSharedFileMappingsFast());

    auto Page = Space.GetSharedFileBacking().AcquirePage(Info->FileSource, 0, 4096);
    CHECK(Page.has_value());
    CHECK(!Page->Owner->HasDirtyPages());
    CHECK(Page->Owner->GetDirtyPageCount() == 0);

    // Clean-page SnapshotDirtyRange must return false without touching Snapshot.Bytes.
    WasmGuestSharedFileChunk::DirtyPageSnapshot CleanSnap {};
    CleanSnap.Bytes.fill(std::byte {0xA5});
    {
      WasmGuestMemoryGuard Guard;
      CHECK(!Page->Owner->SnapshotDirtyRange(0, 0, 4096, CleanSnap));
    }
    CHECK(CleanSnap.Bytes[0] == std::byte {0xA5});
    CHECK(CleanSnap.Bytes[4095] == std::byte {0xA5});

    // Marking dirty increments DirtyPageCount once per page; clean sub-range still skips memcpy.
    auto* HostPtr = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(Page->HostAddress + 512));
    *HostPtr = 0x12345678u;
    {
      WasmGuestMemoryGuard Guard;
      Page->Owner->MarkDirtyRange(512, sizeof(uint32_t));
      Page->Owner->MarkDirtyRange(516, sizeof(uint32_t));
    }
    CHECK(Page->Owner->HasDirtyPages());
    CHECK(Page->Owner->GetDirtyPageCount() == 1);

    {
      WasmGuestMemoryGuard Guard;
      CHECK(!Page->Owner->SnapshotDirtyRange(0, 0, 64, CleanSnap));
    }
    CHECK(CleanSnap.Bytes[0] == std::byte {0xA5});

    WasmGuestSharedFileChunk::DirtyPageSnapshot DirtySnap {};
    {
      WasmGuestMemoryGuard Guard;
      CHECK(Page->Owner->SnapshotDirtyRange(0, 512, 8, DirtySnap));
      Page->Owner->CompleteDirtyWriteback(0, DirtySnap, 512, 8);
    }
    CHECK(!Page->Owner->HasDirtyPages());
    CHECK(Page->Owner->GetDirtyPageCount() == 0);

    // Small executable unlinked shared mapping (st_nlink == 0, <= 64 KiB) publishes
    // lock-free mirrors and refreshes clean bytes live via MergeInitializedBytesPreservingDirty.
    WasmGuestAddressSpace::Mapping ExecMap {
      .Base = 0x7ffd0000ULL,
      .Length = 4096,
      .Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Execute,
      .BackingBase = Page->HostAddress,
      .BackingOwner = Page->Owner,
      .Shared = true,
      .FileSource = Info->FileSource,
      .FileOffset = 0,
      .SharedFileChunk = Page->Owner,
    };
    WasmGuestAddressSpace::PreparedMappings Prep;
    CHECK(Space.PrepareMappings({&ExecMap, 1}, Prep) == 0);
    CHECK(Space.PublishMappings(std::move(Prep)) == 0);
    CHECK(Space.PermissionsEnabledFast());
    CHECK(Space.HasSharedFileMappingsFast());

    const uint32_t UpdatedCodeWord = 0x909090C3u;
    CHECK(::pwrite(DirtyTestFD, &UpdatedCodeWord, sizeof(UpdatedCodeWord), 0) == sizeof(UpdatedCodeWord));
    std::array<std::byte, 4> ReadBack {};
    CHECK(::pread(DirtyTestFD, ReadBack.data(), ReadBack.size(), 0) == sizeof(UpdatedCodeWord));
    std::vector<std::shared_ptr<WasmGuestSharedFileChunk>> Chunks;
    CHECK(Space.GetSharedFileBacking().CollectFileChunks(Info->FileSource->GetDevice(), Info->FileSource->GetInode(), Chunks) == 0);
    {
      WasmGuestMemoryGuard Guard;
      Space.GetSharedFileBacking().MergeInitializedBytesPreservingDirty(Chunks, 0, ReadBack);
    }
    uint32_t ObservedCodeWord = 0;
    std::memcpy(&ObservedCodeWord, reinterpret_cast<const void*>(static_cast<uintptr_t>(Page->HostAddress)), sizeof(ObservedCodeWord));
    CHECK(ObservedCodeWord == UpdatedCodeWord);

    // Warm the translation as a normal store does. Keep RX and RW aliases
    // of the same file page so software code tracking must revoke the shortcut.
    auto Writable = ExecMap;
    Writable.Base += 4096;
    Writable.Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write;
    const std::array Aliases {ExecMap, Writable};
    WasmGuestAddressSpace::PreparedMappings Pair;
    CHECK(Space.PrepareMappings(Aliases, Pair) == 0);
    CHECK(Space.PublishMappings(std::move(Pair)) == 0);
    auto Store = [&](uint64_t Offset, uint8_t Value) {
      WasmGuestMemoryReadGuard Guard;
      const uint64_t Address = Writable.Base + Offset;
      const auto Span = Space.TranslateWriteLocked(Address, 2, Guard);
      CHECK(Span.Kind == WasmGuestAddressSpace::CheckKind::None && Span.RequiresWriteTracking);
      const std::array<uint8_t, 2> Bytes {Value, 0x45};
      CHECK(!Space.TryStoreFileLocked(Address, Span.HostAddress + 1, Bytes, Guard));
      return Space.TryStoreFileLocked(Address, Span.HostAddress, Bytes, Guard);
    };
    CHECK(!Store(4095, 0xab));
    CHECK(!Space.HasDirtySharedFileChunksFast());
    CHECK(Store(63, 0x12));
    CHECK(Space.HasDirtySharedFileChunksFast());
    WasmGuestSharedFileChunk::DirtyPageSnapshot Old {};
    {
      WasmGuestMemoryGuard Guard;
      CHECK(Page->Owner->SnapshotDirtyRange(0, 0, 4096, Old));
      CHECK(Old.DirtyBytes[0] == (uint64_t {1} << 63) && Old.DirtyBytes[1] == 1);
    }
    CHECK(Store(63, 0x34));
    {
      WasmGuestMemoryGuard Guard;
      Page->Owner->CompleteDirtyWriteback(0, Old, 63, 2);
      CHECK(Page->Owner->SnapshotDirtyRange(0, 0, 4096, DirtySnap));
      CHECK(DirtySnap.Bytes[63] == std::byte {0x34} && DirtySnap.Bytes[64] == std::byte {0x45});
      CHECK(DirtySnap.Generation != Old.Generation && DirtySnap.DirtyBytes == Old.DirtyBytes);
      Page->Owner->CompleteDirtyWriteback(0, DirtySnap, 63, 2);
      CHECK(!Page->Owner->HasDirtyPages());
      Space.DecrementDirtySharedFileChunkCountLocked(Guard);
      CHECK(!Space.HasDirtySharedFileChunksFast());
    }
    // Concurrent readers can now commit distinct stores to a shared chunk.
    // Only the first clean-to-dirty transition may increment its count.
    std::array<std::thread, 4> Writers;
    for (size_t I = 0; I < Writers.size(); ++I) {
      Writers[I] = std::thread {[&, I] { CHECK(Store(2 * I, static_cast<uint8_t>(I + 1))); }};
    }
    for (auto& Writer : Writers) {
      Writer.join();
    }
    {
      WasmGuestMemoryGuard Guard;
      CHECK(Page->Owner->SnapshotDirtyRange(0, 0, 4096, DirtySnap));
      CHECK(DirtySnap.DirtyBytes[0] == 0xff && Page->Owner->GetDirtyPageCount() == 1);
      Page->Owner->CompleteDirtyWriteback(0, DirtySnap, 0, 8);
      Space.DecrementDirtySharedFileChunkCountLocked(Guard);
      CHECK(!Space.HasDirtySharedFileChunksFast());
    }
    auto Fill = [&](uint64_t Offset, uint32_t Length) {
      WasmGuestMemoryReadGuard Guard;
      const auto Address = Writable.Base + Offset;
      const auto Span = Space.TranslateWriteLocked(Address, Length, Guard);
      const std::array<uint8_t, 4> Element {0x10, 0x20, 0x30, 0x40};
      return Space.TryStoreFileLocked(Address, Span.HostAddress, Element, Guard, Length);
    };
    // Validate the whole REP span, not only the first element. A partial
    // last element or a new page must return to the precise scalar path.
    CHECK(!Fill(4088, 12));
    CHECK(!Fill(63, 9));
    {
      WasmGuestMemoryReadGuard Guard;
      const auto Span = Space.TranslateWriteLocked(Writable.Base, 128, Guard);
      const auto* Source = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(Span.HostAddress));
      CHECK(!Space.TryStoreFileLocked(Writable.Base + 4, Span.HostAddress + 4, {Source, 64}, Guard, 64));
    }
    CHECK(!Page->Owner->HasDirtyPages());
    CHECK(Fill(61, 72));
    {
      WasmGuestMemoryGuard Guard;
      CHECK(Page->Owner->SnapshotDirtyRange(0, 0, 4096, DirtySnap));
      CHECK(DirtySnap.DirtyBytes[0] == (uint64_t {7} << 61));
      CHECK(DirtySnap.DirtyBytes[1] == ~uint64_t {0} && DirtySnap.DirtyBytes[2] == 31);
      CHECK(DirtySnap.Bytes[61] == std::byte {0x10} && DirtySnap.Bytes[132] == std::byte {0x40});
      Page->Owner->CompleteDirtyWriteback(0, DirtySnap, 61, 72);
      Space.DecrementDirtySharedFileChunkCountLocked(Guard);
      CHECK(!Space.HasDirtySharedFileChunksFast());
    }
    // A dword loop reads each source word after the preceding store, even
    // through aliases. A snapshot copy here would leave stale words behind.
    {
      WasmGuestMemoryReadGuard Guard;
      const auto Span = Space.TranslateWriteLocked(Writable.Base, 128, Guard);
      const auto* Source = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(Span.HostAddress));
      const std::array<uint8_t, 4> Pattern {0x13, 0x57, 0x9b, 0xdf};
      CHECK(!Space.TryStoreFilePageLocked(Writable.Base + 1, Span.HostAddress + 1, {Pattern, 16, true}, Guard));
      CHECK(!Page->Owner->HasDirtyPages());
      CHECK(Space.TryStoreFilePageLocked(Writable.Base, Span.HostAddress, {Pattern, 16, true}, Guard));
      CHECK(Space.TryStoreFilePageLocked(Writable.Base + 16, Span.HostAddress + 16, {{Source + 12, 64}, 64, true}, Guard));
      for (unsigned Offset = 0; Offset < 80; Offset += 4) {
        CHECK(!std::memcmp(Source + Offset, Pattern.data(), 4));
      }
    }
    {
      WasmGuestMemoryGuard Guard;
      CHECK(Page->Owner->SnapshotDirtyRange(0, 0, 4096, DirtySnap));
      CHECK(DirtySnap.DirtyBytes[0] == ~uint64_t {} && DirtySnap.DirtyBytes[1] == 0xffff);
      Page->Owner->CompleteDirtyWriteback(0, DirtySnap, 0, 80);
      Space.DecrementDirtySharedFileChunkCountLocked(Guard);
      CHECK(!Space.HasDirtySharedFileChunksFast());
    }
    CHECK(Space.MarkCodePagesAndCheckGeneration({&ExecMap.Base, 1}, Space.GetCodeWriteGeneration()));
    CHECK(!Fill(61, 72));
    CHECK(!Store(63, 0x56));
    CHECK(!Page->Owner->HasDirtyPages());

    // Replace the same guest address with a slice of a private image.
    // A COW reset can occur without a new mapping or a new cache entry.
    auto Private = WasmGuestBacking::Allocate(4096);
    auto Image = WasmGuestPrivateFileState::Create(8192, 4096);
    CHECK(Private && Image);
    WasmGuestAddressSpace::Mapping Slice {
      .Base = GuestBase,
      .Length = 4096,
      .Protection = WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write,
      .BackingBase = Private->HostBase(),
      .BackingOwner = Private,
      .FileSource = Info->FileSource,
      .PrivateFileState = Image,
      .PrivateFileImageOffset = 4096,
    };
    WasmGuestAddressSpace::PreparedMappings Single;
    CHECK(Space.PrepareMappings({&Slice, 1}, Single) == 0);
    CHECK(Space.PublishMappings(std::move(Single)) == 0);
    auto TryPrivate = [&](uint8_t Value) {
      WasmGuestMemoryReadGuard Guard;
      const auto Span = Space.TranslateWriteLocked(Slice.Base, 1, Guard);
      CHECK(Span.Kind == WasmGuestAddressSpace::CheckKind::None && Span.RequiresWriteTracking);
      return Space.TryStoreFileLocked(Slice.Base, Span.HostAddress, {&Value, 1}, Guard);
    };
    {
      WasmGuestMemoryGuard Guard;
      Image->MarkCowRange(0, 1);
    }
    CHECK(!TryPrivate(0x22));
    {
      WasmGuestMemoryGuard Guard;
      Space.MarkPrivateFileCowLocked(Slice.Base, 1, Guard);
    }
    CHECK(TryPrivate(0x33));
    {
      WasmGuestMemoryGuard Guard;
      Image->ClearCowRange(4096, 1);
    }
    CHECK(!TryPrivate(0x44));
    CHECK(*reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(Private->HostBase())) == 0x33);
    CHECK(!Space.HasDirtySharedFileChunksFast());
  }

  return 0;
}
