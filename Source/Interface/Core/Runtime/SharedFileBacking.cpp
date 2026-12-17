// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/SharedFileBacking.h"
#include "Interface/Core/Runtime/GuestMemory.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <sys/types.h>
#include <unistd.h>

namespace FEXCore::CPU {
namespace {
  constexpr std::uint64_t GuestPageSize = 4096;
  constexpr std::uint64_t DirtyGenerationMax = std::numeric_limits<std::uint64_t>::max();

  void BumpGeneration(std::uint64_t& Generation) noexcept {
    if (Generation != DirtyGenerationMax) {
      ++Generation;
    }
  }

  void SetBitmapRange(std::array<std::uint64_t, WasmGuestSharedFileChunk::DirtyWordCount>& Bitmap, std::uint64_t Begin,
                      std::uint64_t End) noexcept {
    while (Begin < End) {
      const std::uint64_t WordIndex = Begin / 64;
      const std::uint64_t BitOffset = Begin % 64;
      const std::uint64_t Count = std::min<std::uint64_t>(End - Begin, 64 - BitOffset);
      const std::uint64_t Mask = Count == 64 ? std::numeric_limits<std::uint64_t>::max()
                                              : ((std::uint64_t {1} << Count) - 1) << BitOffset;
      Bitmap[static_cast<std::size_t>(WordIndex)] |= Mask;
      Begin += Count;
    }
  }

  void ClearBitmapRange(std::array<std::uint64_t, WasmGuestSharedFileChunk::DirtyWordCount>& Bitmap, std::uint64_t Begin,
                        std::uint64_t End) noexcept {
    while (Begin < End) {
      const std::uint64_t WordIndex = Begin / 64;
      const std::uint64_t BitOffset = Begin % 64;
      const std::uint64_t Count = std::min<std::uint64_t>(End - Begin, 64 - BitOffset);
      const std::uint64_t Mask = Count == 64 ? std::numeric_limits<std::uint64_t>::max()
                                              : ((std::uint64_t {1} << Count) - 1) << BitOffset;
      Bitmap[static_cast<std::size_t>(WordIndex)] &= ~Mask;
      Begin += Count;
    }
  }

  bool AnyBitmapBits(const std::array<std::uint64_t, WasmGuestSharedFileChunk::DirtyWordCount>& Bitmap) noexcept {
    return std::any_of(Bitmap.begin(), Bitmap.end(), [](std::uint64_t Word) { return Word != 0; });
  }

