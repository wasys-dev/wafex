// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>
#include <ctime>
#include <vector>

#include "FEXWasm/GuestAddressSpace.h"

namespace FEXCore::Core {
struct CpuStateFrame;
}

// Implements x86-64 msync over the guest software-mapping snapshot.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestMsync64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, std::uint64_t Length, std::uint32_t Flags);

// Synchronizes managed shared mappings before syncing the file descriptor.
std::uint64_t FEXWasmGuestSyncFile(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, bool DataOnly);
std::uint64_t FEXWasmGuestSyncFileRange(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::int64_t Offset,
                                        std::int64_t Length, std::uint32_t Flags);

// Flushes dirty writable MAP_SHARED file pages before IPC send/write, and refreshes
// initialized MAP_SHARED file pages from host backing after IPC recv/read/mmap.
void FEXWasmSyncSharedMappingsForIpcSend(FEXCore::Core::CpuStateFrame* Frame) noexcept;
void FEXWasmRefreshSharedMappingsAfterIpcRecv(FEXCore::Core::CpuStateFrame* Frame) noexcept;
void FEXWasmRefreshSmallSharedMappingsIfDue(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t MinIntervalNs) noexcept;
void FEXWasmRefreshSmallSharedMappingsIfDueAt(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t MinIntervalNs,
                                             const struct timespec* MonotonicNow) noexcept;

namespace FEX::HLE {
// Flush guest-dirty bytes in mappings matching one regular-file range. The
// caller serializes VMA/file mutation; this routine never holds the guest
// memory guard while doing host I/O. Durable controls the final fsync and is
// false for buffered file-copy synchronization. IncludeWritableAuxiliary also
// flushes intersecting writable broker leases; each flush covers its complete
// 4 KiB lease and the broker performs fdatasync. It defaults to false so file
// mutation callers retain their existing chunk-only behavior.
std::uint64_t FEXWasmWriteBackSharedFileRange(
  const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Mappings, std::uint64_t Device, std::uint64_t Inode,
  std::uint64_t FileOffset, std::uint64_t Length, bool Durable, bool IncludeWritableAuxiliary = false) noexcept;
} // namespace FEX::HLE
