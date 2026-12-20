// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Runtime/GuestMemory.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace FEXCore::CPU {
namespace FileBackingDetail {
struct PageStore;
}
class WasmGuestFileSource;
class WasmGuestMemoryReadGuard;
class WasmGuestPrivateFileState;
class WasmGuestSharedAnonymousSource;
class WasmGuestSharedFileBacking;
class WasmGuestSharedFileChunk;
class WasmGuestAuxiliaryReadBacking;

class FEX_DEFAULT_VISIBILITY WasmGuestAddressSpace final {
  struct Snapshot;
  struct PreparedGrowthStorage;

public:
  static constexpr uint32_t Read = 1;
  static constexpr uint32_t Write = 2;
  static constexpr uint32_t Execute = 4;

  // x86 user mappings that permit writes also permit reads, even when the
  // requested VMA protection contains PROT_WRITE without PROT_READ. Keep the
  // stored protection unchanged for VMA reporting and maximum-protection
  // checks; apply this rule only when deciding whether an access is allowed.
  [[nodiscard]] static constexpr bool HasEffectiveProtection(uint32_t Protection, uint32_t RequiredProtection) noexcept {
    const uint32_t EffectiveProtection = Protection | ((Protection & Write) != 0 ? Read : 0);
    return (EffectiveProtection & RequiredProtection) == RequiredProtection;
  }

  enum class CheckKind : uint8_t {
    None,
    Unmapped,
    Protection,
    BusError,
  };

  struct CheckResult {
    CheckKind Kind;
    uint64_t Address;
    // Permissions on the mapped region at the first denied byte. Zero
    // distinguishes PROT_NONE from a present mapping that denies one access.
    uint32_t Protection {};
  };

  struct FutexMappingResult {
    CheckKind Kind;
    uint64_t Address;
    bool Shared;
    // File identity, backing ownership, and the translated backing address
    // are returned without a syscall or allocation so futex callers can
    // derive stable shared keys while still holding the memory guard.
    std::shared_ptr<const WasmGuestFileSource> FileSource {};
    std::shared_ptr<void> BackingOwner {};
    uint64_t FileOffset {};
    uint64_t BackingAddress {};
  };

  struct TranslationResult {
    CheckKind Kind;
    uint64_t Address;
    uint64_t HostAddress;
    uint64_t Length;
    // Permissions on the region when Kind is Protection.
    uint32_t Protection {};
    // Non-null only when HostAddress is an auxiliary byte offset rather than
    // a primary-memory pointer returned by an auxiliary-aware translation.
    const WasmGuestAuxiliaryReadBacking* AuxiliaryReadBacking {};
    // True when a write needs file bookkeeping, code invalidation, or
    // auxiliary backing handling. Never publish an unrestricted write entry.
    bool RequiresWriteTracking {};
  };

  struct Mapping {
    uint64_t Base;
    uint64_t Length;
    uint32_t Protection;
    // Omitted backing addresses use identity guest-to-backing mapping. If an
    // auxiliary read backing is set, this must be present; zero is a valid
    // auxiliary byte offset.
    std::optional<uint64_t> BackingBase {};
    // Keeps a non-identity backing allocation alive through snapshots/readers.
    std::shared_ptr<void> BackingOwner {};
    // Accesses fault with SIGBUS even when the mapping has sufficient protection.
    bool BusError {false};
    // Maximum permissions the mapping's backing allows, independent of its current protection.
    uint32_t MaximumProtection {Read | Write | Execute};
    // True for a MAP_SHARED guest VMA. Futex callers use the file identity or
    // retained backing address to resolve supported shared aliases.
    bool Shared {false};
    // Stable file source and file offset corresponding to Base. These are
    // absent/defaulted for anonymous and identity mappings.
    std::shared_ptr<const WasmGuestFileSource> FileSource {};
    uint64_t FileOffset {};
    // COW state is indexed by this image offset, independently of FileOffset.
    std::shared_ptr<WasmGuestPrivateFileState> PrivateFileState {};
    uint64_t PrivateFileImageOffset {};
    // Typed owner for FEX-managed shared file pages. Generic BackingOwner may
    // refer to unrelated host allocations and must not be cast to this type.
    std::shared_ptr<WasmGuestSharedFileChunk> SharedFileChunk {};
    // Preserved across permission/unmap splits for stack-growth fault lookup.
    bool GrowDown {false};
    // Stable backing identity and byte offset for MAP_SHARED | MAP_ANONYMOUS.
    std::shared_ptr<const WasmGuestSharedAnonymousSource> SharedAnonymousSource {};
    uint64_t SharedAnonymousOffset {};
    bool WipeOnFork {false};
    bool DontFork {false};
    // Typed auxiliary page owner. BackingBase is an auxiliary byte offset
    // whenever this is set and must be explicitly provided.
    std::shared_ptr<const WasmGuestAuxiliaryReadBacking> AuxiliaryReadBacking {};
    bool LazyUnbacked {false};
  };