  void SetError(int Error) noexcept {
    errno = Error != 0 ? Error : EIO;
  }
} // namespace

WasmGuestSharedFileChunk::WasmGuestSharedFileChunk(std::uint64_t BaseFileOffset, std::uint64_t HostPageSize, std::shared_ptr<WasmGuestBacking> Backing)
  : BaseFileOffset {BaseFileOffset}
  , HostPageSize {HostPageSize}
  , Backing {std::move(Backing)}
  , Pages(static_cast<std::size_t>(HostPageSize / GuestPageSize)) {}

std::shared_ptr<const WasmGuestFileSource> WasmGuestSharedFileChunk::GetWritableFileSource(std::uint64_t FileOffset) const noexcept {
  if ((FileOffset & (GuestPageSize - 1)) != 0 || FileOffset < BaseFileOffset || FileOffset - BaseFileOffset >= HostPageSize) {
    return {};
  }
  const std::size_t PageIndex = static_cast<std::size_t>((FileOffset - BaseFileOffset) / GuestPageSize);
  std::lock_guard Lock {Mutex};
  if (PageIndex >= Pages.size()) {
    return {};
  }
  return Pages[PageIndex].WritableFileSource;
}

bool WasmGuestSharedFileChunk::MarkPageDirtyLocked(PageState& Page, std::uint64_t Begin, std::uint64_t End) noexcept {
  const bool WasDirty = AnyBitmapBits(Page.DirtyBytes);
  SetBitmapRange(Page.DirtyBytes, Begin, End);
  // A snapshot may be in flight even when every affected byte is already dirty.
  BumpGeneration(Page.DirtyGeneration);
  return !WasDirty && DirtyPageCount.fetch_add(1, std::memory_order_release) == 0;
}

bool WasmGuestSharedFileChunk::TryStorePage(std::uint64_t FileOffset, std::uint64_t HostAddress,
                                           const FileBackingDetail::PageStore& Store,
                                           std::atomic<std::uint64_t>& DirtyChunkCount) noexcept {
  if (FileOffset < BaseFileOffset || !Backing) {
    return false;
  }
  const auto Delta = FileOffset - BaseFileOffset;
  const auto InPage = Delta % GuestPageSize;
  const auto Index = static_cast<std::size_t>(Delta / GuestPageSize);
  if (Index >= Pages.size() || Store.Size() > GuestPageSize - InPage ||
      HostAddress < Backing->HostBase() || HostAddress - Backing->HostBase() != Delta) {
    return false;
  }

  std::lock_guard Lock {Mutex};
  auto& Page = Pages[Index];
  if (!Page.Initialized || !Page.WritableFileSource || !Store.Commit(HostAddress)) {
    return false;
  }
  if (MarkPageDirtyLocked(Page, InPage, InPage + Store.Size())) {
    DirtyChunkCount.fetch_add(1, std::memory_order_release);
  }
  return true;
}

void WasmGuestSharedFileChunk::MarkDirtyRange(std::uint64_t FileOffset, std::uint64_t Length) noexcept {
  if (Length == 0 || Length > std::numeric_limits<std::uint64_t>::max() - FileOffset || FileOffset < BaseFileOffset ||
      FileOffset - BaseFileOffset >= HostPageSize) {
    return;
  }
  const std::uint64_t End = FileOffset + Length;
  const std::uint64_t ChunkEnd = BaseFileOffset + HostPageSize;
  const std::uint64_t ClampedEnd = std::min(End, ChunkEnd);
  if (ClampedEnd <= FileOffset) {
    return;
  }

  std::lock_guard Lock {Mutex};
  std::uint64_t Cursor = FileOffset;
  while (Cursor < ClampedEnd) {
    const std::uint64_t PageDelta = Cursor - BaseFileOffset;
    const std::size_t PageIndex = static_cast<std::size_t>(PageDelta / GuestPageSize);
    if (PageIndex >= Pages.size()) {
      return;
    }
    auto& Page = Pages[PageIndex];
    const std::uint64_t PageFileOffset = BaseFileOffset + static_cast<std::uint64_t>(PageIndex) * GuestPageSize;
    const std::uint64_t PageEnd = PageFileOffset + GuestPageSize;
    const std::uint64_t DirtyEnd = std::min(ClampedEnd, PageEnd);
    if (Page.Initialized && Page.WritableFileSource && Cursor >= PageFileOffset) {
      const std::uint64_t ByteBegin = Cursor - PageFileOffset;
      const std::uint64_t ByteEnd = DirtyEnd - PageFileOffset;
      if (ByteBegin < ByteEnd && ByteEnd <= GuestPageSize) {
        MarkPageDirtyLocked(Page, ByteBegin, ByteEnd);
      }
    }
    Cursor = DirtyEnd;
  }
}

bool WasmGuestSharedFileChunk::SnapshotDirtyRange(std::uint64_t PageFileOffset, std::uint64_t ByteOffset, std::uint64_t Length,
                                                   DirtyPageSnapshot& Snapshot) const noexcept {
  if ((PageFileOffset & (GuestPageSize - 1)) != 0 || PageFileOffset < BaseFileOffset ||
      PageFileOffset - BaseFileOffset >= HostPageSize || ByteOffset >= GuestPageSize || Length == 0 ||
      Length > GuestPageSize - ByteOffset) {
    return false;
  }
  const std::size_t PageIndex = static_cast<std::size_t>((PageFileOffset - BaseFileOffset) / GuestPageSize);
  if (PageIndex >= Pages.size()) {
    return false;
  }

  std::lock_guard Lock {Mutex};
  const auto& Page = Pages[PageIndex];
  const std::uint64_t BackingOffset = PageFileOffset - BaseFileOffset;
  if (!Page.Initialized || !Page.WritableFileSource || !Backing || BackingOffset > HostPageSize - GuestPageSize ||
      BackingOffset > std::numeric_limits<std::uintptr_t>::max() - Backing->HostBase()) {
    return false;
  }
  if (!AnyBitmapBits(Page.DirtyBytes)) {
    return false;
  }
  std::array<std::uint64_t, DirtyWordCount> RequestedDirtyBytes {};
  SetBitmapRange(RequestedDirtyBytes, ByteOffset, ByteOffset + Length);
  for (std::size_t Word = 0; Word < DirtyWordCount; ++Word) {
    RequestedDirtyBytes[Word] &= Page.DirtyBytes[Word];
  }
  if (!AnyBitmapBits(RequestedDirtyBytes)) {
    return false;
  }
  Snapshot.Generation = Page.DirtyGeneration;
  Snapshot.DirtyBytes = RequestedDirtyBytes;
  auto* PageBytes = reinterpret_cast<const std::byte*>(static_cast<std::uintptr_t>(Backing->HostBase() +
      (PageFileOffset - BaseFileOffset)));
  std::memcpy(Snapshot.Bytes.data(), PageBytes, GuestPageSize);
  return true;
}

void WasmGuestSharedFileChunk::CompleteDirtyWriteback(std::uint64_t PageFileOffset, const DirtyPageSnapshot& Snapshot,
                                                       std::uint64_t ByteOffset, std::uint64_t WrittenLength) noexcept {
  if ((PageFileOffset & (GuestPageSize - 1)) != 0 || PageFileOffset < BaseFileOffset ||
      PageFileOffset - BaseFileOffset >= HostPageSize || ByteOffset >= GuestPageSize || WrittenLength == 0 ||
      WrittenLength > GuestPageSize - ByteOffset) {
      return;
  }
  const std::size_t PageIndex = static_cast<std::size_t>((PageFileOffset - BaseFileOffset) / GuestPageSize);
  if (PageIndex >= Pages.size()) {
    return;
  }

  std::lock_guard Lock {Mutex};
  auto& Page = Pages[PageIndex];
  if (!Page.Initialized) {
    return;
  }
  const bool WasDirty = AnyBitmapBits(Page.DirtyBytes);
  if (Page.DirtyGeneration != Snapshot.Generation || Snapshot.Generation == DirtyGenerationMax) {
    // A concurrent guest or host update may have changed the backing while
    // this snapshot was in flight. Keep every snapshotted dirty byte pending;
    // the next writeback will publish the current backing contents.
    for (std::size_t Word = 0; Word < DirtyWordCount; ++Word) {
      Page.DirtyBytes[Word] |= Snapshot.DirtyBytes[Word];
    }
    if (!WasDirty && AnyBitmapBits(Page.DirtyBytes)) {
      DirtyPageCount.fetch_add(1, std::memory_order_release);
    }
    return;
  }
  std::array<std::uint64_t, DirtyWordCount> WrittenBits {};
  SetBitmapRange(WrittenBits, ByteOffset, ByteOffset + WrittenLength);
  for (std::size_t Word = 0; Word < DirtyWordCount; ++Word) {
    Page.DirtyBytes[Word] &= ~(Snapshot.DirtyBytes[Word] & WrittenBits[Word]);
  }
  UpdateDirtyPageCountOnClearLocked(WasDirty, Page);
}

void WasmGuestSharedFileChunk::UpdateDirtyPageCountOnClearLocked(bool WasDirty, const PageState& Page) noexcept {
  if (WasDirty && !AnyBitmapBits(Page.DirtyBytes)) {
    DirtyPageCount.fetch_sub(1, std::memory_order_release);
  }
}

std::optional<WasmGuestSharedFileBacking::PageView> WasmGuestSharedFileBacking::AcquirePage(
  const std::shared_ptr<const WasmGuestFileSource>& FileSource, std::uint64_t FileOffset, std::uint32_t ValidBytes) noexcept {
  if (!FileSource || !FileSource->IsRegularFile() || FileSource->GetFileDescriptor() < 0 || (FileOffset & (GuestPageSize - 1)) != 0 ||
      ValidBytes > GuestPageSize) {
    SetError(EINVAL);
    return std::nullopt;
  }
  const std::uint64_t MaximumFileOffset = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
  if (FileOffset > MaximumFileOffset || ValidBytes > MaximumFileOffset - FileOffset) {
    SetError(EOVERFLOW);
    return std::nullopt;
  }

  std::shared_ptr<WasmGuestSharedFileChunk> Chunk;
  std::uint64_t CurrentHostPageSize {};
  std::uint64_t ChunkFileOffset {};
  CacheKey Key {};
  auto FindExistingLocked = [&]() -> std::shared_ptr<WasmGuestSharedFileChunk> {
    auto Existing = Chunks.find(Key);
    if (Existing == Chunks.end()) {
      return {};
    }
    auto ExistingChunk = Existing->second.lock();
    if (!ExistingChunk) {
      Chunks.erase(Existing);
    }
    return ExistingChunk;
  };

  {
    std::lock_guard CacheLock {Mutex};
    if (HostPageSize == 0) {
      errno = 0;
      static const long CachedHostPageSize = []() noexcept -> long {
        const long Value = ::sysconf(_SC_PAGESIZE);
        return Value > 0 ? Value : 0;
      }();
      const long RawHostPageSize = CachedHostPageSize > 0 ? CachedHostPageSize : ::sysconf(_SC_PAGESIZE);
      if (RawHostPageSize <= 0) {
        const int Error = errno;
        SetError(Error != 0 ? Error : EINVAL);
        return std::nullopt;
      }
      const std::uint64_t CandidateHostPageSize = static_cast<std::uint64_t>(RawHostPageSize);
      if (CandidateHostPageSize < GuestPageSize || (CandidateHostPageSize % GuestPageSize) != 0 ||
          CandidateHostPageSize / GuestPageSize > std::numeric_limits<std::size_t>::max()) {
        SetError(EOPNOTSUPP);
        return std::nullopt;
      }
      // Do not publish unusable geometry. If sysconf reports an unsupported
      // size, a later acquisition must repeat the lookup and validation.
      HostPageSize = CandidateHostPageSize;
    }
    CurrentHostPageSize = HostPageSize;
    ChunkFileOffset = FileOffset - (FileOffset % CurrentHostPageSize);
    Key = {FileSource->GetDevice(), FileSource->GetInode(), ChunkFileOffset};
    Chunk = FindExistingLocked();
  }

  if (!Chunk) {
    // Construct outside the cache lock. A second lookup before publication
    // lets a concurrent winner retain the page view without replacing it.
    std::shared_ptr<WasmGuestSharedFileChunk> Candidate;
    int CreationError {};
    errno = 0;
    auto Backing = WasmGuestBacking::Allocate(CurrentHostPageSize);
    if (!Backing) {
      CreationError = errno != 0 ? errno : ENOMEM;
    } else {
      try {
        Candidate =
          std::shared_ptr<WasmGuestSharedFileChunk>(new WasmGuestSharedFileChunk {ChunkFileOffset, CurrentHostPageSize, std::move(Backing)});
      } catch (const std::bad_alloc&) {
        CreationError = ENOMEM;
      } catch (const std::length_error&) {
        CreationError = ENOMEM;
      }
    }

    try {
      std::lock_guard CacheLock {Mutex};
      Chunk = FindExistingLocked();
      if (!Chunk && Candidate) {
        const auto [It, Inserted] = Chunks.emplace(Key, Candidate);
        if (Inserted) {
          Chunk = Candidate;
        } else {
          Chunk = It->second.lock();
          if (!Chunk) {
            It->second = Candidate;
            Chunk = Candidate;
          }
        }
      }
      if (Chunk && Chunks.size() > 256) {
        for (auto It = Chunks.begin(); It != Chunks.end();) {
          if (It->second.expired()) {
            It = Chunks.erase(It);
          } else {
            ++It;
          }
        }
      }
    } catch (const std::bad_alloc&) {
      CreationError = ENOMEM;
      Chunk.reset();
    } catch (const std::length_error&) {
      CreationError = ENOMEM;
      Chunk.reset();
    }

    if (!Chunk) {
      SetError(CreationError != 0 ? CreationError : ENOMEM);
      return std::nullopt;
    }
    // Candidate may have lost a publication race. Its allocation is released
    // here, after CacheLock has left scope.
  }

  const std::uint64_t PageDelta = FileOffset - ChunkFileOffset;
  const std::size_t PageIndex = static_cast<std::size_t>(PageDelta / GuestPageSize);
  if (PageIndex >= Chunk->Pages.size() || PageDelta > std::numeric_limits<std::uint64_t>::max() - Chunk->Backing->HostBase()) {
    SetError(EOVERFLOW);
    return std::nullopt;
  }

  std::array<std::uint8_t, GuestPageSize> InitialPage {};
  for (;;) {
    InitialPage.fill(0);
    bool WasInitialized {};
    {
      std::lock_guard PageLock {Chunk->Mutex};
      WasInitialized = Chunk->Pages[PageIndex].Initialized;
    }

    int ReadError {};
    if (!WasInitialized && ValidBytes != 0) {
      std::uint32_t ReadBytes {};
      while (ReadBytes < ValidBytes) {
        errno = 0;
        const ssize_t Result = ::pread(FileSource->GetFileDescriptor(), InitialPage.data() + ReadBytes, ValidBytes - ReadBytes,
                                       static_cast<off_t>(FileOffset + ReadBytes));
        if (Result < 0) {
          if (errno == EINTR) {
            continue;
          }
          ReadError = errno != 0 ? errno : EIO;
          break;
        }
        if (Result == 0) {
          // A concurrent truncate may produce a short page. Keep the unread
          // tail zero and let the address-space EOF snapshot remain authoritative.
          break;
        }
        if (static_cast<std::uint64_t>(Result) > ValidBytes - ReadBytes) {
          ReadError = EIO;
          break;
        }
        ReadBytes += static_cast<std::uint32_t>(Result);
      }
    }

    bool RetryRead {};
    {
      // File I/O stays outside both locks. Publication follows the global
      // guest-memory -> chunk-metadata lock order so no guest access can
      // observe a partially initialized page.
      WasmGuestMemoryGuard MemoryGuard;
      std::lock_guard PageLock {Chunk->Mutex};
      auto& Page = Chunk->Pages[PageIndex];
      auto* PageBytes = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(Chunk->Backing->HostBase() + PageDelta));
      if (!Page.Initialized) {
        if (WasInitialized && ValidBytes != 0) {
          // A prepared page was reset after the first check. Read it again
          // rather than publishing an empty temporary buffer.
          RetryRead = true;
        } else if (ReadError != 0) {
          SetError(ReadError);
          return std::nullopt;
        } else {
          Page.DirtyBytes.fill(0);
          BumpGeneration(Page.DirtyGeneration);
          std::memcpy(PageBytes, InitialPage.data(), GuestPageSize);
          Page.Initialized = true;
        }
      }
      if (!RetryRead && Page.Initialized && FileSource->IsWritable()) {
        Page.WritableFileSource = FileSource;
      }
    }
    if (!RetryRead) {
      break;
    }
  }

