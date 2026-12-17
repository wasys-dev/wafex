// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace FEXCore::CPU {
class WasmGuestBacking;

namespace FileBackingDetail {
// Keep each supported width visible to the compiler, including unaligned
// scalar stores. The caller has already validated the complete translation.
inline bool StoreValue(std::uint64_t HostAddress, std::span<const std::uint8_t> Bytes) noexcept {
  auto* Dest = reinterpret_cast<void*>(static_cast<std::uintptr_t>(HostAddress));
  switch (Bytes.size()) {
  case 1: std::memcpy(Dest, Bytes.data(), 1); break;
  case 2: std::memcpy(Dest, Bytes.data(), 2); break;
  case 4: std::memcpy(Dest, Bytes.data(), 4); break;
  case 8: std::memcpy(Dest, Bytes.data(), 8); break;
  case 16: std::memcpy(Dest, Bytes.data(), 16); break;
  default: return false;
  }
  return true;
}

// A nonzero bulk length requests a page-local MOVS span or a repeated
// STOS element. Ordinary stores retain their fixed-width contract.
struct PageStore {
  std::span<const std::uint8_t> Bytes;
  std::uint32_t BulkLength {};
  bool OrderedWords {};

  std::size_t Size() const noexcept {
    return BulkLength ? BulkLength : Bytes.size();
  }

  bool Commit(std::uint64_t HostAddress) const noexcept {
    if (!BulkLength) {
      return StoreValue(HostAddress, Bytes);
    }
    if (OrderedWords) {
      return CommitWords(HostAddress);
    }
    auto* Dest = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(HostAddress));
    if (Bytes.size() == BulkLength) {
      // Different guest mappings can point at the same bytes. A forward
      // copy into its own unread input must run element by element.
      const auto Src = reinterpret_cast<std::uintptr_t>(Bytes.data());
      if (HostAddress > Src && HostAddress - Src < BulkLength) {
        return false;
      }
      std::memmove(Dest, Bytes.data(), BulkLength);
      return true;
    }
    const auto Width = Bytes.size();
    if (Width == 1) {
      std::memset(Dest, Bytes.front(), BulkLength);
      return true;
    }
    if ((Width != 2 && Width != 4 && Width != 8) || BulkLength % Width != 0) {
      return false;
    }
    // STOS repeats the register value. Never reread guest bytes another
    // thread could have changed while this instruction is in progress.
    auto Fill = [&]<std::size_t N>() {
      for (std::size_t Offset = 0; Offset < BulkLength; Offset += N) {
        std::memcpy(Dest + Offset, Bytes.data(), N);
      }
    };
    switch (Width) {
    case 2: Fill.operator()<2>(); break;
    case 4: Fill.operator()<4>(); break;
    case 8: Fill.operator()<8>(); break;
    }
    return true;
  }

private:
  // A scalar loop is a sequence of separate aligned x86 accesses. Do not
  // replace it with memory.copy, widen it or reread an earlier fill store.
  bool CommitWords(std::uint64_t HostAddress) const noexcept {
    if ((HostAddress | BulkLength) & 3u) {
      return false;
    }
    auto* Dest = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(HostAddress));
    if (Bytes.size() == 4) {
      std::uint32_t Value;
      std::memcpy(&Value, Bytes.data(), sizeof(Value));
      for (std::size_t I = 0; I < BulkLength / 4; ++I) {
        __atomic_store_n(Dest + I, Value, __ATOMIC_SEQ_CST);
      }
      return true;
    }
    if (Bytes.size() != BulkLength || (reinterpret_cast<std::uintptr_t>(Bytes.data()) & 3u)) {
      return false;
    }
    const auto* Src = reinterpret_cast<const std::uint32_t*>(Bytes.data());
    for (std::size_t I = 0; I < BulkLength / 4; ++I) {
      const auto Value = __atomic_load_n(Src + I, __ATOMIC_SEQ_CST);
      __atomic_store_n(Dest + I, Value, __ATOMIC_SEQ_CST);
    }
    return true;
  }
};
} // namespace FileBackingDetail

// Stable reference to the file object behind a guest file mapping. Mappings
// retain this independently of the original guest descriptor so they can
// recreate file views and derive same-address-space shared-futex keys after
// the original descriptor is closed.
class FEX_DEFAULT_VISIBILITY WasmGuestFileSource final {
public:
  ~WasmGuestFileSource() noexcept;

  WasmGuestFileSource(const WasmGuestFileSource&) = delete;
  WasmGuestFileSource& operator=(const WasmGuestFileSource&) = delete;

  [[nodiscard]] int GetFileDescriptor() const noexcept {
    return FD;
  }

  [[nodiscard]] std::uint64_t GetDevice() const noexcept {
    return Device;
  }

  [[nodiscard]] std::uint64_t GetInode() const noexcept {
    return Inode;
  }

  [[nodiscard]] bool IsRegularFile() const noexcept {
    return RegularFile;
  }

  [[nodiscard]] bool IsZeroDevice() const noexcept {
    return ZeroDevice;
  }

  [[nodiscard]] bool IsWritable() const noexcept {
    return Writable;
  }

private:
  friend class WasmGuestBacking;
  WasmGuestFileSource(int FD, std::uint64_t Device, std::uint64_t Inode, bool RegularFile, bool ZeroDevice, bool Writable) noexcept;

  int FD {-1};
  std::uint64_t Device {};
  std::uint64_t Inode {};
  bool RegularFile {};
  bool ZeroDevice {};
  bool Writable {};
};

