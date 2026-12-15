// SPDX-License-Identifier: MIT
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace FEXCore::CPU {

inline constexpr std::uint32_t SharedFileAcquire = 1;
inline constexpr std::uint32_t SharedFileRelease = 2;
inline constexpr std::uint32_t SharedFileFlush = 3;
inline constexpr std::uint32_t SharedFileAcquireWritable = 4;
inline constexpr std::uint32_t SharedFileFlushFile = 5;
inline constexpr std::uint32_t SharedFileBeginFileWrite = 6;
inline constexpr std::uint32_t SharedFileEndFileWrite = 7;
inline constexpr std::uint32_t SharedFileBeginFileShrink = 8;

struct SharedFileRequest {
  std::uint32_t Operation;
  std::uint32_t Reserved;
  std::uint64_t Value;
};

struct SharedFileReply {
  std::int32_t Status;
  std::uint32_t ValidBytes;
  std::uint64_t Token;
  std::uint64_t SharedOffset;
};

static_assert(std::endian::native == std::endian::little);
static_assert(std::is_standard_layout_v<SharedFileRequest>);
static_assert(std::is_trivially_copyable_v<SharedFileRequest>);
static_assert(sizeof(SharedFileRequest) == 16);
static_assert(offsetof(SharedFileRequest, Operation) == 0);
static_assert(offsetof(SharedFileRequest, Reserved) == 4);
static_assert(offsetof(SharedFileRequest, Value) == 8);
static_assert(std::is_standard_layout_v<SharedFileReply>);
static_assert(std::is_trivially_copyable_v<SharedFileReply>);
static_assert(sizeof(SharedFileReply) == 24);
static_assert(offsetof(SharedFileReply, Status) == 0);
static_assert(offsetof(SharedFileReply, ValidBytes) == 4);
static_assert(offsetof(SharedFileReply, Token) == 8);
static_assert(offsetof(SharedFileReply, SharedOffset) == 16);

// Messages are single AF_UNIX SOCK_SEQPACKET records. Send functions return
// zero or -errno. Receive functions return one for a complete record, zero for
// EOF, or -errno for malformed records and transport errors.
[[nodiscard]] int SendSharedFileRequest(int Socket, const SharedFileRequest& Request, int File = -1) noexcept;
[[nodiscard]] int ReceiveSharedFileRequest(int Socket, SharedFileRequest& Request, int& File) noexcept;
[[nodiscard]] int SendSharedFileReply(int Socket, const SharedFileReply& Reply) noexcept;
[[nodiscard]] int ReceiveSharedFileReply(int Socket, SharedFileReply& Reply) noexcept;

} // namespace FEXCore::CPU