  struct ForkWipeRange {
    uint64_t GuestBase;
    uint64_t BackingBase;
    uint64_t Length;
  };

  struct ForkExcludedRange {
    uint64_t Base;
    uint64_t Length;
  };

  class PreparedMappings final {
  public:
    PreparedMappings() noexcept = default;
    PreparedMappings(PreparedMappings&&) noexcept = default;
    PreparedMappings& operator=(PreparedMappings&&) noexcept = default;
    PreparedMappings(const PreparedMappings&) = delete;
    PreparedMappings& operator=(const PreparedMappings&) = delete;
    ~PreparedMappings() = default;

    [[nodiscard]] explicit operator bool() const noexcept {
      return static_cast<bool>(State);
    }

  private:
    friend class WasmGuestAddressSpace;
    const WasmGuestAddressSpace* Owner {};
    uint64_t OwnerIdentity {};
    std::shared_ptr<Snapshot> State;
    std::shared_ptr<PreparedGrowthStorage> GrowthStorage;
    uint64_t InvalidateBase {0};
    uint64_t InvalidateEnd {uint64_t {1} << 32};
  };

  static constexpr size_t Flat32PageCount = size_t {1} << 20;

  WasmGuestAddressSpace();
  ~WasmGuestAddressSpace();

  WasmGuestAddressSpace(const WasmGuestAddressSpace&) = delete;
  WasmGuestAddressSpace& operator=(const WasmGuestAddressSpace&) = delete;
  WasmGuestAddressSpace(WasmGuestAddressSpace&&) = delete;
  WasmGuestAddressSpace& operator=(WasmGuestAddressSpace&&) = delete;

  [[nodiscard]] uint64_t GetIdentity() const noexcept {
    return Identity;
  }

  [[nodiscard]] WasmGuestSharedFileBacking& GetSharedFileBacking() noexcept;

