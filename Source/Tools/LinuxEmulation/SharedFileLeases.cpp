// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/SharedFileLeases.h"

#include "Tools/LinuxEmulation/FileVerity.h"
#include "Interface/Core/Runtime/GuestBacking.h"
#include "Tools/LinuxEmulation/SharedMemoryAccess.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>

namespace FEXCore::CPU {
namespace {
  int ErrorFromErrno() noexcept {
    return -(errno != 0 ? errno : EIO);
  }

  struct WritableFileInfo {
    uint64_t Device {};
    uint64_t Inode {};
    uint64_t Size {};
  };

  std::optional<WritableFileInfo> InspectWritableFile(int FD) noexcept {
    if (FD < 0) {
      errno = EBADF;
      return {};
    }

    errno = 0;
    const int Flags = ::fcntl(FD, F_GETFL);
    if (Flags < 0) {
      return {};
    }
#ifdef O_PATH
    if ((Flags & O_PATH) != 0) {
      errno = EBADF;
      return {};
    }
#endif
    if ((Flags & O_ACCMODE) != O_RDWR || (Flags & (O_APPEND | O_DIRECT)) != 0) {
      errno = EACCES;
      return {};
    }

    struct stat Status {};
    errno = 0;
    if (::fstat(FD, &Status) != 0) {
      return {};
    }
    if (!S_ISREG(Status.st_mode)) {
      errno = EOPNOTSUPP;
      return {};
    }
    if (Status.st_size < 0) {
      errno = EOVERFLOW;
      return {};
    }
    return WritableFileInfo {static_cast<uint64_t>(Status.st_dev), static_cast<uint64_t>(Status.st_ino),
                             static_cast<uint64_t>(Status.st_size)};
  }

  std::optional<uint64_t> WritableFileSize(int FD) noexcept {
    if (FD < 0) {
      return {};
    }
    const int Flags = ::fcntl(FD, F_GETFL);
    if (Flags < 0 || (Flags & O_ACCMODE) != O_RDWR || (Flags & (O_APPEND | O_DIRECT))) {
      return {};
    }
    struct stat Status {};
    if (::fstat(FD, &Status) != 0 || !S_ISREG(Status.st_mode) || Status.st_size < 0) {
      return {};
    }
    return static_cast<uint64_t>(Status.st_size);
  }

