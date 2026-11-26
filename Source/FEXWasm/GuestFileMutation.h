// SPDX-License-Identifier: MIT
#pragma once

#include "FEXWasm/SharedFileCodeInvalidation.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <sys/stat.h>
#include <sys/types.h>
#include <vector>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEXCore::CPU {
class WasmGuestPrivateFileState;
class WasmGuestSharedFileChunk;
}

namespace FEX::HLE {
class SyscallHandler;

struct GuestFilePrivateMutationRange {
  std::uint64_t FileOffset;
  std::uint64_t GuestBase;
  std::uint64_t HostBase;
  std::uint64_t ImageOffset;
  std::uint64_t Length;
  std::shared_ptr<FEXCore::CPU::WasmGuestPrivateFileState> PrivateFileState;
  std::shared_ptr<void> BackingOwner;
};

struct GuestFileByteMutationPlan {
  std::vector<GuestFilePrivateMutationRange> PrivateRanges;
  std::vector<SharedFileCodeInvalidationRange> CodeInvalidations;
};

enum class GuestFileByteMutationKind : std::uint8_t {
  Zero,
  Copy,
};

struct GuestFileByteMutation {
  GuestFileByteMutationKind Kind;
  std::uint64_t FileOffset;
  std::uint64_t Length;
  std::span<const std::byte> Source;
};

enum class GuestFileSizePolicy : std::uint8_t {
  SetExact,
  GrowAtLeast,
  PreserveCurrent,
};

// Internal synchronous mutation hook for operations that may change a regular
// file's size. StableFD remains owned by the caller for the duration of the
// call; Opaque is likewise valid only until Operation returns.
using GuestFileMutationOperation = std::uint64_t (*)(int StableFD, void* Opaque) noexcept;
using GuestFileMutationRangeResolver = int (*)(int StableFD, std::uint64_t CurrentFileSize, void* Opaque,
                                                std::uint64_t& ZeroBegin, std::uint64_t& ZeroEnd) noexcept;
using GuestFilePositionedWriteOperation = ssize_t (*)(int StableFD, void* Opaque) noexcept;

struct GuestFilePositionedWrite {
  std::uint64_t FileOffset;
  std::uint64_t Length;
  std::span<const std::byte> Source;
  bool OffsetIsKnown {true};
  bool HasRWFAppend {};
  bool HasRWFNoAppend {};
};

// Set ClampPrivateRangesToEOF for positioned writes; zero mutations may need
// to cover a filesystem-defined EOF-page tail beyond the current file size.
int FEXWasmPrepareFileByteMutationPlan(std::span<const FEXCore::CPU::WasmGuestAddressSpace::Mapping> CurrentMappings,
                                       const struct stat& FileStatus, std::uint64_t FileOffset, std::uint64_t Length,
                                       bool ClampPrivateRangesToEOF, GuestFileByteMutationPlan& Plan) noexcept;

// Call with WasmGuestMemoryGuard held. ActualLength is the successful host
// result prefix and is clamped to the request and copy source span.
void FEXWasmApplyFileByteMutation(FEXCore::CPU::WasmGuestAddressSpace* AddressSpace,
                                  std::span<const std::shared_ptr<FEXCore::CPU::WasmGuestSharedFileChunk>> SharedChunks,
                                  const GuestFileByteMutationPlan& Plan, const GuestFileByteMutation& Mutation,
                                  std::uint64_t ActualLength) noexcept;

std::uint64_t FEXWasmMutateStableFile(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, int StableFD,
                                      std::uint64_t RequestedSize, GuestFileSizePolicy SizePolicy, std::uint64_t ZeroBegin,
                                      std::uint64_t ZeroEnd, GuestFileMutationOperation Operation, void* Opaque,
                                      GuestFileMutationRangeResolver ResolveCacheRange = nullptr);

// Refreshes mapped bytes after ext4 FALLOC_FL_COLLAPSE_RANGE/INSERT_RANGE.
// Managed INSERT_RANGE uses the active broker write transaction; managed
// COLLAPSE_RANGE is rejected because the broker cannot retire/rekey leases.
std::uint64_t FEXWasmShiftFileRangeStable(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, int StableFD,
                                          std::uint64_t Offset, std::uint64_t Length, bool Collapse,
                                          bool BorrowedManagedFD, GuestFileMutationOperation Operation, void* Opaque);

// Performs one positioned host write while serializing file-backed mapping
// growth and alias updates. Source is supplied by the caller and remains valid
// through the call. Append and unknown-offset operations preserve host
// semantics and do not update mapped file caches whose actual write offset
// cannot be determined.
std::uint64_t FEXWasmPositionedWriteStableFile(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, int StableFD,
                                               const GuestFilePositionedWrite& Write,
                                               GuestFilePositionedWriteOperation Operation, void* Opaque);

// Performs one write with an unknown file offset while synchronizing existing
// managed mappings of the same regular file. The operation's actual host
// semantics (including O_APPEND) are preserved; ranges that require restoring
// an unmapped EOF-backed region are left to the original operation path.
std::uint64_t FEXWasmUnpositionedWriteStableFile(
    FEXCore::Core::CpuStateFrame *Frame, SyscallHandler *Handler, int StableFD,
    std::uint64_t Length, GuestFilePositionedWriteOperation Operation,
    void *Opaque);

// sendfile to a regular file refreshes initialized destination aliases under
// the same EOF/backing constraints as an unpositioned write. Pipe and socket
// transfers retain source writeback and run outside the VMA lock.
long FEXWasmSendfileStable(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t OutFD,
                           std::int32_t InFD, std::int64_t* InputOffset, std::uint64_t Count) noexcept;

// Performs one copy_file_range while flushing dirty shared source bytes and
// synchronizing destination mappings. A null OutputOffset preserves the host
// open-file-description position and refreshes eligible initialized mappings
// with the same EOF/backing constraints as an unpositioned write.
long FEXWasmCopyFileRangeStable(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t InFD,
                                std::int64_t* InputOffset, std::int32_t OutFD, std::int64_t* OutputOffset,
                                std::uint64_t Length, std::uint32_t Flags) noexcept;

// Recognizes a readable pipe and writable regular file. Owns the one host
// splice with no VMA or guest-memory lock held and refreshes initialized
// mappings. A disengaged result leaves the syscall to the caller.
std::optional<long> FEXWasmSplicePipeToFileStable(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, int InFD,
                                                int OutFD, std::int64_t* OutputOffset, std::uint64_t Length,
                                                std::uint32_t Flags) noexcept;

uint64_t FEXWasmTruncate(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestPath, int64_t Length);
uint64_t FEXWasmFtruncate(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, int32_t FD, int64_t Length);
uint64_t FEXWasmChown(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestPath, uid_t Owner, gid_t Group);
uint64_t FEXWasmLchown(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestPath, uid_t Owner, gid_t Group);
} // namespace FEX::HLE
