// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

namespace FEXWasm::LibZInternal {

// x86-64 glibc/musl z_stream wire layout. State is reserved by this internal
// session engine; it is not a host pointer and this header is not a public
// z_stream replacement. Pointer and uLong fields are 64-bit, uInt fields are
// 32-bit, and the explicit padding preserves the guest ABI.
struct GuestZStream64 {
  uint64_t NextIn;
  uint32_t AvailableIn;
  uint32_t Padding0;
  uint64_t TotalIn;
  uint64_t NextOut;
  uint32_t AvailableOut;
  uint32_t Padding1;
  uint64_t TotalOut;
  uint64_t Message;
  uint64_t State;
  uint64_t Allocate;
  uint64_t Free;
  uint64_t Opaque;
  int32_t DataType;
  uint32_t Padding2;
  uint64_t Adler;
  uint64_t Reserved;
};

static_assert(sizeof(GuestZStream64) == 112);
static_assert(offsetof(GuestZStream64, NextIn) == 0);
static_assert(offsetof(GuestZStream64, AvailableIn) == 8);
static_assert(offsetof(GuestZStream64, TotalIn) == 16);
static_assert(offsetof(GuestZStream64, NextOut) == 24);
static_assert(offsetof(GuestZStream64, AvailableOut) == 32);
static_assert(offsetof(GuestZStream64, TotalOut) == 40);
static_assert(offsetof(GuestZStream64, Message) == 48);
static_assert(offsetof(GuestZStream64, State) == 56);
static_assert(offsetof(GuestZStream64, Allocate) == 64);
static_assert(offsetof(GuestZStream64, Free) == 72);
static_assert(offsetof(GuestZStream64, Opaque) == 80);
static_assert(offsetof(GuestZStream64, DataType) == 88);
static_assert(offsetof(GuestZStream64, Adler) == 96);
static_assert(offsetof(GuestZStream64, Reserved) == 104);

inline constexpr std::size_t InflateMessageCapacity = 128;

// The high word returned by the private host bridge is a guest-owned message
// table index. UINT32_MAX means the operation left z_stream::msg unchanged.
inline constexpr uint32_t InflateMessagePreserve = UINT32_MAX;
enum InflateMessageID : uint32_t {
  InflateMessageNull = 0,
  InflateMessageIncorrectHeaderCheck = 1,
  InflateMessageUnknownCompressionMethod = 2,
  InflateMessageInvalidWindowSize = 3,
  InflateMessageUnknownHeaderFlags = 4,
  InflateMessageHeaderCRCMismatch = 5,
  InflateMessageInvalidBlockType = 6,
  InflateMessageInvalidStoredBlockLengths = 7,
  InflateMessageTooManyLengthOrDistanceSymbols = 8,
  InflateMessageInvalidCodeLengths = 9,
  InflateMessageInvalidBitLengthRepeat = 10,
  InflateMessageMissingEndOfBlock = 11,
  InflateMessageInvalidLiteralLengths = 12,
  InflateMessageInvalidDistances = 13,
  InflateMessageInvalidLiteralLengthCode = 14,
  InflateMessageInvalidDistanceCode = 15,
  InflateMessageDistanceTooFarBack = 16,
  InflateMessageIncorrectDataCheck = 17,
  InflateMessageIncorrectLengthCheck = 18,
  InflateMessageStreamError = 19,
  InflateMessageInsufficientMemory = 20,
  InflateMessageBufferError = 21,
  InflateMessageIncompatibleVersion = 22,
};

constexpr uint64_t PackInflateResult(int Status, uint32_t MessageID) noexcept {
  return (static_cast<uint64_t>(MessageID) << 32) | static_cast<uint32_t>(Status);
}

constexpr int InflateResultStatus(uint64_t Result) noexcept {
  const uint32_t Status = static_cast<uint32_t>(Result);
  return Status <= static_cast<uint32_t>(INT32_MAX)
    ? static_cast<int>(Status)
    : -1 - static_cast<int>(~Status);
}

constexpr uint32_t InflateResultMessageID(uint64_t Result) noexcept {
  return static_cast<uint32_t>(Result >> 32);
}

struct InflateMessageSnapshot {
  char Text[InflateMessageCapacity] {};
  std::size_t Length {};
  uint32_t ID {};
  bool Truncated {};
};

// These internal helpers implement the stateful host side of the guest bridge.
// Guest pointers are integer addresses and are copied only through the active
// guest-memory helpers. The current profile requires default guest alloc/free
// callbacks and intentionally does not expose host callback pointers or msg
// pointers through GuestZStream64.
#if defined(FEXWASM_LIBZ_LOCAL_STREAM_ENGINE)
#define FEXWASM_LIBZ_INTERNAL static
#elif defined(__GNUC__) || defined(__clang__)
#define FEXWASM_LIBZ_INTERNAL __attribute__((visibility("hidden")))
#else
#define FEXWASM_LIBZ_INTERNAL
#endif
FEXWASM_LIBZ_INTERNAL uint64_t InflateStreamInit2Result(uint64_t GuestStream, int WindowBits,
                                                         uint64_t GuestVersion, int StreamSize,
                                                         uint64_t GuestDefaultAllocate,
                                                         uint64_t GuestDefaultFree,
                                                         uint64_t AllocateUnpacker = 0,
                                                         uint64_t FreeUnpacker = 0) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t InflateStreamRunResult(uint64_t GuestStream, int Flush) noexcept;
FEXWASM_LIBZ_INTERNAL int InflateStreamGetHeader(uint64_t GuestStream, uint64_t GuestHeader) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t InflateStreamSyncResult(uint64_t GuestStream) noexcept;
FEXWASM_LIBZ_INTERNAL int InflateStreamSyncPointResult(uint64_t GuestStream) noexcept;
FEXWASM_LIBZ_INTERNAL int InflateStreamPrimeResult(uint64_t GuestStream, int Bits, int Value) noexcept;
FEXWASM_LIBZ_INTERNAL int InflateStreamValidate(uint64_t GuestStream, int Check) noexcept;
FEXWASM_LIBZ_INTERNAL int InflateStreamUndermine(uint64_t GuestStream, int Subvert) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t InflateStreamCodesUsed(uint64_t GuestStream) noexcept;
FEXWASM_LIBZ_INTERNAL int64_t InflateStreamMarkResult(uint64_t GuestStream) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t InflateStreamEndResult(uint64_t GuestStream) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t InflateStreamResetResult(uint64_t GuestStream) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t InflateStreamResetKeepResult(uint64_t GuestStream) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t InflateStreamReset2Result(uint64_t GuestStream,
                                                          int WindowBits) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t InflateStreamSetDictionaryResult(
  uint64_t GuestStream, uint64_t GuestDictionary, uint32_t DictionaryLength) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t InflateStreamGetDictionaryResult(
  uint64_t GuestStream, uint64_t GuestDictionary, uint64_t GuestDictionaryLength) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t InflateStreamCopyResult(
  uint64_t GuestDestination, uint64_t GuestSource) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t DeflateStreamInit2Result(uint64_t GuestStream, int Level,
                                                         int Method, int WindowBits,
                                                         int MemoryLevel, int Strategy,
                                                         uint64_t GuestVersion, int StreamSize,
                                                         uint64_t GuestDefaultAllocate,
                                                         uint64_t GuestDefaultFree,
                                                         uint64_t AllocateUnpacker = 0,
                                                         uint64_t FreeUnpacker = 0) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t DeflateStreamParamsResult(uint64_t GuestStream,
                                                          int Level, int Strategy) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t DeflateStreamBound(uint64_t GuestStream,
                                                   uint64_t SourceLength) noexcept;
FEXWASM_LIBZ_INTERNAL int DeflateStreamTune(uint64_t GuestStream, int GoodLength, int MaxLazy,
                                           int NiceLength, int MaxChain) noexcept;
FEXWASM_LIBZ_INTERNAL int DeflateStreamPrime(uint64_t GuestStream, int Bits, int Value) noexcept;
FEXWASM_LIBZ_INTERNAL int DeflateStreamSetHeader(uint64_t GuestStream, uint64_t GuestHeader) noexcept;
FEXWASM_LIBZ_INTERNAL int DeflateStreamPending(uint64_t GuestStream,
                                               uint64_t GuestPending,
                                               uint64_t GuestBits) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t DeflateStreamRunResult(uint64_t GuestStream, int Flush) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t DeflateStreamEndResult(uint64_t GuestStream) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t DeflateStreamResetResult(uint64_t GuestStream) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t DeflateStreamResetKeepResult(uint64_t GuestStream) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t DeflateStreamSetDictionaryResult(
  uint64_t GuestStream, uint64_t GuestDictionary, uint32_t DictionaryLength) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t DeflateStreamGetDictionaryResult(
  uint64_t GuestStream, uint64_t GuestDictionary, uint64_t GuestDictionaryLength) noexcept;
FEXWASM_LIBZ_INTERNAL uint64_t DeflateStreamCopyResult(
  uint64_t GuestDestination, uint64_t GuestSource) noexcept;

FEXWASM_LIBZ_INTERNAL int InflateStreamInit2(uint64_t GuestStream, int WindowBits,
                                              uint64_t GuestVersion, int StreamSize) noexcept;
FEXWASM_LIBZ_INTERNAL int InflateStreamRun(uint64_t GuestStream, int Flush) noexcept;
FEXWASM_LIBZ_INTERNAL int InflateStreamEnd(uint64_t GuestStream) noexcept;
FEXWASM_LIBZ_INTERNAL int InflateStreamReset(uint64_t GuestStream) noexcept;
FEXWASM_LIBZ_INTERNAL int InflateStreamReset2(uint64_t GuestStream, int WindowBits) noexcept;
FEXWASM_LIBZ_INTERNAL int InflateStreamSetDictionary(uint64_t GuestStream, uint64_t GuestDictionary,
                                                       uint32_t DictionaryLength) noexcept;
FEXWASM_LIBZ_INTERNAL int InflateStreamGetDictionary(uint64_t GuestStream, uint64_t GuestDictionary,
                                                       uint64_t GuestDictionaryLength) noexcept;
FEXWASM_LIBZ_INTERNAL int DeflateStreamInit2(uint64_t GuestStream, int Level, int Method,
                                              int WindowBits, int MemoryLevel, int Strategy,
                                              uint64_t GuestVersion, int StreamSize) noexcept;
FEXWASM_LIBZ_INTERNAL int DeflateStreamRun(uint64_t GuestStream, int Flush) noexcept;
FEXWASM_LIBZ_INTERNAL int DeflateStreamEnd(uint64_t GuestStream) noexcept;
FEXWASM_LIBZ_INTERNAL int DeflateStreamReset(uint64_t GuestStream) noexcept;
FEXWASM_LIBZ_INTERNAL int DeflateStreamSetDictionary(uint64_t GuestStream, uint64_t GuestDictionary,
                                                        uint32_t DictionaryLength) noexcept;
FEXWASM_LIBZ_INTERNAL int DeflateStreamGetDictionary(uint64_t GuestStream, uint64_t GuestDictionary,
                                                        uint64_t GuestDictionaryLength) noexcept;

// Native engine tests use stable nonzero markers in place of guest function
// addresses. The production guest wrapper supplies its real default callback
// addresses to InflateStreamInit2Result.
inline constexpr uint64_t InflateTestDefaultAllocate = UINT64_C(0x100000001);
inline constexpr uint64_t InflateTestDefaultFree = UINT64_C(0x100000002);

// Keeps zlib's host-owned diagnostic text available to a later guest-facing
// message bridge without exposing the host static-string address.
FEXWASM_LIBZ_INTERNAL bool GetInflateStreamMessage(uint64_t GuestStream,
                                                    InflateMessageSnapshot* Message) noexcept;

#undef FEXWASM_LIBZ_INTERNAL

} // namespace FEXWasm::LibZInternal