  bool ReadFilePage(int FD, uint64_t FileOffset, uint32_t ValidBytes,
                    std::array<std::byte, 4096>& Page) noexcept {
    if (FileOffset > static_cast<uint64_t>(std::numeric_limits<off_t>::max()) ||
        ValidBytes > static_cast<uint64_t>(std::numeric_limits<off_t>::max()) - FileOffset) {
      errno = EOVERFLOW;
      return false;
    }
    Page.fill(std::byte {});
    uint32_t ReadBytes {};
    while (ReadBytes < ValidBytes) {
      const uint64_t CurrentOffset = FileOffset + ReadBytes;
      const auto RequestBytes = static_cast<std::size_t>(ValidBytes - ReadBytes);
      errno = 0;
      const ssize_t Result = ::pread(FD, Page.data() + ReadBytes, RequestBytes, static_cast<off_t>(CurrentOffset));
      if (Result < 0) {
        if (errno == EINTR) continue;
        return false;
      }
      if (Result == 0) {
        // The metadata snapshot says these bytes were readable, so a short
        // EOF means the page changed while it was being initialized.
        errno = ESTALE;
        return false;
      }
      if (static_cast<uint64_t>(Result) > ValidBytes - ReadBytes) {
        errno = EIO;
        return false;
      }
      ReadBytes += static_cast<uint32_t>(Result);
    }
    return true;
  }
} // namespace

WasmSharedFileLeases::WasmSharedFileLeases(WasmSharedMemoryAccess& Memory_,
                                         std::shared_ptr<const WasmGuestFileSource> ManagedFile_) noexcept
  : Memory {Memory_}
  , ManagedFile {std::move(ManagedFile_)}
  , ManagedSize {ManagedFile ? WritableFileSize(ManagedFile->GetFileDescriptor()) : std::nullopt} {}

void WasmSharedFileLeases::AdvanceToken() noexcept {
  if (NextToken == std::numeric_limits<uint64_t>::max()) {
    TokensExhausted = true;
  } else {
    ++NextToken;
  }
}

int WasmSharedFileLeases::RefreshManagedSize(std::optional<uint64_t> ObservedSize) noexcept {
  if (!ManagedFile || !ManagedSize) {
    return -EACCES;
  }

  const auto PinnedFileSize = WritableFileSize(ManagedFile->GetFileDescriptor());
  if (!PinnedFileSize || (ObservedSize && *PinnedFileSize != *ObservedSize)) {
    return -ESTALE;
  }
  const uint64_t CurrentSize = *PinnedFileSize;
  if (*ManagedSize == CurrentSize) {
    return 0;
  }
  const bool IsIdle = Leases.empty() && PagesByKey.empty() && PagesBySlot.empty();
  if (IsIdle) {
    ManagedSize = CurrentSize;
    return 0;
  }
  if (CurrentSize < *ManagedSize) {
    return -ESTALE;
  }

  // Active mappings may coexist with monotonic growth only when every retained
  // page still exposes the same valid file-byte span it did at acquisition.
  if (PagesByKey.empty() || PagesBySlot.size() != PagesByKey.size()) {
    return -EIO;
  }
  for (const auto& [Key, Page] : PagesByKey) {
    if (Page.LeaseCount == 0) {
      return -EIO;
    }
    if (Key.FileOffset >= CurrentSize ||
        std::min<uint64_t>(GuestPageSize, CurrentSize - Key.FileOffset) != Page.ValidBytes) {
      return -ESTALE;
    }
  }

  ManagedSize = CurrentSize;
  return 0;
}

int WasmSharedFileLeases::AcquireWritable(uint64_t Owner, int FD, uint64_t FileOffset, Lease& Out) noexcept {
  if (WritebackFrozen) {
    return -EIO;
  }
  if (ActiveFileWriteOwner) {
    return -EBUSY;
  }
  if (!ManagedFile) {
    return -EOPNOTSUPP;
  }
  return Acquire(Owner, FD, FileOffset, Out);
}

int WasmSharedFileLeases::Acquire(uint64_t Owner, int FD, uint64_t FileOffset, Lease& Out) noexcept {
  if (WritebackFrozen) {
    return -EIO;
  }
  if (ActiveFileWriteOwner) {
    return -EBUSY;
  }
  if ((FileOffset & (GuestPageSize - 1)) != 0) {
    return -EINVAL;
  }
  if (FileOffset > std::numeric_limits<uint64_t>::max() - GuestPageSize) {
    return -EOVERFLOW;
  }
  if (TokensExhausted) {
    return -EOVERFLOW;
  }

  auto FileInfo = WasmGuestBacking::OpenFileSource(FD, true, ManagedFile != nullptr);
  if (!FileInfo) {
    return ErrorFromErrno();
  }
  const auto& FileSource = FileInfo->FileSource;
  if (!FileSource || !FileSource->IsRegularFile()) {
    return -EOPNOTSUPP;
  }

  // Admission is checked against the retained descriptor before consulting
  // the page cache or publishing a lease. Once enabled, fs-verity also makes
  // the bytes immutable for the retained file source's lifetime.
  const int StableFD = FileSource->GetFileDescriptor();
  if (StableFD < 0) {
    return -EBADF;
  }
  if (ManagedFile) {
    if (!ManagedSize || FileSource->GetDevice() != ManagedFile->GetDevice() ||
        FileSource->GetInode() != ManagedFile->GetInode()) {
      return -EACCES;
    }
  } else if (!HasWasmFileVerity(StableFD)) {
    return -EOPNOTSUPP;
  }

  struct stat FileStatus {};
  errno = 0;
  if (::fstat(StableFD, &FileStatus) != 0) {
    return ErrorFromErrno();
  }
  if (!S_ISREG(FileStatus.st_mode)) {
    return -EOPNOTSUPP;
  }
  if (FileStatus.st_size < 0) {
    return -EOVERFLOW;
  }
  const uint64_t FileSize = static_cast<uint64_t>(FileStatus.st_size);
  if (ManagedFile) {
    if (const int RefreshResult = RefreshManagedSize(FileSize); RefreshResult != 0) {
      return RefreshResult;
    }
  }

  if (FileOffset >= FileSize) {
    return -EFAULT;
  }
  const uint64_t ValidLength = std::min<uint64_t>(GuestPageSize, FileSize - FileOffset);
  if (ValidLength == 0 || ValidLength > std::numeric_limits<uint32_t>::max()) {
    return -EFAULT;
  }
  const auto ValidBytes = static_cast<uint32_t>(ValidLength);

  const PageKey Key {FileSource->GetDevice(), FileSource->GetInode(), FileOffset};
  const auto Existing = PagesByKey.find(Key);
  if (Existing != PagesByKey.end()) {
    if (Existing->second.ValidBytes != ValidBytes) {
      return -ESTALE;
    }
    if (Existing->second.LeaseCount == std::numeric_limits<uint64_t>::max()) {
      return -EOVERFLOW;
    }
    try {
      const auto [LeaseIt, Inserted] = Leases.emplace(NextToken, LeaseRecord {Owner, Key});
      (void)LeaseIt;
      if (!Inserted) {
        return -EOVERFLOW;
      }
    } catch (...) {
      return -ENOMEM;
    }

    ++Existing->second.LeaseCount;
    Out = Lease {NextToken, Existing->second.Slot * GuestPageSize, Existing->second.ValidBytes};
    AdvanceToken();
    return 0;
  }

  const uint64_t SlotCount = Memory.Capacity() / GuestPageSize;
  uint64_t Slot {};
  for (const auto& [UsedSlot, UsedKey] : PagesBySlot) {
    (void)UsedKey;
    if (UsedSlot > Slot) break;
    if (UsedSlot == Slot) ++Slot;
  }
  if (Slot >= SlotCount) {
    return -ENOSPC;
  }

  std::array<std::byte, GuestPageSize> Page {};
  const auto& BackingFile = ManagedFile ? ManagedFile : FileSource;
  if (!ReadFilePage(BackingFile->GetFileDescriptor(), FileOffset, ValidBytes, Page)) {
    return ErrorFromErrno();
  }
  const uint64_t SharedOffset = Slot * GuestPageSize;
  const int WriteResult = Memory.Write(SharedOffset, std::span<const std::byte> {Page});
  if (WriteResult != 0) {
    return WriteResult;
  }

  const PageRecord Record {Slot, 1, ValidBytes, BackingFile};
  try {
    const auto [PageIt, PageInserted] = PagesByKey.emplace(Key, Record);
    if (!PageInserted) {
      return -EIO;
    }

    try {
      const auto [SlotIt, SlotInserted] = PagesBySlot.emplace(Slot, Key);
      (void)SlotIt;
      if (!SlotInserted) {
        PagesByKey.erase(PageIt);
        return -EIO;
      }
    } catch (...) {
      PagesByKey.erase(PageIt);
      return -ENOMEM;
    }

    try {
      const auto [LeaseIt, LeaseInserted] = Leases.emplace(NextToken, LeaseRecord {Owner, Key});
      (void)LeaseIt;
      if (!LeaseInserted) {
        PagesBySlot.erase(Slot);
        PagesByKey.erase(PageIt);
        return -EOVERFLOW;
      }
    } catch (...) {
      PagesBySlot.erase(Slot);
      PagesByKey.erase(PageIt);
      return -ENOMEM;
    }
  } catch (...) {
    return -ENOMEM;
  }

  Out = Lease {NextToken, SharedOffset, ValidBytes};
  AdvanceToken();
  return 0;
}

void WasmSharedFileLeases::ReleaseLease(LeaseMap::iterator It) noexcept {
  const auto Page = PagesByKey.find(It->second.Key);
  if (Page != PagesByKey.end()) {
    if (Page->second.LeaseCount > 1) {
      --Page->second.LeaseCount;
    } else {
      PagesBySlot.erase(Page->second.Slot);
      PagesByKey.erase(Page);
    }
  }
  Leases.erase(It);
}

int WasmSharedFileLeases::Release(uint64_t Owner, uint64_t Token) noexcept {
  if (WritebackFrozen) {
    return -EIO;
  }
  const auto LeaseIt = Leases.find(Token);
  if (LeaseIt == Leases.end()) {
    return -ENOENT;
  }
  if (LeaseIt->second.Owner != Owner) {
    return -EPERM;
  }
  if (ManagedFile) {
    const auto Page = PagesByKey.find(LeaseIt->second.Key);
    if (Page == PagesByKey.end()) {
      return -EIO;
    }
    // BeginFileWrite already flushed all existing shared bytes. During that
    // transaction releases only retire metadata; writing an arena page back
    // could overwrite newer file contents before EndFileWrite refreshes it.
    if (!ActiveFileWriteOwner && Page->second.LeaseCount == 1) {
      if (const int Result = FlushPage(Page->first, Page->second); Result != 0) {
        return Result;
      }
    }
  }

  ReleaseLease(LeaseIt);
  return 0;
}

int WasmSharedFileLeases::FlushPage(const PageKey& Key, const PageRecord& Page) noexcept {
  if (!ManagedFile || !ManagedSize) {
    return -ESTALE;
  }
  const int FD = ManagedFile->GetFileDescriptor();
  if (const int RefreshResult = RefreshManagedSize(std::nullopt); RefreshResult != 0) {
    return RefreshResult;
  }
  if (!ManagedSize || Key.FileOffset > *ManagedSize ||
      Page.ValidBytes > *ManagedSize - Key.FileOffset) {
    return -ESTALE;
  }
  if (Key.FileOffset > static_cast<uint64_t>(std::numeric_limits<off_t>::max()) ||
      Page.ValidBytes > static_cast<uint64_t>(std::numeric_limits<off_t>::max()) - Key.FileOffset) {
    return -EOVERFLOW;
  }
  std::array<std::byte, GuestPageSize> Bytes {};
  if (const int Result = Memory.Read(Page.Slot * GuestPageSize, std::span {Bytes}.first(Page.ValidBytes)); Result != 0) {
    return Result;
  }
  for (std::size_t Written = 0; Written < Page.ValidBytes;) {
    errno = 0;
    const auto Result = ::pwrite(FD, Bytes.data() + Written, Page.ValidBytes - Written, static_cast<off_t>(Key.FileOffset + Written));
    if (Result < 0 && errno == EINTR) {
      continue;
    }
    if (Result <= 0 || static_cast<std::size_t>(Result) > Page.ValidBytes - Written) {
      return Result < 0 ? ErrorFromErrno() : -EIO;
    }
    Written += static_cast<std::size_t>(Result);
  }
  int Result;
  do {
    errno = 0;
    Result = ::fdatasync(FD);
  } while (Result < 0 && errno == EINTR);
  return Result < 0 ? ErrorFromErrno() : 0;
}

int WasmSharedFileLeases::Flush(uint64_t Owner, uint64_t Token) noexcept {
  if (WritebackFrozen) {
    return -EIO;
  }
  if (ActiveFileWriteOwner) {
    return -EBUSY;
  }
  const auto Lease = Leases.find(Token);
  if (Lease == Leases.end()) {
    return -ENOENT;
  }
  if (Lease->second.Owner != Owner) {
    return -EPERM;
  }
  if (!ManagedFile) {
    return -EOPNOTSUPP;
  }
  const auto Page = PagesByKey.find(Lease->second.Key);
  return Page != PagesByKey.end() ? FlushPage(Page->first, Page->second) : -EIO;
}

int WasmSharedFileLeases::FlushFile(int FD) noexcept {
  if (WritebackFrozen) {
    return -EIO;
  }
  if (ActiveFileWriteOwner) {
    return -EBUSY;
  }
  if (!ManagedFile) {
    return -EOPNOTSUPP;
  }
  if (!ManagedSize) {
    return -EACCES;
  }
  if (FD < 0) {
    return -EBADF;
  }

  errno = 0;
  const int Flags = ::fcntl(FD, F_GETFL);
  if (Flags < 0) {
    return ErrorFromErrno();
  }
  const int AccessMode = Flags & O_ACCMODE;
  if ((Flags & O_PATH) != 0 || (AccessMode != O_RDONLY && AccessMode != O_WRONLY && AccessMode != O_RDWR)) {
    return -EBADF;
  }

  struct stat Status {};
  errno = 0;
  if (::fstat(FD, &Status) != 0) {
    return ErrorFromErrno();
  }
  if (!S_ISREG(Status.st_mode)) {
    return -EOPNOTSUPP;
  }
  if (Status.st_size < 0) {
    return -EOVERFLOW;
  }
  if (static_cast<uint64_t>(Status.st_dev) != ManagedFile->GetDevice() ||
      static_cast<uint64_t>(Status.st_ino) != ManagedFile->GetInode()) {
    return -EACCES;
  }
  const uint64_t FileSize = static_cast<uint64_t>(Status.st_size);
  if (const int RefreshResult = RefreshManagedSize(FileSize); RefreshResult != 0) {
    return RefreshResult;
  }

  for (const auto& [Key, Page] : PagesByKey) {
    if (Page.LeaseCount == 0 || Key.Device != ManagedFile->GetDevice() || Key.Inode != ManagedFile->GetInode()) {
      continue;
    }
    // FlushPage copies and writes a full lease page's valid file bytes and
    // calls fdatasync. On failure the page and all leases remain registered
    // so a later FlushFile, Flush, or Release can retry writeback.
    if (const int Result = FlushPage(Key, Page); Result != 0) {
      return Result;
    }
  }
  return 0;
}

int WasmSharedFileLeases::BeginFileWrite(uint64_t Owner, int FD) noexcept {
  if (WritebackFrozen) {
    return -EIO;
  }
  if (ActiveFileWriteOwner) {
    return -EBUSY;
  }

  // Flush all pre-transaction arena changes before host writes can mutate the
  // managed file. Publish ActiveFileWriteOwner only after this succeeds.
  if (const int Result = FlushFile(FD); Result != 0) {
    return Result;
  }
  ActiveFileShrink.reset();
  ActiveFileWriteOwner = Owner;
  return 0;
}

int WasmSharedFileLeases::BeginFileShrink(uint64_t Owner, int FD, uint64_t ExpectedSize) noexcept {
  if (WritebackFrozen) {
    return -EIO;
  }
  if (ActiveFileWriteOwner) {
    return -EBUSY;
  }
  if (!ManagedFile || !ManagedSize || !ManagedFile->IsWritable()) {
    return -EOPNOTSUPP;
  }

  const auto RequestFile = InspectWritableFile(FD);
  if (!RequestFile) {
    return ErrorFromErrno();
  }
  if (RequestFile->Device != ManagedFile->GetDevice() || RequestFile->Inode != ManagedFile->GetInode()) {
    return -EACCES;
  }

  const int StableFD = ManagedFile->GetFileDescriptor();
  const auto PinnedFile = InspectWritableFile(StableFD);
  if (!PinnedFile) {
    return ErrorFromErrno();
  }
  if (PinnedFile->Device != ManagedFile->GetDevice() || PinnedFile->Inode != ManagedFile->GetInode() ||
      PinnedFile->Device != RequestFile->Device || PinnedFile->Inode != RequestFile->Inode ||
      PinnedFile->Size != RequestFile->Size || PinnedFile->Size != *ManagedSize) {
    return -ESTALE;
  }
  const uint64_t OriginalSize = PinnedFile->Size;
  if (ExpectedSize == 0 || ExpectedSize >= OriginalSize) {
    return -EINVAL;
  }

  if (PagesBySlot.size() != PagesByKey.size()) {
    return -EIO;
  }
  for (const auto& [Key, Page] : PagesByKey) {
    if (Page.LeaseCount == 0 || Key.Device != ManagedFile->GetDevice() || Key.Inode != ManagedFile->GetInode() ||
        Page.ValidBytes == 0 || Page.ValidBytes > GuestPageSize ||
        Key.FileOffset > std::numeric_limits<uint64_t>::max() - Page.ValidBytes) {
      return -EIO;
    }
    const auto Slot = PagesBySlot.find(Page.Slot);
    if (Slot == PagesBySlot.end() || Slot->second.Device != Key.Device || Slot->second.Inode != Key.Inode ||
        Slot->second.FileOffset != Key.FileOffset) {
      return -EIO;
    }
    if (Key.FileOffset >= ExpectedSize ||
        std::min<uint64_t>(GuestPageSize, ExpectedSize - Key.FileOffset) != Page.ValidBytes) {
      // The caller must retire or unmap any page whose readable lease span
      // would change; this transaction preserves every live lease as-is.
      return -EOPNOTSUPP;
    }
  }

  // Flush all pre-transaction arena changes before the host performs the
  // shrink. All shape and identity checks above are read-only, so a rejected
  // shrink never changes registry state.
  if (const int Result = FlushFile(FD); Result != 0) {
    return Result;
  }
  // FlushFile may refresh ManagedSize if an uncoordinated size change raced
  // the preflight. Do not attach this shrink plan to a different old size.
  if (!ManagedSize || *ManagedSize != OriginalSize) {
    return -ESTALE;
  }
  ActiveFileShrink = FileShrinkPlan {OriginalSize, ExpectedSize};
  ActiveFileWriteOwner = Owner;
  return 0;
}

int WasmSharedFileLeases::EndFileWrite(uint64_t Owner) noexcept {
  if (WritebackFrozen) {
    return -EIO;
  }
  if (!ActiveFileWriteOwner) {
    return -EINVAL;
  }
  if (*ActiveFileWriteOwner != Owner) {
    return -EPERM;
  }
  if (!ManagedFile || !ManagedSize) {
    return -ESTALE;
  }

  const int StableFD = ManagedFile->GetFileDescriptor();
  if (ActiveFileShrink) {
    const auto CurrentFile = InspectWritableFile(StableFD);
    if (!CurrentFile) {
      return ErrorFromErrno();
    }
    if (CurrentFile->Device != ManagedFile->GetDevice() || CurrentFile->Inode != ManagedFile->GetInode()) {
      return -ESTALE;
    }
    const auto Plan = *ActiveFileShrink;
    if (CurrentFile->Size != Plan.ExpectedSize && CurrentFile->Size != Plan.OriginalSize) {
      return -ESTALE;
    }
    if (PagesBySlot.size() != PagesByKey.size()) {
      return -EIO;
    }

    // Validate every retained mapping before publishing any refreshed bytes.
    // A failed or canceled host shrink is safe only if the old page spans are
    // still present; a successful shrink must preserve those same spans.
    for (const auto& [Key, Page] : PagesByKey) {
      if (Page.LeaseCount == 0 || Key.Device != ManagedFile->GetDevice() || Key.Inode != ManagedFile->GetInode() ||
          Page.ValidBytes == 0 || Page.ValidBytes > GuestPageSize ||
          Key.FileOffset > std::numeric_limits<uint64_t>::max() - Page.ValidBytes || Key.FileOffset >= CurrentFile->Size) {
        return -ESTALE;
      }
      const auto Slot = PagesBySlot.find(Page.Slot);
      if (Slot == PagesBySlot.end() || Slot->second.Device != Key.Device || Slot->second.Inode != Key.Inode ||
          Slot->second.FileOffset != Key.FileOffset) {
        return -EIO;
      }
      const uint32_t CurrentValidBytes = static_cast<uint32_t>(
        std::min<uint64_t>(GuestPageSize, CurrentFile->Size - Key.FileOffset));
      if (CurrentValidBytes != Page.ValidBytes) {
        return -ESTALE;
      }
    }

    // Re-read from the pinned file, never from the arena. On a read or arena
    // write failure, ownership and the shrink plan remain active; retrying
    // repeats this refresh without allowing stale arena bytes to be flushed.
    for (const auto& [Key, Page] : PagesByKey) {
      std::array<std::byte, GuestPageSize> Bytes {};
      if (!ReadFilePage(StableFD, Key.FileOffset, Page.ValidBytes, Bytes)) {
        return ErrorFromErrno();
      }
      const int Result = Memory.Write(Page.Slot * GuestPageSize, std::span<const std::byte> {Bytes});
      if (Result != 0) {
        return Result;
      }
    }

    ManagedSize = CurrentFile->Size;
    ActiveFileShrink.reset();
    ActiveFileWriteOwner.reset();
    return 0;
  }

  const auto CurrentSize = WritableFileSize(StableFD);
  if (!CurrentSize || *CurrentSize < *ManagedSize) {
    return -ESTALE;
  }
  if (PagesBySlot.size() != PagesByKey.size()) {
    return -EIO;
  }

  // Validate every live record before changing any valid-byte metadata. An
  // append may extend an already leased partial page; truncation, a page that
  // is no longer present, or inconsistent registry state keeps the transaction
  // active and retryable without publishing a partial size update.
  for (const auto& [Key, Page] : PagesByKey) {
    if (Page.LeaseCount == 0 || Key.Device != ManagedFile->GetDevice() ||
        Key.Inode != ManagedFile->GetInode() || Key.FileOffset >= *CurrentSize) {
      return -ESTALE;
    }
    const auto Slot = PagesBySlot.find(Page.Slot);
    if (Slot == PagesBySlot.end() || Slot->second.Device != Key.Device ||
        Slot->second.Inode != Key.Inode || Slot->second.FileOffset != Key.FileOffset) {
      return -EIO;
    }
    const uint32_t NewValidBytes = static_cast<uint32_t>(
      std::min<uint64_t>(GuestPageSize, *CurrentSize - Key.FileOffset));
    if (NewValidBytes < Page.ValidBytes || NewValidBytes == 0) {
      return -ESTALE;
    }
  }

  // This update is non-allocating and occurs only after complete validation.
  // If a subsequent file read or arena write fails, active ownership remains
  // and a retry can safely repeat the entire file-to-arena refresh.
  ManagedSize = *CurrentSize;
  for (auto& [Key, Page] : PagesByKey) {
    Page.ValidBytes = static_cast<uint32_t>(std::min<uint64_t>(GuestPageSize, *CurrentSize - Key.FileOffset));
  }

  // Refresh only pages that still have live leases. Each iteration reads from
  // the registry's pinned managed descriptor and then publishes a full page,
  // with the unread tail zero-filled by ReadFilePage. Do not use FlushPage:
  // during this transaction the arena may contain bytes older than host writes.
  for (const auto& [Key, Page] : PagesByKey) {
    std::array<std::byte, GuestPageSize> Bytes {};
    if (Page.LeaseCount == 0) {
      continue;
    }
    if (!ReadFilePage(StableFD, Key.FileOffset, Page.ValidBytes, Bytes)) {
      return ErrorFromErrno();
    }
    const int Result = Memory.Write(Page.Slot * GuestPageSize, std::span<const std::byte> {Bytes});
    if (Result != 0) {
      return Result;
    }
  }

  ActiveFileWriteOwner.reset();
  return 0;
}

void WasmSharedFileLeases::ReleaseOwner(uint64_t Owner) noexcept {
  if (WritebackFrozen) {
    return;
  }

  if (ActiveFileWriteOwner) {
    if (*ActiveFileWriteOwner == Owner) {
      // Owner-exit reclamation gets one final file-to-arena refresh attempt.
      // If it still fails, keep the active registry state pinned and
      // permanently reject operations so stale arena bytes cannot be flushed.
      if (EndFileWrite(Owner) != 0) {
        WritebackFrozen = true;
        return;
      }
    }

    // During a transaction, releasing another owner's leases (or the writer's
    // leases after a successful End) is metadata-only; do not flush stale data.
    for (auto It = Leases.begin(); It != Leases.end();) {
      if (It->second.Owner == Owner) {
        auto Releasing = It++;
        ReleaseLease(Releasing);
      } else {
        ++It;
      }
    }
    return;
  }

  for (auto It = Leases.begin(); It != Leases.end();) {
    if (It->second.Owner == Owner) {
      const uint64_t Token = (It++)->first;
      // Failed managed writeback keeps the lease pinned for an explicit
      // retry by the broker rather than recycling the page.
      (void)Release(Owner, Token);
    } else {
      ++It;
    }
  }
}

} // namespace FEXCore::CPU