  int Map(uint64_t Base, uint64_t Length, uint32_t Protection, bool Replace = true) noexcept;
  int MapBacking(uint64_t GuestBase, uint64_t HostBase, uint64_t Length, uint32_t Protection, bool Replace = true,
                 std::shared_ptr<void> BackingOwner = {}, uint32_t MaximumProtection = Read | Write | Execute, bool Shared = false,
                 std::shared_ptr<const WasmGuestSharedAnonymousSource> SharedAnonymousSource = {},
                 uint64_t SharedAnonymousOffset = 0) noexcept;
  int Unmap(uint64_t Base, uint64_t Length) noexcept;
  int Protect(uint64_t Base, uint64_t Length, uint32_t Protection) noexcept;
  int SetWipeOnFork(uint64_t Base, uint64_t Length, bool Wipe) noexcept;
  int SetDontFork(uint64_t Base, uint64_t Length, bool Exclude) noexcept;
  // Caller holds the VMA serialization lock until the private fork snapshot.
  int CaptureForkWipeRanges(std::vector<ForkWipeRange>& Output) const noexcept;
  int PrepareForkExclusions(std::vector<ForkExcludedRange>& Output, PreparedMappings& Prepared) const noexcept;
  int ClonePrivateCopyForBorrowedFork(std::unique_ptr<WasmGuestAddressSpace>& Out) const noexcept;
  // Callers serialize VMA lifecycle changes across prepare, host operation,
  // and publish; the prepared full snapshot does not merge intervening changes.
  int PrepareMappings(std::span<const Mapping> Mappings, PreparedMappings& Prepared) const noexcept;
  // Builds one unpublished snapshot: the base is a sorted non-overlapping
  // mapping list, then overlays replace ranges in order.
  int PrepareOverlayMappings(std::span<const Mapping> BaseMappings, std::span<const Mapping> Overlays, PreparedMappings& Prepared) const noexcept;
  // Captures the current immutable snapshot, then overlays it outside the
  // memory guard. Callers serialize this with other VMA lifecycle operations.
  int PrepareCurrentOverlays(std::span<const Mapping> Overlays, bool EnablePermissions, PreparedMappings& Prepared) const noexcept;
  // Prepares a maximum file-growth overlay plus enough map node handles for
  // FinalizePreparedFileGrowth to restore any short-written suffix without
  // allocating after the host file has changed. Callers serialize this with
  // VMA operations and retain their overlay list through the guarded commit.
  int PrepareCurrentFileGrowthOverlays(std::span<const Mapping> Overlays, uint64_t Device, uint64_t Inode,
                                       uint64_t OldRoundedEOF, uint64_t MaximumRoundedEOF,
                                       PreparedMappings& Prepared) const noexcept;
  // Narrows an unpublished file-growth snapshot to the actual page-rounded
  // EOF. Caller holds the guest-memory guard and the VMA serialization lock.
  // All splitting nodes were allocated during preparation; replaced backing
  // owners remain retained by GrowthStorage until Prepared is destroyed.
  void FinalizePreparedFileGrowth(PreparedMappings& Prepared, uint64_t ActualRoundedEOF,
                                  const WasmGuestMemoryGuard& Guard) const noexcept;
  // Returns sorted, non-overlapping regions with explicit backing bases and
  // ownership. Output is replaced only after the full snapshot is captured.
  int CaptureMappings(std::vector<Mapping>& Output, bool* PermissionsEnabled = nullptr) const noexcept;
  // Returns sorted, non-overlapping shared file mappings only (avoiding
  // allocation/copy of private and anonymous regions on IPC sync hot paths).
  int CaptureSharedFileMappings(std::vector<Mapping>& Output, bool* PermissionsEnabled = nullptr) const noexcept;
  void PlanProtectRange(uint64_t Base, uint64_t RequestedEnd, uint32_t NormalizedProtection, uint64_t& OutProtectLength,
                        int& OutRangeResult, bool& OutPermissionsEnabled) const noexcept;
  // Pins just the published shared-file list. A null result means no mappings.
  // The caller can drop the memory guard before issuing blocking file I/O.
  [[nodiscard]] std::shared_ptr<const std::vector<Mapping>> AcquireSharedFileMappings() const noexcept;
  // Prepares a protection-only snapshot from the currently published full map.
  // Returns -EOPNOTSUPP until a full mapping snapshot has enabled permissions.
  int PrepareProtect(uint64_t Base, uint64_t Length, uint32_t Protection, PreparedMappings& Prepared) const noexcept;
  // Prepares protection during runtime bootstrap, before guest permissions are
  // enabled. The prepared snapshot keeps permissions disabled.
  int PrepareBootstrapProtect(uint64_t Base, uint64_t Length, uint32_t Protection,
                              PreparedMappings& Prepared) const noexcept;
  // Callers serialize a VMA transaction across prepare, host operation, and
  // PublishMappings; prepared snapshots do not merge intervening updates.
  int PrepareMapBacking(uint64_t GuestBase, uint64_t HostBase, uint64_t Length, uint32_t Protection, bool Replace,
                        PreparedMappings& Prepared, std::shared_ptr<void> BackingOwner = {},
                        uint32_t MaximumProtection = Read | Write | Execute, bool Shared = false, bool GrowDown = false,
                        std::shared_ptr<const WasmGuestSharedAnonymousSource> SharedAnonymousSource = {},
                        uint64_t SharedAnonymousOffset = 0, bool WipeOnFork = false, bool DontFork = false,
                        bool LazyUnbacked = false) const noexcept;
  int PrepareUnmap(uint64_t Base, uint64_t Length, PreparedMappings& Prepared) const noexcept;
  int PublishMappings(PreparedMappings&& Prepared) noexcept;
  // Same publication under a caller-held memory guard. RetiredSnapshot must
  // be empty; retaining the previous snapshot lets the caller release it only
  // after the guard leaves scope.
  int PublishMappingsLocked(PreparedMappings&& Prepared, std::shared_ptr<const void>& RetiredSnapshot, const WasmGuestMemoryGuard& Guard) noexcept;
  int ReplaceMappings(std::span<const Mapping> Mappings) noexcept;
  int ResetForExec(bool PreserveTrackedCodePages = false) noexcept;