  return PageView {Chunk, Chunk->Backing->HostBase() + PageDelta};
}

int WasmGuestSharedFileBacking::CollectFileChunks(
  std::uint64_t Device, std::uint64_t Inode,
  std::vector<std::shared_ptr<WasmGuestSharedFileChunk>>& Out) noexcept {
  return CollectFileChunksInRange(Device, Inode, 0, std::numeric_limits<std::uint64_t>::max(), Out);
}

int WasmGuestSharedFileBacking::CollectFileChunksInRange(
  std::uint64_t Device, std::uint64_t Inode, std::uint64_t Begin, std::uint64_t End,
  std::vector<std::shared_ptr<WasmGuestSharedFileChunk>>& Out) noexcept {
  Out.clear();
  if (Begin >= End) {
    return 0;
  }
  try {
    std::lock_guard CacheLock {Mutex};
    if (HostPageSize == 0) {
      return 0;
    }
    // AcquirePage keys the ordered cache by device, inode and host-aligned
    // offset. A partial first page must also be retained through the merge.
    const auto First = Begin - Begin % HostPageSize;
    for (auto It = Chunks.lower_bound(CacheKey {Device, Inode, First}); It != Chunks.end();) {
      if (It->first.Device != Device || It->first.Inode != Inode || It->first.BaseFileOffset >= End) {
        break;
      }

      auto Chunk = It->second.lock();
      if (!Chunk) {
        It = Chunks.erase(It);
        continue;
      }
      Out.push_back(std::move(Chunk));
      ++It;
    }
  } catch (const std::bad_alloc&) {
    // The cache lock has been released before destroying partial owners.
    Out.clear();
    return -ENOMEM;
  } catch (const std::length_error&) {
    Out.clear();
    return -ENOMEM;
  }
  return 0;
}

