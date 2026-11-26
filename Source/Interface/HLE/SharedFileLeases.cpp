// SPDX-License-Identifier: MIT
#include "FEXWasm/SharedFileLeases.h"

#include "FEXWasm/FileVerity.h"
#include "FEXWasm/GuestBacking.h"
#include "FEXWasm/SharedMemoryAccess.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace FEXCore::CPU {
namespace {
  int ErrorFromErrno() noexcept {
    return -(errno != 0 ? errno : EIO);
  }

  bool ReadFilePage(int FD, uint64_t FileOffset, uint32_t ValidBytes,
                    std::array<std::byte, 4096>& Page) noexcept {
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

WasmSharedFileLeases::WasmSharedFileLeases(WasmSharedMemoryAccess& Memory_) noexcept
  : Memory {Memory_} {}

void WasmSharedFileLeases::AdvanceToken() noexcept {
  if (NextToken == std::numeric_limits<uint64_t>::max()) {
    TokensExhausted = true;
  } else {
    ++NextToken;
  }
}

int WasmSharedFileLeases::Acquire(uint64_t Owner, int FD, uint64_t FileOffset, Lease& Out) noexcept {
  if ((FileOffset & (GuestPageSize - 1)) != 0) {
    return -EINVAL;
  }
  if (FileOffset > std::numeric_limits<uint64_t>::max() - GuestPageSize) {
    return -EOVERFLOW;
  }
  if (TokensExhausted) {
    return -EOVERFLOW;
  }

  auto FileInfo = WasmGuestBacking::OpenFileSource(FD, true, false);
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
  if (!HasWasmFileVerity(StableFD)) {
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
  if (!ReadFilePage(StableFD, FileOffset, ValidBytes, Page)) {
    return ErrorFromErrno();
  }
  const uint64_t SharedOffset = Slot * GuestPageSize;
  const int WriteResult = Memory.Write(SharedOffset, std::span<const std::byte> {Page});
  if (WriteResult != 0) {
    return WriteResult;
  }

  const PageRecord Record {Slot, 1, ValidBytes, FileSource};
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
  const auto LeaseIt = Leases.find(Token);
  if (LeaseIt == Leases.end()) {
    return -ENOENT;
  }
  if (LeaseIt->second.Owner != Owner) {
    return -EPERM;
  }

  ReleaseLease(LeaseIt);
  return 0;
}

void WasmSharedFileLeases::ReleaseOwner(uint64_t Owner) noexcept {
  for (auto It = Leases.begin(); It != Leases.end();) {
    if (It->second.Owner == Owner) {
      auto Current = It++;
      ReleaseLease(Current);
    } else {
      ++It;
    }
  }
}

} // namespace FEXCore::CPU
