// SPDX-License-Identifier: MIT
#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace FEX::HLE {

[[nodiscard]] constexpr int NormalizeHostErrnoOr(int RawErrno, int Fallback) noexcept {
  return RawErrno != 0 ? RawErrno : Fallback;
}

[[nodiscard]] constexpr int NormalizeHostErrno(int RawErrno) noexcept {
  return NormalizeHostErrnoOr(RawErrno, EIO);
}

[[nodiscard]] constexpr bool IsValidGuestRange(std::uint64_t Address, std::size_t Size,
                                               std::uint64_t MaxAddress = std::numeric_limits<std::uintptr_t>::max()) noexcept {
  return (Size == 0 || Address != 0) && Address <= MaxAddress && Size <= MaxAddress - Address;
}

[[nodiscard]] constexpr bool IsValidPollCount64(std::uint64_t Nfds) noexcept {
  return Nfds <= std::numeric_limits<std::uint32_t>::max();
}

[[nodiscard]] constexpr bool SanitizeReadlinkSize64(std::uint64_t BufSize, std::uint32_t& OutSize) noexcept {
  if (static_cast<std::int64_t>(BufSize) <= 0) {
    return false;
  }
  constexpr std::uint64_t MaxInt32 = static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max());
  OutSize = BufSize > MaxInt32 ? static_cast<std::uint32_t>(MaxInt32) : static_cast<std::uint32_t>(BufSize);
  return true;
}

[[nodiscard]] constexpr std::size_t SanitizeEpollMaxEvents(int MaxEvents, std::size_t EventSize) noexcept {
  if (MaxEvents <= 0 || EventSize == 0) {
    return 0;
  }
  const int MaxHostEvents = std::numeric_limits<int>::max() / static_cast<int>(EventSize);
  return MaxEvents <= MaxHostEvents ? static_cast<std::size_t>(MaxEvents) : 0;
}

template<typename T>
[[nodiscard]] constexpr std::size_t SanitizeIOCount(T Count) noexcept {
  if constexpr (std::is_signed_v<T>) {
    if (Count <= 0) {
      return 0;
    }
  }
  constexpr std::uint64_t MaxIOV = 1024;
  return static_cast<std::uint64_t>(Count) <= MaxIOV ? static_cast<std::size_t>(Count) : 0;
}

[[nodiscard]] constexpr std::size_t SelectFDSetBytes(int Nfds) noexcept {
  if (Nfds <= 0) {
    return 0;
  }
  return ((static_cast<std::uint64_t>(Nfds) + 63ULL) & ~63ULL) / 8ULL;
}

[[nodiscard]] constexpr bool IsValidDirent64RecLen(std::uint16_t RecLen, std::size_t Remaining, std::size_t MinRecLen) noexcept {
  return RecLen >= MinRecLen && static_cast<std::size_t>(RecLen) <= Remaining;
}

[[nodiscard]] constexpr bool IsValidGetdentsReadResult(long NRead, std::size_t BufferSize) noexcept {
  return NRead > 0 && static_cast<std::size_t>(NRead) <= BufferSize;
}

[[nodiscard]] constexpr bool IsValidHostControlCapacity(std::size_t GuestControlLen, std::size_t& OutCap) noexcept {
  if (GuestControlLen > std::numeric_limits<std::size_t>::max() / 2) {
    return false;
  }
  OutCap = GuestControlLen * 2;
  return true;
}

[[nodiscard]] constexpr bool IsValidHostResultCount(long Result, std::uint64_t MaxCount) noexcept {
  return Result >= 0 && static_cast<std::uint64_t>(Result) <= MaxCount;
}

[[nodiscard]] constexpr bool CanMultiplyBatchSize(std::uint64_t Count, std::size_t ElemSize) noexcept {
  return ElemSize != 0 && Count <= std::numeric_limits<std::size_t>::max() / ElemSize;
}

[[nodiscard]] constexpr std::uint32_t FiemapAllocatedExtents(std::uint32_t ExtentCount, std::uint32_t MaxExtents) noexcept {
  return ExtentCount > MaxExtents ? 0U : ExtentCount;
}

[[nodiscard]] constexpr bool IsValidFiemapMappedCount(std::uint32_t ExtentCount, std::uint32_t MappedExtents,
                                                      std::uint32_t MaxExtents) noexcept {
  if (ExtentCount == 0) {
    return true;
  }
  return MappedExtents <= FiemapAllocatedExtents(ExtentCount, MaxExtents);
}

[[nodiscard]] constexpr bool IsValidProcessMadviseVLen(std::uint64_t GuestVLen, std::uint64_t MaxIOVec) noexcept {
  return GuestVLen <= MaxIOVec;
}

[[nodiscard]] constexpr std::uint32_t ComputeSysinfoShift(std::uint64_t TotalRam, std::uint64_t TotalSwap,
                                                          std::uint32_t& MemUnit, std::uint32_t PageSize) noexcept {
  std::uint32_t ShiftAmount {};
  if ((TotalRam >> 32) != 0 || (TotalSwap >> 32) != 0) {
    if (MemUnit == 0) {
      MemUnit = 1;
    }
    while (MemUnit < PageSize) {
      MemUnit <<= 1;
      ++ShiftAmount;
    }
  }
  return ShiftAmount;
}

[[nodiscard]] constexpr bool IsValidLdtEntryIndex(std::uint32_t Entry, std::uint32_t MaxEntries) noexcept {
  return Entry < MaxEntries;
}

[[nodiscard]] constexpr bool ShouldWriteNanosleepRemain(std::int64_t Result, int SavedErrno) noexcept {
  return Result == -1 && SavedErrno == EINTR;
}

[[nodiscard]] constexpr bool IsValidSeccompCodeSize(std::size_t CodeSize) noexcept {
  return CodeSize != 0;
}

[[nodiscard]] constexpr std::uint64_t SeccompKillThreadSigMask(int SigNum) noexcept {
  return (SigNum > 0 && SigNum <= 64) ? (std::uint64_t {1} << (SigNum - 1)) : 0ULL;
}

} // namespace FEX::HLE