void WasmGuestSharedFileBacking::UpdateInitializedBytes(
  std::span<const std::shared_ptr<WasmGuestSharedFileChunk>> FileChunks, std::uint64_t FileOffset,
  std::span<const std::byte> Bytes) noexcept {
  if (Bytes.empty() || Bytes.size() > std::numeric_limits<std::uint64_t>::max() - FileOffset) {
    return;
  }
  const std::uint64_t RangeEnd = FileOffset + Bytes.size();

  for (const auto& Chunk : FileChunks) {
    if (!Chunk || !Chunk->Backing || Chunk->BaseFileOffset > std::numeric_limits<std::uint64_t>::max() - Chunk->HostPageSize) {
      continue;
    }
    const std::uint64_t ChunkEnd = Chunk->BaseFileOffset + Chunk->HostPageSize;
    const std::uint64_t ChunkBegin = std::max(FileOffset, Chunk->BaseFileOffset);
    const std::uint64_t ChunkRangeEnd = std::min(RangeEnd, ChunkEnd);
    if (ChunkBegin >= ChunkRangeEnd) {
      continue;
    }

    std::lock_guard PageLock {Chunk->Mutex};
    for (std::size_t PageIndex = 0; PageIndex < Chunk->Pages.size(); ++PageIndex) {
      const std::uint64_t PageDelta = static_cast<std::uint64_t>(PageIndex) * GuestPageSize;
      if (PageDelta > std::numeric_limits<std::uint64_t>::max() - Chunk->BaseFileOffset ||
          PageDelta > std::numeric_limits<std::uint64_t>::max() - Chunk->Backing->HostBase()) {
        continue;
      }
      const std::uint64_t PageFileOffset = Chunk->BaseFileOffset + PageDelta;
      const std::uint64_t PageEnd = PageFileOffset + GuestPageSize;
      const std::uint64_t CopyBegin = std::max(ChunkBegin, PageFileOffset);
      const std::uint64_t CopyEnd = std::min(ChunkRangeEnd, PageEnd);
      if (!Chunk->Pages[PageIndex].Initialized || CopyBegin >= CopyEnd) {
        continue;
      }
      const std::size_t CopyLength = static_cast<std::size_t>(CopyEnd - CopyBegin);
      auto& Page = Chunk->Pages[PageIndex];
      const auto* Source = Bytes.data() + static_cast<std::size_t>(CopyBegin - FileOffset);
      auto* Destination = reinterpret_cast<std::byte*>(static_cast<std::uintptr_t>(Chunk->Backing->HostBase() + PageDelta +
                                                                                  (CopyBegin - PageFileOffset)));
      std::memcpy(Destination, Source, CopyLength);
      const bool WasDirty = AnyBitmapBits(Page.DirtyBytes);
      ClearBitmapRange(Page.DirtyBytes, CopyBegin - PageFileOffset, CopyEnd - PageFileOffset);
      BumpGeneration(Page.DirtyGeneration);
      Chunk->UpdateDirtyPageCountOnClearLocked(WasDirty, Page);
    }
  }
}

