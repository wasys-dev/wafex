// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <utility>

namespace FEXCore::CPU {

// Wire protocol over existing wasm_code_arena.publish(id, generation, ptr, len, count).
// Normal publication uses count > 0; negative counts are ignored (return 0) by legacy hosts.
inline constexpr int32_t kGuestPreIRPeek = -1;
inline constexpr int32_t kGuestPreIRRecord = -2;
inline constexpr int32_t kGuestPreIRBind = -3;
inline constexpr uint32_t kGuestPreIRMaxSpan = 65536u;
inline constexpr uint32_t kGuestPreIRRecordBytes = 48u;
inline constexpr uint32_t kGuestPreIRBindBytes = 16u;
inline constexpr uint64_t kWafexJitAbiVersion = 28ULL;

struct alignas(8) GuestPreIRRecord final {
  uint64_t KeyHi = 0;
  uint64_t KeyLo = 0;
  uint64_t GuestRIP = 0;
  uint32_t SpanLen = 0;
  uint32_t Flags = 0;
  uint64_t CodeHashHi = 0;
  uint64_t CodeHashLo = 0;
};
static_assert(sizeof(GuestPreIRRecord) == kGuestPreIRRecordBytes);
static_assert(offsetof(GuestPreIRRecord, KeyHi) == 0);
static_assert(offsetof(GuestPreIRRecord, KeyLo) == 8);
static_assert(offsetof(GuestPreIRRecord, GuestRIP) == 16);
static_assert(offsetof(GuestPreIRRecord, SpanLen) == 24);
static_assert(offsetof(GuestPreIRRecord, Flags) == 28);
static_assert(offsetof(GuestPreIRRecord, CodeHashHi) == 32);
static_assert(offsetof(GuestPreIRRecord, CodeHashLo) == 40);

struct alignas(8) GuestPreIRBindRequest final {
  uint64_t CandidateToken = 0;
  uint64_t ExpectedCodeHashLo = 0;
};
static_assert(sizeof(GuestPreIRBindRequest) == kGuestPreIRBindBytes);
static_assert(offsetof(GuestPreIRBindRequest, CandidateToken) == 0);
static_assert(offsetof(GuestPreIRBindRequest, ExpectedCodeHashLo) == 8);

struct GuestPreIRHash128 final {
  uint64_t Hi = 0;
  uint64_t Lo = 0;
  bool operator==(const GuestPreIRHash128& Other) const noexcept = default;
};

namespace detail {
inline uint64_t PreIRMix64(uint64_t H, uint64_t V) noexcept {
  H ^= V + 0x9E3779B97F4A7C15ULL + (H << 6) + (H >> 2);
  H ^= H >> 30;
  H *= 0xBF58476D1CE4E5B9ULL;
  H ^= H >> 27;
  H *= 0x94D049BB133111EBULL;
  return H ^ (H >> 31);
}
} // namespace detail

inline GuestPreIRHash128 ComputeGuestSpanHash128(std::span<const uint8_t> Span) noexcept {
  uint64_t Hi = 0xCBF29CE484222325ULL ^ static_cast<uint64_t>(Span.size());
  uint64_t Lo = 0x84222325CBF29CE4ULL ^ (static_cast<uint64_t>(Span.size()) * 0x9E3779B97F4A7C15ULL);
  size_t Offset = 0;
  while (Offset + 8 <= Span.size()) {
    uint64_t Word = 0;
    std::memcpy(&Word, Span.data() + Offset, 8);
    Hi = detail::PreIRMix64(Hi, Word);
    Lo = detail::PreIRMix64(Lo, Word ^ 0x517CC1B727220A95ULL);
    Offset += 8;
  }
  if (Offset < Span.size()) {
    uint64_t Tail = 0;
    std::memcpy(&Tail, Span.data() + Offset, Span.size() - Offset);
    Hi = detail::PreIRMix64(Hi, Tail);
    Lo = detail::PreIRMix64(Lo, Tail ^ static_cast<uint64_t>(Span.size() - Offset));
  }
  return {Hi, Lo};
}

inline GuestPreIRHash128 ComputeGuestPreIRKey(uint32_t GuestArch,
                                              uint64_t JitAbiVersion,
                                              bool Is64BitCode,
                                              uint64_t ModeFlags,
                                              uint64_t GuestRIP,
                                              std::span<const uint8_t> FirstBytes) noexcept {
  const size_t PrefixLen = FirstBytes.size() < 16 ? FirstBytes.size() : 16;
  const auto PrefixHash = ComputeGuestSpanHash128(FirstBytes.first(PrefixLen));
  uint64_t Hi = detail::PreIRMix64(PrefixHash.Hi, GuestRIP);
  Hi = detail::PreIRMix64(Hi, JitAbiVersion);
  uint64_t Lo = detail::PreIRMix64(PrefixHash.Lo, (static_cast<uint64_t>(GuestArch) << 1) | (Is64BitCode ? 1ULL : 0ULL));
  Lo = detail::PreIRMix64(Lo, ModeFlags);
  return {Hi, Lo};
}

inline bool ValidateGuestPreIRSpan(uint64_t GuestRIP, uint32_t SpanLen) noexcept {
  if (SpanLen == 0 || SpanLen > kGuestPreIRMaxSpan) {
    return false;
  }
  return GuestRIP <= UINT64_MAX - static_cast<uint64_t>(SpanLen);
}

} // namespace FEXCore::CPU