  // Enabled by a successful full mapping publication, including an empty map.
  bool PermissionsEnabledLocked(const WasmGuestMemoryGuard& Guard) const noexcept;
  bool PermissionsEnabledLocked(const WasmGuestMemoryReadGuard& Guard) const noexcept;
  bool HasSharedFileMappingsLocked(const WasmGuestMemoryGuard& Guard) const noexcept;
  bool HasSharedFileMappingsLocked(const WasmGuestMemoryReadGuard& Guard) const noexcept;
  [[nodiscard]] bool PermissionsEnabledFast() const noexcept {
    return PermissionsEnabledMirror.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool HasSharedFileMappingsFast() const noexcept {
    return HasSharedFileMappingsMirror.load(std::memory_order_acquire);
  }
  [[nodiscard]] const std::atomic<bool>* GetHasSharedFileMappingsPtr() const noexcept {
    return &HasSharedFileMappingsMirror;
  }
  [[nodiscard]] bool HasDirtySharedFileChunksFast() const noexcept {
    return DirtySharedFileChunkCount.load(std::memory_order_acquire) != 0;
  }
  [[nodiscard]] bool HasWritableAuxiliaryBackingsFast() const noexcept {
    return HasWritableAuxiliaryBackingsMirror.load(std::memory_order_acquire);
  }
  void DecrementDirtySharedFileChunkCountLocked(const WasmGuestMemoryGuard& Guard) noexcept;
  void ResetDirtySharedFileChunkCountLocked(const WasmGuestMemoryGuard& Guard) noexcept;
  bool HasSharedFileMappingForInodeLocked(uint64_t Device, uint64_t Inode, const WasmGuestMemoryGuard& Guard) const noexcept;
  bool HasSharedFileMappingForInodeLocked(uint64_t Device, uint64_t Inode, const WasmGuestMemoryReadGuard& Guard) const noexcept;
  bool HasRegularFileMappingForInodeLocked(uint64_t Device, uint64_t Inode, const WasmGuestMemoryGuard& Guard) const noexcept;

  // Caller must hold Guard for the full duration. This method does not copy
  // the shared snapshot, allocate, yield, or make system calls.
  CheckResult CheckLocked(uint64_t Address, uint64_t Length, uint32_t RequiredProtection, const WasmGuestMemoryGuard& Guard) const noexcept;
  CheckResult CheckLocked(uint64_t Address, uint64_t Length, uint32_t RequiredProtection, const WasmGuestMemoryReadGuard& Guard) const noexcept;

  // Validates one naturally aligned 32-bit futex word for read access and
  // returns its sharing mode plus stable file/backing metadata. The source
  // offset corresponds to Address. Caller holds Guard.
  FutexMappingResult CheckFutexMappingLocked(uint64_t Address, const WasmGuestMemoryGuard& Guard) const noexcept;
  FutexMappingResult CheckFutexMappingLocked(uint64_t Address, const WasmGuestMemoryReadGuard& Guard) const noexcept;

  // Returns true if any other guest virtual address currently maps any byte
  // of the translated host range. Caller holds Guard. This is used by the
  // host-kernel PI futex bridge, whose host-private futex key must not merge
  // two distinct guest-private addresses that alias the same backing bytes.
  bool HasOtherFutexAliasLocked(uint64_t GuestAddress, uint64_t HostAddress, uint64_t Length,
                                const WasmGuestMemoryGuard& Guard) const noexcept;

  // Returns only the contiguous backing span within the current region.
  // A successful full-length span proves guest permissions for a non-wrapping
  // range under this guard. Otherwise check the entire range with CheckLocked
  // before accessing any span. Backing bounds and write tracking still apply.
  TranslationResult TranslateLocked(uint64_t GuestAddress, uint64_t RequestedLength, uint32_t RequiredProtection,
                                    const WasmGuestMemoryGuard& Guard) const noexcept;
  TranslationResult TranslateLocked(uint64_t GuestAddress, uint64_t RequestedLength, uint32_t RequiredProtection,
                                    const WasmGuestMemoryReadGuard& Guard) const noexcept;
  // Returns a contiguous readable backing span. Primary mappings return a
  // primary-memory pointer; auxiliary mappings return a byte offset paired
  // with the typed backing owner. Caller holds Guard.
  TranslationResult TranslateReadLocked(uint64_t GuestAddress, uint64_t RequestedLength,
                                        const WasmGuestMemoryGuard& Guard) const noexcept;
  TranslationResult TranslateReadLocked(uint64_t GuestAddress, uint64_t RequestedLength,
                                        const WasmGuestMemoryReadGuard& Guard) const noexcept;
  // Returns a contiguous writable backing span. Auxiliary translations are
  // permitted only for writable shared backings; HostAddress is then an
  // auxiliary byte offset paired with the typed backing owner.
  TranslationResult TranslateWriteLocked(uint64_t GuestAddress, uint64_t RequestedLength,
                                         const WasmGuestMemoryGuard& Guard) const noexcept;
  TranslationResult TranslateWriteLocked(uint64_t GuestAddress, uint64_t RequestedLength,
                                         const WasmGuestMemoryReadGuard& Guard) const noexcept;

  // Marks pages that have passed a real write access under Guard. This is
  // write-fault state, not a content comparison; callers must not use it for
  // permission-only preflight checks.
  void MarkPrivateFileCowLocked(uint64_t Address, uint64_t Length, const WasmGuestMemoryGuard& Guard) noexcept;

  // Marks bytes written through a MAP_SHARED regular-file mapping. Call only
  // after the guest bytes have actually been stored, while Guard is held.
  void MarkSharedFileWriteLocked(uint64_t Address, uint64_t Length, const WasmGuestMemoryGuard& Guard) noexcept;

  // Commit a preflighted ordinary store while the mapping is still read-locked.
  // On failure no bytes or dirty state have changed. Atomic operations and
  // code invalidation continue to use the exclusive path.
  bool TryStoreFileLocked(uint64_t Address, uint64_t HostAddress, std::span<const uint8_t> Bytes,
                          const WasmGuestMemoryReadGuard& Guard, uint32_t BulkLength = 0) noexcept;
  bool TryStoreFilePageLocked(uint64_t Address, uint64_t HostAddress, const FileBackingDetail::PageStore& Store,
                              const WasmGuestMemoryReadGuard& Guard) noexcept;

  struct FastPathPageInfo {
    uint64_t HostPage {};
    uint32_t Perms {};
  };
  std::optional<FastPathPageInfo> TryGetFastPathPageLocked(uint64_t GuestPage, const WasmGuestMemoryGuard& Guard) const noexcept;
  std::optional<FastPathPageInfo> TryGetFastPathPageLocked(uint64_t GuestPage, const WasmGuestMemoryReadGuard& Guard) const noexcept;

  std::atomic<uint64_t>* GetOrCreateFlatReadPages() const noexcept;
  std::atomic<uint64_t>* GetOrCreateFlatWritePages() const noexcept;
  std::atomic<uint8_t>* GetOrCreateFlatDirtyFlags() const noexcept;
  [[nodiscard]] std::atomic<uint64_t>* GetFlatReadPagesFast() const noexcept {
    return FlatReadPages.load(std::memory_order_acquire);
  }
  [[nodiscard]] std::atomic<uint64_t>* GetFlatWritePagesFast() const noexcept {
    return FlatWritePages.load(std::memory_order_acquire);
  }
  [[nodiscard]] std::atomic<uint8_t>* GetFlatDirtyFlagsFast() const noexcept {
    return FlatDirtyFlags.load(std::memory_order_acquire);
  }
  void InvalidateFlat32RangeLocked(uint64_t Base, uint64_t End) noexcept;

  struct SmcInvalidationRange {
    uint64_t Base {};
    uint64_t Length {};
  };

  [[nodiscard]] uint64_t GetSnapshotSeq() const noexcept {
    return SnapshotSeq.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint64_t GetCodeWriteGeneration() const noexcept {
    return CodeWriteGeneration.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint32_t GetTrackedCodePageCountFast() const noexcept {
    return TrackedCodePageCount.load(std::memory_order_acquire);
  }
  // Marks writable code pages (and any writable shared mirrors) for software
  // MTRACK after verifying CodeWriteGeneration matches ExpectedGeneration.
  // Performs any storage allocation outside WasmGuestMemoryGuard.
  bool MarkCodePagesAndCheckGeneration(std::span<const uint64_t> CodePages, uint64_t ExpectedGeneration) noexcept;
  // Removes any tracked code pages overlapped by [GuestAddress, GuestAddress + Length),
  // bumps CodeWriteGeneration if any were removed, and writes the guest code ranges
  // (including executable shared mirrors) that the caller must invalidate AFTER
  // releasing WasmGuestMemoryGuard.
  size_t ConsumeTrackedCodePagesLocked(uint64_t GuestAddress, uint64_t Length,
                                       std::span<SmcInvalidationRange> OutRanges,
                                       bool& OutOverflowed,
                                       const WasmGuestMemoryGuard& Guard) noexcept;
  [[nodiscard]] bool IsTrackedCodePageLocked(uint64_t GuestPage) const noexcept;
  [[nodiscard]] bool HasTrackedCodePageInRangeLocked(uint64_t GuestAddress, uint64_t Length) const noexcept;

  [[nodiscard]] uint64_t GetLastMappingCacheHits() const noexcept;

private:
  struct Region {
    uint64_t End;
    uint64_t HostBase;
    uint8_t Protection;
    std::shared_ptr<void> BackingOwner {};
    bool BusError {false};
    uint32_t MaximumProtection {Read | Write | Execute};
    bool Shared {false};
    std::shared_ptr<const WasmGuestFileSource> FileSource {};
    uint64_t FileOffset {};
    std::shared_ptr<WasmGuestPrivateFileState> PrivateFileState {};
    uint64_t PrivateFileImageOffset {};
    std::shared_ptr<WasmGuestSharedFileChunk> SharedFileChunk {};
    bool GrowDown {false};
    std::shared_ptr<const WasmGuestSharedAnonymousSource> SharedAnonymousSource {};
    uint64_t SharedAnonymousOffset {};
    bool WipeOnFork {false};
    bool DontFork {false};
    // Typed read-only auxiliary page owner. HostBase is an auxiliary byte offset.
    std::shared_ptr<const WasmGuestAuxiliaryReadBacking> AuxiliaryReadBacking {};
    bool LazyUnbacked {false};
  };

  struct Snapshot {
    Snapshot() = default;
    // Writers rebuild the derived list before publication. Reserve its old
    // size without copying mapping owners or mutating a list held by readers.
    Snapshot(const Snapshot& Other)
      : Regions {Other.Regions}, PermissionsEnabled {Other.PermissionsEnabled} {
      if (Other.HasSharedFileMappings) {
        MutableSharedFiles().reserve(Other.SharedFileMappings->size());
      }
    }
    Snapshot& operator=(const Snapshot&) = delete;

    std::vector<Mapping>& MutableSharedFiles() {
      if (!SharedFileMappings) {
        SharedFileMappings = std::make_shared<std::vector<Mapping>>();
      }
      return *SharedFileMappings;
    }

    std::map<uint64_t, Region> Regions;
    std::shared_ptr<std::vector<Mapping>> SharedFileMappings;
    bool PermissionsEnabled {};
    bool HasSharedFileMappings {};
    bool HasWritableAuxiliaryBackings {};
  };

  static void MergeAdjacent(Snapshot& State) noexcept;
  static void RebuildSharedFileMappings(Snapshot& State);
  int CaptureMappingsImpl(std::vector<Mapping>& Output, bool* PermissionsEnabled, bool SharedFilesOnly) const noexcept;
  static int MapSnapshot(Snapshot& State, uint64_t Base, uint64_t End, uint64_t HostBase, uint32_t Protection, uint32_t MaximumProtection,
                         bool Replace, const std::shared_ptr<void>& BackingOwner, bool BusError = false, bool Shared = false,
                         const std::shared_ptr<const WasmGuestFileSource>& FileSource = {}, uint64_t FileOffset = 0,
                         const std::shared_ptr<WasmGuestPrivateFileState>& PrivateFileState = {}, uint64_t PrivateFileImageOffset = 0,
                         const std::shared_ptr<WasmGuestSharedFileChunk>& SharedFileChunk = {}, bool GrowDown = false,
                         const std::shared_ptr<const WasmGuestSharedAnonymousSource>& SharedAnonymousSource = {},
                         uint64_t SharedAnonymousOffset = 0, bool WipeOnFork = false, bool DontFork = false,
                         const std::shared_ptr<const WasmGuestAuxiliaryReadBacking>& AuxiliaryReadBacking = {},
                         bool HasExplicitBackingBase = false, bool LazyUnbacked = false);
  int SetForkPolicy(uint64_t Base, uint64_t Length, bool Enabled, bool Region::*Policy) noexcept;
  static int UnmapSnapshot(Snapshot& State, uint64_t Base, uint64_t End);
  static int ProtectSnapshot(Snapshot& State, uint64_t Base, uint64_t End, uint32_t Protection);
  static bool IsFullyMapped(const Snapshot& State, uint64_t Base, uint64_t End) noexcept;
  TranslationResult TranslateLockedInternal(uint64_t GuestAddress, uint64_t RequestedLength,
                                            uint32_t RequiredProtection, bool AllowAuxiliaryBacking) const noexcept;
  CheckResult CheckLockedInternal(uint64_t Address, uint64_t Length, uint32_t RequiredProtection) const noexcept;
  FutexMappingResult CheckFutexMappingLockedInternal(uint64_t Address) const noexcept;
  std::optional<FastPathPageInfo> TryGetFastPathPageLockedInternal(uint64_t GuestPage) const noexcept;

  template<typename Mutator>
  int Mutate(Mutator&& Mutation, uint64_t InvalidateBase = 0, uint64_t InvalidateEnd = uint64_t {1} << 32) noexcept;

  int PrepareCurrentOverlaysInternal(std::span<const Mapping> Overlays, bool EnablePermissions,
                                     PreparedMappings& Prepared, bool FileGrowth, uint64_t Device, uint64_t Inode,
                                     uint64_t OldRoundedEOF, uint64_t MaximumRoundedEOF) const noexcept;

  // Published snapshots are immutable. State is read or replaced only while
  // holding WasmGuestMemoryGuard (or read-locked under WasmGuestMemoryReadGuard).
  uint64_t Identity {};
  std::atomic<uint64_t> SnapshotSeq {1};
  std::shared_ptr<WasmGuestSharedFileBacking> SharedFileBacking;
  std::shared_ptr<const Snapshot> State;
  std::atomic<bool> PermissionsEnabledMirror {false};
  std::atomic<bool> HasSharedFileMappingsMirror {false};
  std::atomic<bool> HasWritableAuxiliaryBackingsMirror {false};
  std::atomic<uint64_t> DirtySharedFileChunkCount {0};
  mutable std::atomic<std::atomic<uint64_t>*> FlatReadPages {nullptr};
  mutable std::atomic<std::atomic<uint64_t>*> FlatWritePages {nullptr};
  mutable std::atomic<std::atomic<uint8_t>*> FlatDirtyFlags {nullptr};

  static constexpr size_t Flat32BitmapWords = Flat32PageCount / 64;
  std::atomic<uint64_t> CodeWriteGeneration {1};
  std::atomic<uint32_t> TrackedCodePageCount {0};
  std::atomic<uint32_t> TrackedHighCodePageCount {0};
  mutable std::atomic<uint64_t*> TrackedCodeBitmap32 {nullptr};
  std::vector<uint64_t> TrackedHighCodePages {};
};
} // namespace FEXCore::CPU