void WasmGuestSharedFileBacking::MergeInitializedBytesPreservingDirty(
  std::span<const std::shared_ptr<WasmGuestSharedFileChunk>> FileChunks, std::uint64_t FileOffset,
  std::span<const std::byte> Bytes) noexcept {
  if (Bytes.empty() || Bytes.size() > std::numeric_limits<std::uint64_t>::max() - FileOffset) {
    return;
  }
  const std::uint64_t RangeEnd = FileOffset + Bytes.size();

  for (const auto& Chunk : FileChunks) {
    if (!Chunk || !Chunk->Backing || Chunk->BaseFileOffset > std::numeric_limits<std::uint64_t>::max() - Chunk->HostPageSize) {
      continue;
    }
    const std::uint64_t ChunkEnd = Chunk->BaseFileOffset + Chunk->HostPageSize;
    const std::uint64_t ChunkBegin = std::max(FileOffset, Chunk->BaseFileOffset);
    const std::uint64_t ChunkRangeEnd = std::min(RangeEnd, ChunkEnd);
    if (ChunkBegin >= ChunkRangeEnd) {
      continue;
    }

    std::lock_guard PageLock {Chunk->Mutex};
    for (std::size_t PageIndex = 0; PageIndex < Chunk->Pages.size(); ++PageIndex) {
      if (PageIndex > std::numeric_limits<std::uint64_t>::max() / GuestPageSize) {
        continue;
      }
      const std::uint64_t PageDelta = static_cast<std::uint64_t>(PageIndex) * GuestPageSize;
      if (PageDelta > std::numeric_limits<std::uint64_t>::max() - Chunk->BaseFileOffset ||
          PageDelta > std::numeric_limits<std::uint64_t>::max() - Chunk->Backing->HostBase()) {
        continue;
      }
      const std::uint64_t PageFileOffset = Chunk->BaseFileOffset + PageDelta;
      if (PageFileOffset > std::numeric_limits<std::uint64_t>::max() - GuestPageSize ||
          PageDelta > Chunk->HostPageSize || Chunk->HostPageSize - PageDelta < GuestPageSize) {
        continue;
      }
      const std::uint64_t PageEnd = PageFileOffset + GuestPageSize;
      const std::uint64_t CopyBegin = std::max(ChunkBegin, PageFileOffset);
      const std::uint64_t CopyEnd = std::min(ChunkRangeEnd, PageEnd);
      if (!Chunk->Pages[PageIndex].Initialized || CopyBegin >= CopyEnd) {
        continue;
      }

      const std::uint64_t PageByteBegin = CopyBegin - PageFileOffset;
      const std::uint64_t PageByteEnd = CopyEnd - PageFileOffset;
      const std::uint64_t SourceOffset = CopyBegin - FileOffset;
      const std::uint64_t HostAddress = Chunk->Backing->HostBase() + PageDelta;
      if (HostAddress > std::numeric_limits<std::uintptr_t>::max() ||
          PageByteBegin > std::numeric_limits<std::uintptr_t>::max() - static_cast<std::uintptr_t>(HostAddress) ||
          SourceOffset > Bytes.size() || PageByteEnd - PageByteBegin > Bytes.size() - SourceOffset) {
        continue;
      }

      auto& Page = Chunk->Pages[PageIndex];
      auto* Destination = reinterpret_cast<std::byte*>(static_cast<std::uintptr_t>(HostAddress + PageByteBegin));
      const auto* Source = Bytes.data() + static_cast<std::size_t>(SourceOffset);
      bool CopiedAny {};
      for (std::uint64_t PageByte = PageByteBegin; PageByte < PageByteEnd; ++PageByte) {
        const std::uint64_t DirtyMask = std::uint64_t {1} << (PageByte % 64);
        if ((Page.DirtyBytes[static_cast<std::size_t>(PageByte / 64)] & DirtyMask) != 0) {
          continue;
        }
        const std::size_t RangeOffset = static_cast<std::size_t>(PageByte - PageByteBegin);
        Destination[RangeOffset] = Source[RangeOffset];
        CopiedAny = true;
      }
      if (CopiedAny) {
        // Readback updates only currently clean bytes and never changes the
        // dirty bitmap. Bump the page generation so any writeback snapshot
        // taken before this cache update cannot retire dirty state against a
        // stale byte image.
        BumpGeneration(Page.DirtyGeneration);
      }
    }
  }
}

