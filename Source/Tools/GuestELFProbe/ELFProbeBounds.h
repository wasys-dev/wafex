// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>

namespace Wafex::GuestELFProbe {

inline bool CheckedAdd(uint64_t A, uint64_t B, uint64_t& Out) noexcept {
  if (A > std::numeric_limits<uint64_t>::max() - B) {
    return false;
  }
  Out = A + B;
  return true;
}

inline bool CheckedMul(uint64_t A, uint64_t B, uint64_t& Out) noexcept {
  if (A != 0 && B > std::numeric_limits<uint64_t>::max() / A) {
    return false;
  }
  Out = A * B;
  return true;
}

inline bool HasByteRange(size_t FileSize, uint64_t Offset, uint64_t Length) noexcept {
  const uint64_t Limit = static_cast<uint64_t>(FileSize);
  return Offset <= Limit && Length <= Limit - Offset;
}

inline bool TableEntryOffset(uint64_t TableOffset, uint64_t EntrySize, uint64_t MinEntrySize,
                             uint64_t Index, size_t FileSize, size_t& OutOffset) noexcept {
  if (EntrySize < MinEntrySize) {
    return false;
  }
  uint64_t Scaled = 0;
  uint64_t Off = 0;
  if (!CheckedMul(Index, EntrySize, Scaled) || !CheckedAdd(TableOffset, Scaled, Off) ||
      !HasByteRange(FileSize, Off, MinEntrySize)) {
    return false;
  }
  OutOffset = static_cast<size_t>(Off);
  return true;
}

inline bool RangeContains(uint64_t OuterBase, uint64_t OuterSize,
                          uint64_t InnerBase, uint64_t InnerSize) noexcept {
  if (InnerBase < OuterBase) {
    return false;
  }
  const uint64_t Delta = InnerBase - OuterBase;
  return Delta <= OuterSize && InnerSize <= OuterSize - Delta;
}

inline bool ReadBoundedCString(const uint8_t* FileBytes, size_t FileSize,
                               uint64_t StrTabOffset, uint64_t StrTabSize,
                               uint64_t NameOffset, std::string& Out) {
  if (!FileBytes || !HasByteRange(FileSize, StrTabOffset, StrTabSize) || NameOffset >= StrTabSize) {
    return false;
  }
  const uint64_t StartOff = StrTabOffset + NameOffset;
  const uint64_t MaxLen = StrTabSize - NameOffset;
  const uint8_t* Start = FileBytes + static_cast<size_t>(StartOff);
  const void* Nul = std::memchr(Start, '\0', static_cast<size_t>(MaxLen));
  if (!Nul) {
    return false;
  }
  const size_t Len = static_cast<size_t>(static_cast<const uint8_t*>(Nul) - Start);
  if (Len == 0) {
    return false;
  }
  Out.assign(reinterpret_cast<const char*>(Start), Len);
  return true;
}

inline uint64_t ComputeMemoryPages(uint64_t MaxEnd) noexcept {
  constexpr uint64_t HeadroomBytes = 35ULL * 1024 * 1024;
  constexpr uint64_t PageRound = 65535ULL;
  uint64_t NeededBytes = 0;
  if (!CheckedAdd(MaxEnd, HeadroomBytes, NeededBytes)) {
    return 4096;
  }
  uint64_t RoundedBytes = 0;
  if (!CheckedAdd(NeededBytes, PageRound, RoundedBytes)) {
    return 4096;
  }
  return std::min<uint64_t>(4096, std::max<uint64_t>(1024, RoundedBytes / 65536ULL));
}

} // namespace Wafex::GuestELFProbe
