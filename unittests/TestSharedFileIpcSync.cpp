// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestAddressSpace.h"
#include "FEXWasm/GuestBacking.h"
#include "FEXWasm/GuestMemoryCache.h"
#include "FEXWasm/SharedFileBacking.h"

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
#include <span>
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

extern "C" void FEXWasmBumpGuestMemoryEpoch() noexcept {}

int main() {
  using namespace FEXCore::CPU;

  // Shared backing file (simulating KUSER_SHARED_DATA / memfd shared across two FEX processes).
  const int SharedFD = ::memfd_create("fex-kuser-shared-ipc", MFD_CLOEXEC);
  CHECK(SharedFD >= 0);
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
  return 0;
}