void WasmGuestSharedFileBacking::ZeroInitializedRange(
  std::span<const std::shared_ptr<WasmGuestSharedFileChunk>> FileChunks, std::uint64_t FileBegin,
  std::uint64_t FileEnd) noexcept {
  if (FileBegin >= FileEnd) {
    return;
  }

  for (const auto& Chunk : FileChunks) {
    if (!Chunk || !Chunk->Backing || Chunk->BaseFileOffset > std::numeric_limits<std::uint64_t>::max() - Chunk->HostPageSize) {
      continue;
    }
    const std::uint64_t ChunkEnd = Chunk->BaseFileOffset + Chunk->HostPageSize;
    const std::uint64_t ChunkBegin = std::max(FileBegin, Chunk->BaseFileOffset);
    const std::uint64_t ChunkRangeEnd = std::min(FileEnd, ChunkEnd);
    if (ChunkBegin >= ChunkRangeEnd) {
      continue;
    }

    std::lock_guard PageLock {Chunk->Mutex};
    for (std::size_t PageIndex = 0; PageIndex < Chunk->Pages.size(); ++PageIndex) {
      if (PageIndex > std::numeric_limits<std::uint64_t>::max() / GuestPageSize) {
        continue;
      }
      const std::uint64_t PageDelta = static_cast<std::uint64_t>(PageIndex) * GuestPageSize;
      if (PageDelta > Chunk->HostPageSize || PageDelta > std::numeric_limits<std::uint64_t>::max() - Chunk->BaseFileOffset ||
          PageDelta > std::numeric_limits<std::uint64_t>::max() - Chunk->Backing->HostBase()) {
        continue;
      }
      const std::uint64_t PageFileOffset = Chunk->BaseFileOffset + PageDelta;
      if (PageFileOffset > std::numeric_limits<std::uint64_t>::max() - GuestPageSize) {
        continue;
      }
      const std::uint64_t PageEnd = PageFileOffset + GuestPageSize;
      const std::uint64_t ZeroBegin = std::max(ChunkBegin, PageFileOffset);
      const std::uint64_t ZeroEnd = std::min(ChunkRangeEnd, PageEnd);
      if (!Chunk->Pages[PageIndex].Initialized || ZeroBegin >= ZeroEnd) {
        continue;
      }

      const std::uint64_t HostPageAddress = Chunk->Backing->HostBase() + PageDelta;
      const std::uint64_t PageByteOffset = ZeroBegin - PageFileOffset;
      if (HostPageAddress > std::numeric_limits<std::uintptr_t>::max() ||
          PageByteOffset > std::numeric_limits<std::uintptr_t>::max() - static_cast<std::uintptr_t>(HostPageAddress)) {
        continue;
      }
      auto* Destination = reinterpret_cast<void*>(static_cast<std::uintptr_t>(HostPageAddress + PageByteOffset));
      std::memset(Destination, 0, static_cast<std::size_t>(ZeroEnd - ZeroBegin));
      auto& Page = Chunk->Pages[PageIndex];
      const bool WasDirty = AnyBitmapBits(Page.DirtyBytes);
      ClearBitmapRange(Page.DirtyBytes, ZeroBegin - PageFileOffset, ZeroEnd - PageFileOffset);
      BumpGeneration(Page.DirtyGeneration);
      Chunk->UpdateDirtyPageCountOnClearLocked(WasDirty, Page);
    }
  }
}