// Tracks write-fault/COW state for one private file-mapping image. It is
// deliberately separate from WasmGuestFileSource: independent MAP_PRIVATE
// images of the same file do not share private dirty pages.
class FEX_DEFAULT_VISIBILITY WasmGuestPrivateFileState final {
public:
  static std::shared_ptr<WasmGuestPrivateFileState> Create(std::uint64_t ImageLength, std::uint64_t ObservedFileSize) noexcept;

  [[nodiscard]] std::uint64_t Length() const noexcept {
    return ImageLength;
  }

  [[nodiscard]] std::uint64_t ObservedFileSize() const noexcept {
    return FileSizeAtLastSync;
  }

  void SetObservedFileSize(std::uint64_t NewSize) noexcept {
    FileSizeAtLastSync = NewSize;
  }

  // Mutations require WasmGuestMemoryGuard. A reader may query a bit while
  // holding WasmGuestMemoryReadGuard through the store that depends on it.
  // Offsets are relative to this mapping image.
  void MarkCowRange(std::uint64_t ImageOffset, std::uint64_t Length) noexcept;
  [[nodiscard]] bool IsCowPage(std::uint64_t ImagePageOffset) const noexcept;
  void ClearCowRange(std::uint64_t ImageOffset, std::uint64_t Length) noexcept;

private:
  explicit WasmGuestPrivateFileState(std::uint64_t ImageLength, std::uint64_t ObservedFileSize);

  static constexpr std::uint64_t GuestPageSize = 4096;
  std::uint64_t ImageLength {};
  std::uint64_t FileSizeAtLastSync {};
  std::vector<std::uint64_t> CowPages;
};

struct WasmGuestFileBacking {
  std::shared_ptr<WasmGuestBacking> Backing;
  std::uint64_t DataOffset;
  // Bytes in the requested guest range through page-rounded EOF. The rest
  // must fault as a guest bus error and must not be read from the host mapping.
  std::uint64_t FileAccessibleLength;
  // Guest permissions supported by this backing. For shared mappings, Write
  // reflects whether the host actually established a writable mapping; guest
  // Execute is enforced by FEX rather than host mmap protection.
  std::uint32_t MaximumProtection;
  std::shared_ptr<const WasmGuestFileSource> FileSource;
  // File offset corresponding to the first guest byte in the mapping.
  std::uint64_t FileOffset;
  // Independent COW state for this private mapping image. The image offset is
  // tracked separately in guest mapping metadata from the underlying file offset.
  std::shared_ptr<WasmGuestPrivateFileState> PrivateFileState;
};

struct WasmGuestFileSourceInfo {
  std::shared_ptr<const WasmGuestFileSource> FileSource;
  std::uint64_t FileSize;
};

class FEX_DEFAULT_VISIBILITY WasmGuestBacking final {
public:
  // Shared anonymous mappings keep their real host MAP_SHARED backing. Linux
  // NOMMU may still downgrade anonymous sharing to private because it has no
  // fork; callers must not treat this as cross-process shared-memory support.
  static std::shared_ptr<WasmGuestBacking> Allocate(std::uint64_t Length, bool Shared = false) noexcept;
  // Pins a file descriptor and validates the access mode for a file mapping.
  // The source retains the descriptor; FileSize is the fstat snapshot taken
  // while that descriptor is stable.
  static std::optional<WasmGuestFileSourceInfo> OpenFileSource(std::int32_t FD, bool Shared, bool GuestRequestsWrite) noexcept;
  // Inspects a broker-owned readable/writable regular-file descriptor without
  // duplicating or closing it. The returned metadata source has no local FD;
  // the broker owns the lifetime pin for the file object.
  static std::optional<WasmGuestFileSourceInfo> InspectBrokeredWritableFile(std::int32_t FD) noexcept;
  // Maps a stable duplicate of an aligned guest file range with MAP_PRIVATE
  // or MAP_SHARED. For a shared mapping, GuestRequestsWrite prevents retrying
  // a failed writable mapping as read-only when the guest requested writes.
  // DataOffset locates the requested guest range inside the host-page-aligned mapping.
  // The temporary descriptor can fail with EMFILE/ENFILE.
  static std::optional<WasmGuestFileBacking>
  MapFile(std::int32_t FD, std::uint64_t FileOffset, std::uint64_t GuestLength, bool Shared, bool WritableShared) noexcept;
  // Creates an independent host mapping from an already retained source.
  // This is used to reproduce file-backed guest mappings without depending on
  // the lifetime of the descriptor originally passed to mmap.
  static std::optional<WasmGuestFileBacking> MapFile(std::shared_ptr<const WasmGuestFileSource> FileSource, std::uint64_t FileOffset,
                                                     std::uint64_t GuestLength, bool Shared, bool WritableShared) noexcept;

  ~WasmGuestBacking() noexcept;

  WasmGuestBacking(const WasmGuestBacking&) = delete;
  WasmGuestBacking& operator=(const WasmGuestBacking&) = delete;

  [[nodiscard]] std::uint64_t HostBase() const noexcept;
  // Returns the host-page-rounded size of the owned mapping.
  [[nodiscard]] std::uint64_t Length() const noexcept;

private:
  WasmGuestBacking(void* Base, std::size_t Length, std::shared_ptr<const WasmGuestFileSource> FileSource = {}, bool Pooled = false) noexcept;

  void* Base;
  std::size_t MappingLength;
  std::shared_ptr<const WasmGuestFileSource> FileSource;
  bool Pooled {false};
};
} // namespace FEXCore::CPU
