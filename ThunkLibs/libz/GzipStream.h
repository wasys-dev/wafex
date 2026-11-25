// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

namespace FEXWasm::LibZInternal {

// x86-64 zlib's public gzFile_s prefix is 24 bytes. The trailing token is
// private thunk state and is never interpreted as a host pointer.
struct GuestGzFile64 {
  uint32_t Have;
  uint32_t Padding;
  uint64_t Next;
  int64_t Position;
  uint64_t Token;
};

static_assert(sizeof(GuestGzFile64) == 32);
static_assert(offsetof(GuestGzFile64, Have) == 0);
static_assert(offsetof(GuestGzFile64, Next) == 8);
static_assert(offsetof(GuestGzFile64, Position) == 16);
static_assert(offsetof(GuestGzFile64, Token) == 24);

// Result copied into the calling guest wrapper's stack by the first gzerror
// bridge. MessageLength includes the terminating NUL.
struct GuestGzipErrorQueryResult {
  int32_t ErrorCode;
  uint32_t Reserved;
  uint64_t MessageLength;
  uint64_t SnapshotToken;
};

static_assert(sizeof(GuestGzipErrorQueryResult) == 24);
static_assert(offsetof(GuestGzipErrorQueryResult, ErrorCode) == 0);
static_assert(offsetof(GuestGzipErrorQueryResult, MessageLength) == 8);
static_assert(offsetof(GuestGzipErrorQueryResult, SnapshotToken) == 16);

inline constexpr int GzipErrorBeginFailed = 0;
inline constexpr int GzipErrorBeginReady = 1;
inline constexpr int GzipErrorBeginOutOfMemory = 2;
inline constexpr int GzipErrorCopyFailed = 0;
inline constexpr int GzipErrorCopySucceeded = 1;
inline constexpr int GzipErrorCopyStaleSnapshot = 2;

inline constexpr uint64_t GzipCloseConsumedBit = UINT64_C(1) << 32;

constexpr uint64_t PackGzipCloseResult(int Status, bool Consumed) noexcept {
  return (Consumed ? GzipCloseConsumedBit : 0) | static_cast<uint32_t>(Status);
}

constexpr int GzipCloseStatus(uint64_t Result) noexcept {
  const uint32_t Status = static_cast<uint32_t>(Result);
  return Status <= static_cast<uint32_t>(INT32_MAX)
    ? static_cast<int>(Status)
    : -1 - static_cast<int>(~Status);
}

constexpr bool GzipCloseConsumed(uint64_t Result) noexcept {
  return (Result & GzipCloseConsumedBit) != 0;
}

#if defined(FEXWASM_LIBZ_LOCAL_GZIP_STREAM)
#define FEXWASM_LIBZ_GZIP_INTERNAL static
#elif defined(__GNUC__) || defined(__clang__)
#define FEXWASM_LIBZ_GZIP_INTERNAL __attribute__((visibility("hidden")))
#else
#define FEXWASM_LIBZ_GZIP_INTERNAL
#endif

FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamOpenResult(
  uint64_t GuestFile, int FD, uint64_t GuestMode) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamReadResult(
  uint64_t GuestFile, uint64_t GuestBuffer, unsigned Length) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamWriteResult(
  uint64_t GuestFile, uint64_t GuestBuffer, unsigned Length) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL uint64_t GzipStreamReadItemsResult(
  uint64_t GuestFile, uint64_t GuestBuffer, uint64_t Size, uint64_t Items) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL uint64_t GzipStreamWriteItemsResult(
  uint64_t GuestFile, uint64_t GuestBuffer, uint64_t Size, uint64_t Items) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamPutSResult(
  uint64_t GuestFile, uint64_t GuestString) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamGetSResult(
  uint64_t GuestFile, uint64_t GuestBuffer, int Length) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int64_t GzipStreamPrintfPrepareResult(
  uint64_t GuestFile, uint64_t GuestSessionToken) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamPrintfFinishResult(
  uint64_t GuestFile, uint64_t SessionToken, uint64_t GuestBytes,
  uint32_t Length) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamPrintfOutOfMemoryResult(
  uint64_t GuestFile, uint64_t SessionToken) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamBufferResult(
  uint64_t GuestFile, unsigned Size) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamSetParamsResult(
  uint64_t GuestFile, int Level, int Strategy) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamDirectResult(uint64_t GuestFile) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamFlushResult(
  uint64_t GuestFile, int Flush) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamGetCResult(uint64_t GuestFile) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamUngetCResult(
  uint64_t GuestFile, int Character) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamPutCResult(uint64_t GuestFile, int Character) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int64_t GzipStreamSeekResult(
  uint64_t GuestFile, int64_t Offset, int Whence) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int64_t GzipStreamTellResult(uint64_t GuestFile) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int64_t GzipStreamOffsetResult(uint64_t GuestFile) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamEofResult(uint64_t GuestFile) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL void GzipStreamClearErrorResult(uint64_t GuestFile) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamRewindResult(uint64_t GuestFile) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamErrorBeginResult(
  uint64_t GuestFile, uint64_t GuestErrnum, uint64_t GuestQueryResult) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL int GzipStreamErrorCopyResult(
  uint64_t GuestFile, uint64_t SnapshotToken, uint64_t GuestMessage,
  uint64_t MessageLength) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL uint64_t GzipStreamCloseResult(uint64_t GuestFile) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL uint64_t GzipStreamCloseReadResult(uint64_t GuestFile) noexcept;
FEXWASM_LIBZ_GZIP_INTERNAL uint64_t GzipStreamCloseWriteResult(uint64_t GuestFile) noexcept;

#undef FEXWASM_LIBZ_GZIP_INTERNAL

} // namespace FEXWasm::LibZInternal