void WasmGuestSharedFileBacking::ResetInitializedPages(
  std::span<const std::shared_ptr<WasmGuestSharedFileChunk>> FileChunks, std::uint64_t FileBegin,
  std::uint64_t FileEnd) noexcept {
  if (FileBegin >= FileEnd || (FileBegin & (GuestPageSize - 1)) != 0 || (FileEnd & (GuestPageSize - 1)) != 0) {
    return;
  }

  for (const auto& Chunk : FileChunks) {
    if (!Chunk || !Chunk->Backing || Chunk->BaseFileOffset > std::numeric_limits<std::uint64_t>::max() - Chunk->HostPageSize) {
      continue;
    }
    const std::uint64_t ChunkEnd = Chunk->BaseFileOffset + Chunk->HostPageSize;
    const std::uint64_t ChunkBegin = std::max(FileBegin, Chunk->BaseFileOffset);
    const std::uint64_t ChunkRangeEnd = std::min(FileEnd, ChunkEnd);
    if (ChunkBegin >= ChunkRangeEnd) {
      continue;
    }

    std::lock_guard PageLock {Chunk->Mutex};
    for (std::size_t PageIndex = 0; PageIndex < Chunk->Pages.size(); ++PageIndex) {
      const std::uint64_t PageDelta = static_cast<std::uint64_t>(PageIndex) * GuestPageSize;
      if (PageDelta > Chunk->HostPageSize || PageDelta > std::numeric_limits<std::uint64_t>::max() - Chunk->BaseFileOffset ||
          PageDelta > std::numeric_limits<std::uint64_t>::max() - Chunk->Backing->HostBase()) {
        continue;
      }
      const std::uint64_t PageFileOffset = Chunk->BaseFileOffset + PageDelta;
      if (PageFileOffset < ChunkBegin || PageFileOffset > std::numeric_limits<std::uint64_t>::max() - GuestPageSize ||
          PageFileOffset + GuestPageSize > ChunkRangeEnd) {
        continue;
      }
      auto& Page = Chunk->Pages[PageIndex];
      if (!Page.Initialized) {
        continue;
      }
      auto* PageBytes = reinterpret_cast<void*>(static_cast<std::uintptr_t>(Chunk->Backing->HostBase() + PageDelta));
      std::memset(PageBytes, 0, static_cast<std::size_t>(GuestPageSize));
      const bool WasDirty = AnyBitmapBits(Page.DirtyBytes);
      Page.Initialized = false;
      Page.DirtyBytes.fill(0);
      BumpGeneration(Page.DirtyGeneration);
      Chunk->UpdateDirtyPageCountOnClearLocked(WasDirty, Page);
      Page.WritableFileSource.reset();
    }
  }
}

