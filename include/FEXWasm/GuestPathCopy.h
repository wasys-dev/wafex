// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace FEX::HLE {

inline constexpr std::size_t kGuestPathCopyChunkSize = 64;
inline constexpr std::size_t kGuestPathCopyPageSize = 4096;

// Copies a NUL-terminated guest path into HostBuffer using page-clamped
// chunked reads (up to 64 bytes per CopyFromUser call) to avoid per-byte
// VMA/memory-guard overhead on hot path syscalls such as newfstatat.
// Falls back to 1-byte reads if a chunk read faults before the page boundary.
template <typename CopyFn>
int CopyGuestPathChunked(std::uint64_t GuestAddress, char* HostBuffer, std::size_t Capacity, CopyFn&& CopyFromUser) noexcept {
  if (HostBuffer == nullptr) {
    return EFAULT;
  }

  std::size_t Offset = 0;
  while (Offset < Capacity) {
    if (Offset > std::numeric_limits<std::uint64_t>::max() - GuestAddress) {
      return EFAULT;
    }
    const std::uint64_t CurrentAddress = GuestAddress + Offset;
    if (CurrentAddress > std::numeric_limits<std::uintptr_t>::max()) {
      return EFAULT;
    }

    const std::size_t PageRemaining = kGuestPathCopyPageSize - static_cast<std::size_t>(CurrentAddress & (kGuestPathCopyPageSize - 1));
    const std::size_t ChunkSize = std::min({kGuestPathCopyChunkSize, Capacity - Offset, PageRemaining});

    char Chunk[kGuestPathCopyChunkSize];
    const int ChunkError = CopyFromUser(CurrentAddress, Chunk, ChunkSize);
    if (ChunkError == 0) {
      if (const void* Nul = std::memchr(Chunk, '\0', ChunkSize)) {
        const std::size_t CopyLen = static_cast<std::size_t>(static_cast<const char*>(Nul) - Chunk) + 1;
        std::memcpy(HostBuffer + Offset, Chunk, CopyLen);
        return 0;
      }
      std::memcpy(HostBuffer + Offset, Chunk, ChunkSize);
      Offset += ChunkSize;
      continue;
    }

    // Sub-page guard fallback: read byte-by-byte within this chunk so a NUL
    // terminator before the faulting byte still succeeds.
    for (std::size_t ByteIdx = 0; ByteIdx < ChunkSize; ++ByteIdx) {
      const std::uint64_t ByteAddress = CurrentAddress + ByteIdx;
      char Value {};
      const int ByteError = CopyFromUser(ByteAddress, &Value, sizeof(Value));
      if (ByteError != 0) {
        return ByteError;
      }
      HostBuffer[Offset + ByteIdx] = Value;
      if (Value == '\0') {
        return 0;
      }
    }
    Offset += ChunkSize;
  }

  return ENAMETOOLONG;
}

} // namespace FEX::HLE