void WasmGuestSharedFileBacking::ResetPreparedFileGrowth(std::uint64_t Device, std::uint64_t Inode,
                                                         std::uint64_t FileBegin, std::uint64_t FileEnd) noexcept {
  if (FileBegin >= FileEnd || (FileBegin & (GuestPageSize - 1)) != 0 || (FileEnd & (GuestPageSize - 1)) != 0) {
    return;
  }

  std::lock_guard CacheLock {Mutex};
  for (const auto& [Key, WeakChunk] : Chunks) {
    if (Key.Device != Device || Key.Inode != Inode) {
      continue;
    }
    auto Chunk = WeakChunk.lock();
    if (!Chunk || !Chunk->Backing || Chunk->BaseFileOffset > std::numeric_limits<std::uint64_t>::max() - Chunk->HostPageSize) {
      continue;
    }
    const std::uint64_t ChunkEnd = Chunk->BaseFileOffset + Chunk->HostPageSize;
    const std::uint64_t ChunkBegin = std::max(FileBegin, Chunk->BaseFileOffset);
    const std::uint64_t ChunkRangeEnd = std::min(FileEnd, ChunkEnd);
    if (ChunkBegin >= ChunkRangeEnd) {
      continue;
    }

    std::lock_guard PageLock {Chunk->Mutex};
    for (std::size_t PageIndex = 0; PageIndex < Chunk->Pages.size(); ++PageIndex) {
      const std::uint64_t PageDelta = static_cast<std::uint64_t>(PageIndex) * GuestPageSize;
      if (PageDelta > Chunk->HostPageSize || PageDelta > std::numeric_limits<std::uint64_t>::max() - Chunk->BaseFileOffset ||
          PageDelta > std::numeric_limits<std::uint64_t>::max() - Chunk->Backing->HostBase()) {
        continue;
      }
      const std::uint64_t PageFileOffset = Chunk->BaseFileOffset + PageDelta;
      if (PageFileOffset < ChunkBegin || PageFileOffset > std::numeric_limits<std::uint64_t>::max() - GuestPageSize ||
          PageFileOffset + GuestPageSize > ChunkRangeEnd) {
        continue;
      }
      auto& Page = Chunk->Pages[PageIndex];
      if (!Page.Initialized) {
        continue;
      }
      auto* PageBytes = reinterpret_cast<void*>(static_cast<std::uintptr_t>(Chunk->Backing->HostBase() + PageDelta));
      std::memset(PageBytes, 0, static_cast<std::size_t>(GuestPageSize));
      const bool WasDirty = AnyBitmapBits(Page.DirtyBytes);
      Page.Initialized = false;
      Page.DirtyBytes.fill(0);
      BumpGeneration(Page.DirtyGeneration);
      Chunk->UpdateDirtyPageCountOnClearLocked(WasDirty, Page);
      Page.WritableFileSource.reset();
    }
  }
}

void WasmGuestSharedFileBacking::CommitFileSizeChange(
  std::span<const std::shared_ptr<WasmGuestSharedFileChunk>> FileChunks, std::uint64_t OldSize,
  std::uint64_t NewSize, std::uint64_t RoundedNewSize, bool ZeroNewlyExposedBytes) noexcept {
  if (OldSize == NewSize) {
    return;
  }

  for (const auto& Chunk : FileChunks) {
    if (!Chunk || !Chunk->Backing) {
      continue;
    }

    std::lock_guard PageLock {Chunk->Mutex};
    for (std::size_t PageIndex = 0; PageIndex < Chunk->Pages.size(); ++PageIndex) {
      const std::uint64_t PageDelta = static_cast<std::uint64_t>(PageIndex) * GuestPageSize;
      const std::uint64_t FilePageOffset = Chunk->BaseFileOffset + PageDelta;
      auto& Page = Chunk->Pages[PageIndex];
      auto* PageBytes = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(Chunk->Backing->HostBase() + PageDelta));

      if (NewSize < OldSize) {
        if (FilePageOffset >= RoundedNewSize) {
          // The page is now beyond EOF even if no current VMA references it.
          // Clear its bytes and make the next mapping reload it as a zero page.
          std::memset(PageBytes, 0, GuestPageSize);
          const bool WasDirty = AnyBitmapBits(Page.DirtyBytes);
          Page.Initialized = false;
          Page.DirtyBytes.fill(0);
          BumpGeneration(Page.DirtyGeneration);
          Chunk->UpdateDirtyPageCountOnClearLocked(WasDirty, Page);
          Page.WritableFileSource.reset();
        } else if ((NewSize & (GuestPageSize - 1)) != 0 &&
                   FilePageOffset == (NewSize & ~(GuestPageSize - 1)) && Page.Initialized) {
          const std::uint64_t TailOffset = NewSize - FilePageOffset;
          std::memset(PageBytes + TailOffset, 0, static_cast<std::size_t>(GuestPageSize - TailOffset));
          const bool WasDirty = AnyBitmapBits(Page.DirtyBytes);
          ClearBitmapRange(Page.DirtyBytes, TailOffset, GuestPageSize);
          BumpGeneration(Page.DirtyGeneration);
          Chunk->UpdateDirtyPageCountOnClearLocked(WasDirty, Page);
        }
        continue;
      }

      // Generic filesystems zero newly exposed bytes in a dirty old EOF page,
      // then the page-cache truncation clears the tail of the new EOF page.
      // shmem growth only updates i_size, so it preserves dirty bytes in the
      // former EOF page. The selected policy comes from fstatfs before the
      // host truncate and keeps every guest alias coherent with that filesystem.
      if (!ZeroNewlyExposedBytes) {
        continue;
      }
      const std::uint64_t ZeroBegin = std::max(OldSize, FilePageOffset);
      const std::uint64_t FilePageEnd = FilePageOffset + GuestPageSize;
      const std::uint64_t ZeroEnd = std::min(RoundedNewSize, FilePageEnd);
      if (Page.Initialized && ZeroBegin < ZeroEnd) {
        const std::uint64_t PageOffset = ZeroBegin - FilePageOffset;
        std::memset(PageBytes + PageOffset, 0, static_cast<std::size_t>(ZeroEnd - ZeroBegin));
        const bool WasDirty = AnyBitmapBits(Page.DirtyBytes);
        ClearBitmapRange(Page.DirtyBytes, PageOffset, ZeroEnd - FilePageOffset);
        BumpGeneration(Page.DirtyGeneration);
        Chunk->UpdateDirtyPageCountOnClearLocked(WasDirty, Page);
      }
    }
  }
}
} // namespace FEXCore::CPU
