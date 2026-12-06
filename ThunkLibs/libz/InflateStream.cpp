// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|libz
$end_info$
*/

#include "InflateStream.h"
#include "StreamRegistry.h"

#include <FEXWasm/ThunkArguments.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <utility>
#include <zlib.h>

// The dictionary entrypoints need the pinned zlib state fields to preserve
// their validation and checksum order without handing zlib a guest pointer.
#include "zutil.h"
#include "inftrees.h"
#include "inflate.h"

namespace FEXWasm::LibZInternal {
namespace {

static_assert(sizeof(uInt) == sizeof(uint32_t));
static_assert(sizeof(uLong) == sizeof(uint64_t));
static_assert(sizeof(long) == sizeof(int64_t));
static_assert(sizeof(z_stream) == sizeof(GuestZStream64));
static_assert(offsetof(z_stream, next_in) == offsetof(GuestZStream64, NextIn));
static_assert(offsetof(z_stream, avail_in) == offsetof(GuestZStream64, AvailableIn));
static_assert(offsetof(z_stream, total_in) == offsetof(GuestZStream64, TotalIn));
static_assert(offsetof(z_stream, next_out) == offsetof(GuestZStream64, NextOut));
static_assert(offsetof(z_stream, avail_out) == offsetof(GuestZStream64, AvailableOut));
static_assert(offsetof(z_stream, total_out) == offsetof(GuestZStream64, TotalOut));
static_assert(offsetof(z_stream, msg) == offsetof(GuestZStream64, Message));
static_assert(offsetof(z_stream, state) == offsetof(GuestZStream64, State));
static_assert(offsetof(z_stream, zalloc) == offsetof(GuestZStream64, Allocate));
static_assert(offsetof(z_stream, zfree) == offsetof(GuestZStream64, Free));
static_assert(offsetof(z_stream, opaque) == offsetof(GuestZStream64, Opaque));
static_assert(offsetof(z_stream, data_type) == offsetof(GuestZStream64, DataType));
static_assert(offsetof(z_stream, adler) == offsetof(GuestZStream64, Adler));
static_assert(offsetof(z_stream, reserved) == offsetof(GuestZStream64, Reserved));
static_assert(sizeof(gz_header) == 80 && offsetof(gz_header, time) == 8 &&
              offsetof(gz_header, os) == 20 && offsetof(gz_header, extra) == 24 &&
              offsetof(gz_header, extra_len) == 32 && offsetof(gz_header, extra_max) == 36 &&
              offsetof(gz_header, name) == 40 && offsetof(gz_header, name_max) == 48 &&
              offsetof(gz_header, comment) == 56 && offsetof(gz_header, comm_max) == 64 &&
              offsetof(gz_header, hcrc) == 68 && offsetof(gz_header, done) == 72);

struct FreeBytes {
  void operator()(Bytef* Buffer) const noexcept {
    std::free(Buffer);
  }
};

using OwnedBytes = std::unique_ptr<Bytef, FreeBytes>;

OwnedBytes AllocateBytes(std::size_t Size) noexcept {
  if (Size == 0) {
    return {};
  }
  return OwnedBytes{static_cast<Bytef*>(std::malloc(Size))};
}

using InflateSession = StreamSession;

bool AddOffset(uint64_t Base, std::size_t Offset, uint64_t* Address) noexcept {
  if (Offset > std::numeric_limits<uint64_t>::max() - Base) {
    uint8_t Byte {};
    (void)FEXWasmReadThunkArguments(&Byte, std::numeric_limits<uint64_t>::max(), sizeof(Byte));
    return false;
  }
  *Address = Base + static_cast<uint64_t>(Offset);
  return true;
}

template<typename T>
bool ReadField(uint64_t Base, std::size_t Offset, T* Value) noexcept {
  uint64_t Address {};
  return AddOffset(Base, Offset, &Address) && FEXWasmReadThunkArguments(Value, Address, sizeof(*Value));
}

template<typename T>
bool WriteField(uint64_t Base, std::size_t Offset, const T& Value) noexcept {
  uint64_t Address {};
  if (Offset > std::numeric_limits<uint64_t>::max() - Base) {
    uint8_t Byte {};
    (void)FEXWasmWriteThunkResult(std::numeric_limits<uint64_t>::max(), &Byte, sizeof(Byte));
    return false;
  }
  Address = Base + static_cast<uint64_t>(Offset);
  return FEXWasmWriteThunkResult(Address, &Value, sizeof(Value));
}

bool ReadStream(uint64_t GuestAddress, GuestZStream64* Stream) noexcept {
  return FEXWasmReadThunkArguments(Stream, GuestAddress, sizeof(*Stream));
}

constexpr int HeaderFieldUnchanged = -2;
constexpr auto HeaderTimeUnchanged = std::numeric_limits<uLong>::max();
constexpr auto HeaderExtraUnchanged = std::numeric_limits<uInt>::max();

struct InflateHeaderCursor {
  inflate_mode Mode {};
  unsigned Bits {};
  unsigned Length {};
};

void PrepareInflateHeaderOutput(gz_header& Head) noexcept {
  Head.text = Head.xflags = Head.os = Head.hcrc = Head.done = HeaderFieldUnchanged;
  Head.time = HeaderTimeUnchanged;
  Head.extra_len = HeaderExtraUnchanged;
}

bool PublishInflateHeaderBytes(uint64_t Header, std::size_t PointerField, std::size_t CapacityField,
                               unsigned& Stored, std::span<const Bytef> Bytes) noexcept {
  if (Bytes.empty()) {
    return true;
  }
  uint64_t Target {};
  if (!ReadField(Header, PointerField, &Target)) {
    return false;
  }
  if (!Target) {
    return true;
  }
  uint32_t Capacity {};
  if (!ReadField(Header, CapacityField, &Capacity)) {
    return false;
  }
  if (Capacity <= Stored) {
    return true;
  }
  const auto Count = std::min<std::size_t>(Bytes.size(), Capacity - Stored);
  if (Stored > std::numeric_limits<uint64_t>::max() - Target) {
    (void)FEXWasmWriteThunkResult(std::numeric_limits<uint64_t>::max(), Bytes.data(), 1);
    return false;
  }
  if (!FEXWasmWriteThunkResult(Target + Stored, Bytes.data(), Count)) {
    return false;
  }
  Stored += static_cast<unsigned>(Count);
  return true;
}

enum class HeaderStringResult { Complete, Pending, Fault };

HeaderStringResult PublishInflateHeaderString(uint64_t Header, std::size_t PointerField,
                                              std::size_t CapacityField, bool Present,
                                              unsigned& Stored, std::span<const Bytef>& Bytes) noexcept {
  if (!Present) {
    const uint64_t Null {};
    return WriteField(Header, PointerField, Null) ? HeaderStringResult::Complete : HeaderStringResult::Fault;
  }
  const auto End = std::find(Bytes.begin(), Bytes.end(), 0);
  const bool Terminated = End != Bytes.end();
  const auto Length = Terminated ? static_cast<std::size_t>(End - Bytes.begin()) + 1 : Bytes.size();
  if (!PublishInflateHeaderBytes(Header, PointerField, CapacityField, Stored, Bytes.first(Length))) {
    return HeaderStringResult::Fault;
  }
  Bytes = Bytes.subspan(Length);
  if (!Terminated) {
    return HeaderStringResult::Pending;
  }
  Stored = 0;
  return HeaderStringResult::Complete;
}

bool PublishInflateHeader(InflateHeaderState& Header, const InflateHeaderCursor& Before,
                          int Flags, std::span<const Bytef> Bytes) noexcept {
  const uint64_t Guest = Header.GuestAddress;
  const auto& Head = Header.Host;
  if ((Head.text != HeaderFieldUnchanged && !WriteField(Guest, offsetof(gz_header, text), Head.text)) ||
      (Head.time != HeaderTimeUnchanged && !WriteField(Guest, offsetof(gz_header, time), Head.time)) ||
      (Head.xflags != HeaderFieldUnchanged && !WriteField(Guest, offsetof(gz_header, xflags), Head.xflags)) ||
      (Head.os != HeaderFieldUnchanged && !WriteField(Guest, offsetof(gz_header, os), Head.os))) {
    return false;
  }
  if (Head.done == -1) {
    return WriteField(Guest, offsetof(gz_header, done), Head.done);
  }

  // Native zlib validates and advances the envelope itself. Its buffers are
  // null, so name/comment do not increment native length; keep the copied
  // guest byte count independently, including when a buffer is truncated.
  // Only inspect the input bytes native consumed. Finish at HCRC, before any
  // deflate payload that may also have been consumed by that same call.
  if (Before.Mode <= OS) {
    if (Head.os == HeaderFieldUnchanged) {
      return true;
    }
    constexpr std::array<std::size_t, 4> FixedWidths {2, 2, 4, 2};
    std::size_t FixedBytes {};
    for (unsigned Mode = Before.Mode; Mode <= OS; ++Mode) {
      const auto Width = FixedWidths[Mode - HEAD];
      FixedBytes += Mode == Before.Mode ? Width - Before.Bits / 8 : Width;
    }
    if (FixedBytes > Bytes.size()) {
      return false;
    }
    Bytes = Bytes.subspan(FixedBytes);
  }
  if (Before.Mode <= EXLEN) {
    if (Flags & 0x0400) {
      if (Head.extra_len == HeaderExtraUnchanged) {
        return true;
      }
      const std::size_t LengthBytes = 2 - (Before.Mode == EXLEN ? Before.Bits / 8 : 0);
      if (LengthBytes > Bytes.size() || !WriteField(Guest, offsetof(gz_header, extra_len), Head.extra_len)) {
        return false;
      }
      Header.ExtraLength = Head.extra_len;
      Bytes = Bytes.subspan(LengthBytes);
    } else {
      const uint64_t Null {};
      if (!WriteField(Guest, offsetof(gz_header, extra), Null)) {
        return false;
      }
    }
  }
  if (Before.Mode <= EXTRA && (Flags & 0x0400)) {
    const unsigned Remaining = Before.Mode == EXTRA ? Before.Length : Header.ExtraLength;
    if (Remaining > Header.ExtraLength) {
      return false;
    }
    unsigned Offset = Header.ExtraLength - Remaining;
    const auto Count = std::min<std::size_t>(Remaining, Bytes.size());
    if (!PublishInflateHeaderBytes(Guest, offsetof(gz_header, extra), offsetof(gz_header, extra_max),
                                   Offset, Bytes.first(Count))) {
      return false;
    }
    if (Count < Remaining) {
      return true;
    }
    Bytes = Bytes.subspan(Count);
  }
  if (Before.Mode <= NAME) {
    const auto Result = PublishInflateHeaderString(Guest, offsetof(gz_header, name), offsetof(gz_header, name_max),
                                                   Flags & 0x0800, Header.StringOffset, Bytes);
    if (Result != HeaderStringResult::Complete) {
      return Result == HeaderStringResult::Pending;
    }
  }
  if (Before.Mode <= COMMENT) {
    const auto Result = PublishInflateHeaderString(Guest, offsetof(gz_header, comment), offsetof(gz_header, comm_max),
                                                   Flags & 0x1000, Header.StringOffset, Bytes);
    if (Result != HeaderStringResult::Complete) {
      return Result == HeaderStringResult::Pending;
    }
  }
  return (Head.hcrc == HeaderFieldUnchanged || WriteField(Guest, offsetof(gz_header, hcrc), Head.hcrc)) &&
         (Head.done == HeaderFieldUnchanged || WriteField(Guest, offsetof(gz_header, done), Head.done));
}

SessionReference AcquireInflateControlSession(uint64_t GuestStream) noexcept {
  uint64_t Allocate {};
  uint64_t Free {};
  uint64_t Token {};
  if (GuestStream == 0 ||
      !ReadField(GuestStream, offsetof(GuestZStream64, Allocate), &Allocate) || Allocate == 0 ||
      !ReadField(GuestStream, offsetof(GuestZStream64, Free), &Free) || Free == 0 ||
      !ReadField(GuestStream, offsetof(GuestZStream64, State), &Token) || Token == 0) {
    return {};
  }
  SessionReference Session = AcquireSession(GuestStream, Token, StreamFamily::Inflate);
  if (!Session || Allocate != Session->GuestDefaultAllocate || Free != Session->GuestDefaultFree) {
    return {};
  }
  return Session;
}

template<typename Result, typename Operation>
Result WithInflateControlSession(uint64_t GuestStream, Result Error, Operation Run) noexcept {
  SessionReference Session = AcquireInflateControlSession(GuestStream);
  if (!Session) {
    return Error;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->EndCalled || Session->Poisoned) {
    return Error;
  }
  return Run(Session->Stream);
}

void CaptureMessage(InflateSession& Session) noexcept {
  Session.Message = {};
  if (Session.Stream.msg == Z_NULL) {
    return;
  }

  // zlib 1.3.1 exposes only short static diagnostics here. Copy rather than
  // retain the host string address in state that a later guest bridge may use.
  while (Session.Message.Length + 1 < sizeof(Session.Message.Text) &&
         Session.Stream.msg[Session.Message.Length] != '\0') {
    Session.Message.Text[Session.Message.Length] = Session.Stream.msg[Session.Message.Length];
    ++Session.Message.Length;
  }
  Session.Message.Text[Session.Message.Length] = '\0';
  Session.Message.Truncated = Session.Stream.msg[Session.Message.Length] != '\0';
  if (Session.Message.Truncated) {
    return;
  }

  struct MessageEntry {
    const char* Text;
    uint32_t ID;
  };
  static constexpr MessageEntry Messages[] = {
    {"incorrect header check", InflateMessageIncorrectHeaderCheck},
    {"unknown compression method", InflateMessageUnknownCompressionMethod},
    {"invalid window size", InflateMessageInvalidWindowSize},
    {"unknown header flags set", InflateMessageUnknownHeaderFlags},
    {"header crc mismatch", InflateMessageHeaderCRCMismatch},
    {"invalid block type", InflateMessageInvalidBlockType},
    {"invalid stored block lengths", InflateMessageInvalidStoredBlockLengths},
    {"too many length or distance symbols", InflateMessageTooManyLengthOrDistanceSymbols},
    {"invalid code lengths set", InflateMessageInvalidCodeLengths},
    {"invalid bit length repeat", InflateMessageInvalidBitLengthRepeat},
    {"invalid code -- missing end-of-block", InflateMessageMissingEndOfBlock},
    {"invalid literal/lengths set", InflateMessageInvalidLiteralLengths},
    {"invalid distances set", InflateMessageInvalidDistances},
    {"invalid literal/length code", InflateMessageInvalidLiteralLengthCode},
    {"invalid distance code", InflateMessageInvalidDistanceCode},
    {"invalid distance too far back", InflateMessageDistanceTooFarBack},
    {"incorrect data check", InflateMessageIncorrectDataCheck},
    {"incorrect length check", InflateMessageIncorrectLengthCheck},
    {"stream error", InflateMessageStreamError},
    {"insufficient memory", InflateMessageInsufficientMemory},
    {"buffer error", InflateMessageBufferError},
    {"incompatible version", InflateMessageIncompatibleVersion},
  };
  for (const auto& Entry : Messages) {
    if (std::strcmp(Session.Message.Text, Entry.Text) == 0) {
      Session.Message.ID = Entry.ID;
      return;
    }
  }
}

bool SameMessage(const InflateMessageSnapshot& Left,
                 const InflateMessageSnapshot& Right) noexcept {
  return Left.ID == Right.ID && Left.Length == Right.Length &&
         Left.Truncated == Right.Truncated &&
         std::memcmp(Left.Text, Right.Text, sizeof(Left.Text)) == 0;
}

uint64_t ResultWithMessage(int Status, uint32_t MessageID) noexcept {
  return PackInflateResult(Status, MessageID);
}

uint32_t ChangedMessageID(const InflateMessageSnapshot& Before,
                          const InflateMessageSnapshot& After) noexcept {
  return SameMessage(Before, After) ? InflateMessagePreserve : After.ID;
}

bool RangesOverlap(uint64_t LeftStart, uint32_t LeftSize,
                   uint64_t RightStart, uint32_t RightSize) noexcept {
  if (LeftSize == 0 || RightSize == 0) {
    return false;
  }
  // Difference comparisons avoid overflow even when a caller's full capacity
  // crosses the numeric end of the guest address space. The subsequent copy
  // still decides whether the actually consumed/produced prefix is accessible.
  return LeftStart <= RightStart
    ? RightStart - LeftStart < LeftSize
    : LeftStart - RightStart < RightSize;
}

bool ResetAdlerForWindowBits(int WindowBits) noexcept {
  if (WindowBits < 0) {
    return false;
  }
  // Pinned zlib computes a nonzero wrap as (windowBits >> 4) + 5 for
  // nonnegative modes. inflateResetKeep() writes strm->adler = wrap & 1
  // whenever wrap is nonzero, including zero for gzip-only mode.
  const int Wrap = (WindowBits >> 4) + 5;
  return Wrap != 0;
}

inline constexpr std::size_t InflateDictionaryChunkCapacity = 4096;
inline constexpr std::size_t InflateDictionaryWindowCapacity = 1U << MAX_WBITS;

// Read the complete dictionary only when the pinned inflate path checks its
// Adler id. Keep just the suffix which updatewindow() can retain; raw inflate
// does not inspect bytes preceding that suffix.
bool ReadInflateDictionary(uint64_t GuestAddress, uint32_t Length, uint32_t WindowSize,
                           bool CalculateAdler, uLong AdlerSeed,
                           std::array<Bytef, InflateDictionaryWindowCapacity>* Tail,
                           uint32_t* TailLength, uLong* Adler) noexcept {
  const uint32_t Keep = std::min(Length, WindowSize);
  const uint64_t TailStart = Length - Keep;
  *TailLength = Keep;
  *Adler = AdlerSeed;

  if (!CalculateAdler) {
    if (Keep == 0) {
      return true;
    }
    if (TailStart > std::numeric_limits<uint64_t>::max() - GuestAddress) {
      Bytef InvalidByte {};
      (void)FEXWasmReadThunkArguments(&InvalidByte, std::numeric_limits<uint64_t>::max(), 1);
      return false;
    }
    return FEXWasmReadThunkArguments(Tail->data(), GuestAddress + TailStart, Keep);
  }

  std::array<Bytef, InflateDictionaryChunkCapacity> Chunk {};
  uint64_t Offset {};
  while (Offset < Length) {
    const uint32_t ChunkLength = static_cast<uint32_t>(
      std::min<uint64_t>(Chunk.size(), static_cast<uint64_t>(Length) - Offset));
    if (Offset > std::numeric_limits<uint64_t>::max() - GuestAddress) {
      Bytef InvalidByte {};
      (void)FEXWasmReadThunkArguments(&InvalidByte, std::numeric_limits<uint64_t>::max(), 1);
      return false;
    }
    if (!FEXWasmReadThunkArguments(Chunk.data(), GuestAddress + Offset, ChunkLength)) {
      return false;
    }
    *Adler = ::adler32(*Adler, Chunk.data(), ChunkLength);

    const uint64_t ChunkEnd = Offset + ChunkLength;
    if (ChunkEnd > TailStart) {
      const uint64_t CopyStart = std::max(Offset, TailStart);
      const std::size_t SourceOffset = static_cast<std::size_t>(CopyStart - Offset);
      const std::size_t DestinationOffset = static_cast<std::size_t>(CopyStart - TailStart);
      const std::size_t CopyLength = static_cast<std::size_t>(ChunkEnd - CopyStart);
      std::memcpy(Tail->data() + DestinationOffset, Chunk.data() + SourceOffset, CopyLength);
    }
    Offset = ChunkEnd;
  }
  return true;
}

uLong InflateDictionaryAdler(const Bytef* Dictionary, uint32_t Length) noexcept {
  const uLong Initial = ::adler32(0L, Z_NULL, 0);
  return ::adler32(Initial, Dictionary, Length);
}

} // namespace

uint32_t CaptureInflateStreamMessage(StreamSession& Session) noexcept {
  CaptureMessage(Session);
  return Session.Message.ID;
}

#if defined(FEXWASM_LIBZ_LOCAL_STREAM_ENGINE)
#define FEXWASM_LIBZ_INTERNAL static
#elif defined(__GNUC__) || defined(__clang__)
#define FEXWASM_LIBZ_INTERNAL __attribute__((visibility("hidden")))
#else
#define FEXWASM_LIBZ_INTERNAL
#endif

uint64_t InflateStreamInit2Result(uint64_t GuestStream, int WindowBits,
                                  uint64_t GuestVersion, int StreamSize,
                                  uint64_t GuestDefaultAllocate,
                                  uint64_t GuestDefaultFree,
                                  uint64_t AllocateUnpacker,
                                  uint64_t FreeUnpacker) noexcept {
  if (GuestVersion == 0) {
    return ResultWithMessage(Z_VERSION_ERROR, InflateMessagePreserve);
  }

  Bytef GuestVersionFirstByte {};
  if (!FEXWasmReadThunkArguments(&GuestVersionFirstByte, GuestVersion, sizeof(GuestVersionFirstByte))) {
    return ResultWithMessage(Z_VERSION_ERROR, InflateMessagePreserve);
  }
  if (GuestVersionFirstByte != static_cast<Bytef>(ZLIB_VERSION[0]) ||
      StreamSize != static_cast<int>(sizeof(GuestZStream64))) {
    return ResultWithMessage(Z_VERSION_ERROR, InflateMessagePreserve);
  }
  if (GuestStream == 0) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  // Match zlib's visible initialization order: message and state are cleared
  // before allocator fields are inspected. When zalloc is NULL, zlib writes
  // its default allocator and clears opaque before inspecting zfree.
  const uint64_t NullPointer {};
  if (!WriteField(GuestStream, offsetof(GuestZStream64, Message), NullPointer)) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessageNull);
  }
  if (!WriteField(GuestStream, offsetof(GuestZStream64, State), NullPointer)) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessageNull);
  }

  const bool CanUseGuestAllocator = AllocateUnpacker != 0 && FreeUnpacker != 0;
  uint64_t GuestAllocate {};
  if (!ReadField(GuestStream, offsetof(GuestZStream64, Allocate), &GuestAllocate)) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessageNull);
  }
  const bool SetDefaultAllocate = GuestAllocate == 0;
  if (SetDefaultAllocate) {
    if (!WriteField(GuestStream, offsetof(GuestZStream64, Allocate), GuestDefaultAllocate)) {
      return ResultWithMessage(Z_STREAM_ERROR, InflateMessageNull);
    }
    if (!WriteField(GuestStream, offsetof(GuestZStream64, Opaque), NullPointer)) {
      return ResultWithMessage(Z_STREAM_ERROR, InflateMessageNull);
    }
    GuestAllocate = GuestDefaultAllocate;
  } else if (GuestAllocate != GuestDefaultAllocate && !CanUseGuestAllocator) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessageNull);
  }

  uint64_t GuestFree {};
  if (!ReadField(GuestStream, offsetof(GuestZStream64, Free), &GuestFree)) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessageNull);
  }
  if (GuestFree == 0) {
    if (!WriteField(GuestStream, offsetof(GuestZStream64, Free), GuestDefaultFree)) {
      return ResultWithMessage(Z_STREAM_ERROR, InflateMessageNull);
    }
    GuestFree = GuestDefaultFree;
  } else if (GuestFree != GuestDefaultFree && !CanUseGuestAllocator) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessageNull);
  }

  uint64_t Opaque {};
  const bool CustomAllocator = GuestAllocate != GuestDefaultAllocate || GuestFree != GuestDefaultFree;
  if (CustomAllocator && !SetDefaultAllocate &&
      !ReadField(GuestStream, offsetof(GuestZStream64, Opaque), &Opaque)) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessageNull);
  }

  SessionReference Session {AllocateSession(GuestStream, StreamFamily::Inflate)};
  if (!Session) {
    return ResultWithMessage(Z_MEM_ERROR, InflateMessageNull);
  }
  if (!InsertInitializingSession(Session.get())) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessageNull);
  }

  Session->Stream.next_in = Z_NULL;
  Session->Stream.avail_in = 0;
  Session->Stream.total_in = 0;
  Session->Stream.next_out = Z_NULL;
  Session->Stream.avail_out = 0;
  Session->Stream.total_out = 0;
  Session->Stream.msg = Z_NULL;
  Session->Stream.state = Z_NULL;
  Session->Stream.zalloc = Z_NULL;
  Session->Stream.zfree = Z_NULL;
  Session->Stream.opaque = Z_NULL;
  Session->Stream.data_type = Z_UNKNOWN;
  Session->Stream.adler = 0;
  Session->Stream.reserved = 0;
  if (!ConfigureGuestStreamAllocator(*Session, GuestAllocate, GuestFree, GuestDefaultAllocate, GuestDefaultFree,
                                     Opaque, AllocateUnpacker, FreeUnpacker)) {
    UnregisterSession(Session.get());
    return ResultWithMessage(Z_MEM_ERROR, InflateMessageNull);
  }

  const int Result = ::inflateInit2_(&Session->Stream, WindowBits, ZLIB_VERSION, static_cast<int>(sizeof(z_stream)));
  CaptureMessage(*Session);
  if (Result != Z_OK) {
    const uint32_t MessageID = Session->Message.ID;
    UnregisterSession(Session.get());
    return ResultWithMessage(Result, MessageID);
  }
  Session->Initialized = true;
  Session->ResetAdler = ResetAdlerForWindowBits(WindowBits);

  if (!AssignSessionToken(Session.get())) {
    Session->EndCalled = true;
    (void)::inflateEnd(&Session->Stream);
    UnregisterSession(Session.get());
    return ResultWithMessage(Z_MEM_ERROR, InflateMessageNull);
  }

  const uint64_t TotalOut = Session->Stream.total_out;
  const uint64_t TotalIn = Session->Stream.total_in;
  const uint64_t Adler = Session->Stream.adler;
  if (!WriteField(GuestStream, offsetof(GuestZStream64, TotalOut), TotalOut) ||
      !WriteField(GuestStream, offsetof(GuestZStream64, TotalIn), TotalIn) ||
      !WriteField(GuestStream, offsetof(GuestZStream64, Adler), Adler) ||
      !WriteField(GuestStream, offsetof(GuestZStream64, State), Session->Token)) {
    Session->EndCalled = true;
    (void)::inflateEnd(&Session->Stream);
    UnregisterSession(Session.get());
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessageNull);
  }
  if (!ActivateSession(Session.get())) {
    Session->EndCalled = true;
    (void)::inflateEnd(&Session->Stream);
    UnregisterSession(Session.get());
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessageNull);
  }
  return ResultWithMessage(Z_OK, Session->Message.ID);
}

FEXWASM_LIBZ_INTERNAL int InflateStreamInit2(uint64_t GuestStream, int WindowBits,
                                             uint64_t GuestVersion, int StreamSize) noexcept {
  return InflateResultStatus(InflateStreamInit2Result(GuestStream, WindowBits, GuestVersion,
                                                       StreamSize, InflateTestDefaultAllocate,
                                                       InflateTestDefaultFree));
}

void CopyInflateHeader(StreamSession& Destination, const StreamSession& Source) noexcept {
  Destination.InflateHeader = Source.InflateHeader;
  if (Destination.InflateHeader.GuestAddress != 0) {
    auto* State = reinterpret_cast<inflate_state*>(Destination.Stream.state);
    // inflateCopy retains the pointer, but each session needs its own staging
    // fields. Both registrations still write to the same guest object.
    State->head = &Destination.InflateHeader.Host;
  }
}

int InflateStreamGetHeader(uint64_t GuestStream, uint64_t GuestHeader) noexcept {
  SessionReference Session = AcquireInflateControlSession(GuestStream);
  if (!Session || GuestHeader == 0) {
    return Z_STREAM_ERROR;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->EndCalled || Session->Poisoned) {
    return Z_STREAM_ERROR;
  }
  auto* State = reinterpret_cast<inflate_state*>(Session->Stream.state);
  if (!State || State->mode != HEAD || !(State->wrap & 2)) {
    return Z_STREAM_ERROR;
  }
  auto& Header = Session->InflateHeader;
  auto* Previous = State->head;
  const int Result = ::inflateGetHeader(&Session->Stream, &Header.Host);
  if (Result == Z_OK) {
    if (!WriteField(GuestHeader, offsetof(gz_header, done), Header.Host.done)) {
      State->head = Previous;
      return Z_STREAM_ERROR;
    }
    Header.GuestAddress = GuestHeader;
    Header.ExtraLength = 0;
    Header.StringOffset = 0;
  }
  return Result;
}

uint64_t InflateStreamRunResult(uint64_t GuestStream, int Flush) noexcept {
  if (GuestStream == 0) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  uint64_t GuestAllocate {};
  uint64_t GuestFree {};
  uint64_t Token {};
  if (!ReadField(GuestStream, offsetof(GuestZStream64, Allocate), &GuestAllocate) || GuestAllocate == 0 ||
      !ReadField(GuestStream, offsetof(GuestZStream64, Free), &GuestFree) || GuestFree == 0 ||
      !ReadField(GuestStream, offsetof(GuestZStream64, State), &Token) || Token == 0) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  GuestZStream64 Guest {};
  if (!ReadStream(GuestStream, &Guest)) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  SessionReference Session = AcquireSession(GuestStream, Token, StreamFamily::Inflate);
  if (!Session) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  std::lock_guard SessionLock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->Poisoned) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  if (GuestAllocate != Session->GuestDefaultAllocate || GuestFree != Session->GuestDefaultFree) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  // Match inflate()'s pointer validation order before snapshotting either
  // buffer: next_out is checked first, then next_in when avail_in is nonzero.
  if (Guest.NextOut == 0 || (Guest.NextIn == 0 && Guest.AvailableIn != 0)) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  Bytef DummyInput {};
  Bytef DummyOutput {};
  OwnedBytes Input;
  OwnedBytes Output;
  OwnedBytes Aliased;
  const Bytef* LocalInput = Guest.NextIn == 0 ? Z_NULL : &DummyInput;
  Bytef* LocalOutput = &DummyOutput;
  const std::size_t InputSize = Guest.AvailableIn;
  const std::size_t OutputSize = Guest.AvailableOut;
  std::size_t OutputOffset {};

  if (Guest.AvailableIn != 0 && Guest.AvailableOut != 0 &&
      RangesOverlap(Guest.NextIn, Guest.AvailableIn, Guest.NextOut, Guest.AvailableOut)) {
    const uint64_t Start = std::min(Guest.NextIn, Guest.NextOut);
    const uint64_t InputOffset64 = Guest.NextIn - Start;
    const uint64_t OutputOffset64 = Guest.NextOut - Start;
    const uint64_t RegionSize64 = std::max(InputOffset64 + InputSize, OutputOffset64 + OutputSize);
    if (RegionSize64 > std::numeric_limits<std::size_t>::max()) {
      return ResultWithMessage(Z_MEM_ERROR, InflateMessagePreserve);
    }
    Aliased = AllocateBytes(static_cast<std::size_t>(RegionSize64));
    if (!Aliased) {
      return ResultWithMessage(Z_MEM_ERROR, InflateMessagePreserve);
    }
    std::memset(Aliased.get(), 0, static_cast<std::size_t>(RegionSize64));
    const std::size_t InputOffset = static_cast<std::size_t>(InputOffset64);
    OutputOffset = static_cast<std::size_t>(OutputOffset64);
    if (!FEXWasmReadThunkArguments(Aliased.get() + InputOffset, Guest.NextIn, InputSize)) {
      return ResultWithMessage(Z_DATA_ERROR, InflateMessagePreserve);
    }
    LocalInput = Aliased.get() + InputOffset;
    LocalOutput = Aliased.get() + OutputOffset;
  } else {
    if (Guest.AvailableIn != 0) {
      Input = AllocateBytes(InputSize);
      if (!Input) {
        return ResultWithMessage(Z_MEM_ERROR, InflateMessagePreserve);
      }
      if (!FEXWasmReadThunkArguments(Input.get(), Guest.NextIn, InputSize)) {
        return ResultWithMessage(Z_DATA_ERROR, InflateMessagePreserve);
      }
      LocalInput = Input.get();
    }
    if (Guest.AvailableOut != 0) {
      Output = AllocateBytes(OutputSize);
      if (!Output) {
        return ResultWithMessage(Z_MEM_ERROR, InflateMessagePreserve);
      }
      LocalOutput = Output.get();
    }
  }

  auto& Header = Session->InflateHeader;
  const auto* State = reinterpret_cast<const inflate_state*>(Session->Stream.state);
  const bool TrackHeader = Header.GuestAddress != 0 && State->mode >= HEAD && State->mode <= HCRC;
  InflateHeaderCursor HeaderBefore;
  OwnedBytes HeaderInputCopy;
  const Bytef* HeaderInput = LocalInput;
  if (TrackHeader) {
    HeaderBefore = {State->mode, State->bits, State->length};
    // If next_out shares the staged input buffer, native may overwrite bytes
    // we still need to deliver to the registered metadata buffers.
    if (Aliased) {
      HeaderInputCopy = AllocateBytes(InputSize);
      if (!HeaderInputCopy) {
        return ResultWithMessage(Z_MEM_ERROR, InflateMessagePreserve);
      }
      std::memcpy(HeaderInputCopy.get(), LocalInput, InputSize);
      HeaderInput = HeaderInputCopy.get();
    }
    PrepareInflateHeaderOutput(Header.Host);
  }

  Session->Stream.next_in = const_cast<Bytef*>(LocalInput);
  Session->Stream.avail_in = Guest.AvailableIn;
  Session->Stream.total_in = Guest.TotalIn;
  Session->Stream.next_out = LocalOutput;
  Session->Stream.avail_out = Guest.AvailableOut;
  Session->Stream.total_out = Guest.TotalOut;
  Session->Stream.data_type = Guest.DataType;
  Session->Stream.adler = Guest.Adler;
  Session->Stream.reserved = Guest.Reserved;

  const InflateMessageSnapshot MessageBefore = Session->Message;
  const int Result = ::inflate(&Session->Stream, Flush);
  Session->Stream.next_in = Z_NULL;
  Session->Stream.next_out = Z_NULL;
  CaptureMessage(*Session);
  const uint32_t MessageID = ChangedMessageID(MessageBefore, Session->Message);

  if (Session->Stream.avail_in > Guest.AvailableIn || Session->Stream.avail_out > Guest.AvailableOut) {
    Session->Poisoned = true;
    return ResultWithMessage(Z_STREAM_ERROR, MessageID);
  }
  const uint32_t Consumed = Guest.AvailableIn - Session->Stream.avail_in;
  const uint32_t Produced = Guest.AvailableOut - Session->Stream.avail_out;
  if (Consumed > UINT64_MAX - Guest.NextIn || Produced > UINT64_MAX - Guest.NextOut) {
    Session->Poisoned = true;
    return ResultWithMessage(Z_DATA_ERROR, MessageID);
  }
  const uint64_t NewNextIn = Guest.NextIn + Consumed;
  const uint64_t NewNextOut = Guest.NextOut + Produced;
  const Bytef* ProducedBytes = Guest.AvailableIn != 0 && Guest.AvailableOut != 0 &&
                               RangesOverlap(Guest.NextIn, Guest.AvailableIn, Guest.NextOut, Guest.AvailableOut)
    ? Aliased.get() + OutputOffset
    : Output.get();

  // Actual inflate work is not reversible. If any result publication faults,
  // the synchronous guest #PF wins and this session cannot be retried from
  // stale guest pointers/counters. inflateEnd remains available for cleanup.
  if (TrackHeader && !PublishInflateHeader(Header, HeaderBefore, State->flags,
                                           std::span<const Bytef> {HeaderInput, Consumed})) {
    Session->Poisoned = true;
    return ResultWithMessage(Z_DATA_ERROR, MessageID);
  }
  if (Produced != 0 && !FEXWasmWriteThunkResult(Guest.NextOut, ProducedBytes, Produced)) {
    Session->Poisoned = true;
    return ResultWithMessage(Z_DATA_ERROR, MessageID);
  }

  if (!WriteField(GuestStream, offsetof(GuestZStream64, NextOut), NewNextOut) ||
      !WriteField(GuestStream, offsetof(GuestZStream64, AvailableOut), Session->Stream.avail_out) ||
      !WriteField(GuestStream, offsetof(GuestZStream64, NextIn), NewNextIn) ||
      !WriteField(GuestStream, offsetof(GuestZStream64, AvailableIn), Session->Stream.avail_in) ||
      !WriteField(GuestStream, offsetof(GuestZStream64, TotalIn), Session->Stream.total_in) ||
      !WriteField(GuestStream, offsetof(GuestZStream64, TotalOut), Session->Stream.total_out) ||
      !WriteField(GuestStream, offsetof(GuestZStream64, Adler), Session->Stream.adler) ||
      !WriteField(GuestStream, offsetof(GuestZStream64, DataType), Session->Stream.data_type)) {
    Session->Poisoned = true;
    return ResultWithMessage(Z_DATA_ERROR, MessageID);
  }

  return ResultWithMessage(Result, MessageID);
}

FEXWASM_LIBZ_INTERNAL int InflateStreamRun(uint64_t GuestStream, int Flush) noexcept {
  return InflateResultStatus(InflateStreamRunResult(GuestStream, Flush));
}

uint64_t InflateStreamSyncResult(uint64_t GuestStream) noexcept {
  SessionReference Session = AcquireInflateControlSession(GuestStream);
  if (!Session) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->EndCalled || Session->Poisoned) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  GuestZStream64 Guest {};
  if (!ReadStream(GuestStream, &Guest) || (Guest.AvailableIn != 0 && Guest.NextIn == 0)) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  constexpr uInt ChunkSize = 16 * 1024;
  std::array<Bytef, ChunkSize> Input;
  auto& Stream = Session->Stream;
  Stream.total_in = Guest.TotalIn;
  Stream.total_out = Guest.TotalOut;
  Stream.adler = Guest.Adler;
  uInt Consumed = 0;
  int Result;
  do {
    const uInt Offered = std::min(Guest.AvailableIn - Consumed, ChunkSize);
    if (Offered != 0) {
      uint64_t Address {};
      if (!AddOffset(Guest.NextIn, Consumed, &Address) ||
          !FEXWasmReadThunkArguments(Input.data(), Address, Offered)) {
        // An earlier chunk may already have advanced the marker search.
        Session->Poisoned = Consumed != 0;
        return ResultWithMessage(Z_DATA_ERROR, InflateMessagePreserve);
      }
    }

    Stream.next_in = Input.data();
    Stream.avail_in = Offered;
    Result = ::inflateSync(&Stream);
    Stream.next_in = Z_NULL;
    if (Stream.avail_in > Offered) {
      Session->Poisoned = true;
      return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
    }
    const uInt Used = Offered - Stream.avail_in;
    Consumed += Used;
    if (Result != Z_DATA_ERROR || Used != Offered) {
      break;
    }
    // zlib keeps the partially matched marker in its own state.
  } while (Consumed < Guest.AvailableIn);

  const bool Recovered = Result == Z_OK;
  const uint32_t MessageID = Recovered ? InflateMessageNull : InflateMessagePreserve;
  Stream.avail_in = Guest.AvailableIn - Consumed;
  if (Recovered) {
    Session->InflateHeader = {};
    CaptureMessage(*Session);
    const auto* State = reinterpret_cast<const inflate_state*>(Stream.state);
    Session->ResetAdler = State->wrap != 0;
  }

  uint64_t NextIn {};
  if ((Consumed != 0 &&
       (!AddOffset(Guest.NextIn, Consumed, &NextIn) ||
        !WriteField(GuestStream, offsetof(GuestZStream64, NextIn), NextIn) ||
        !WriteField(GuestStream, offsetof(GuestZStream64, AvailableIn), Stream.avail_in) ||
        !WriteField(GuestStream, offsetof(GuestZStream64, TotalIn), Stream.total_in))) ||
      (Recovered && Session->ResetAdler &&
       !WriteField(GuestStream, offsetof(GuestZStream64, Adler), Stream.adler))) {
    Session->Poisoned = true;
    return ResultWithMessage(Z_DATA_ERROR, MessageID);
  }
  return ResultWithMessage(Result, MessageID);
}

int InflateStreamSyncPointResult(uint64_t GuestStream) noexcept {
  return WithInflateControlSession(GuestStream, Z_STREAM_ERROR,
                                   [](z_stream& Stream) { return ::inflateSyncPoint(&Stream); });
}

int InflateStreamPrimeResult(uint64_t GuestStream, int Bits, int Value) noexcept {
  return WithInflateControlSession(GuestStream, Z_STREAM_ERROR,
                                   [=](z_stream& Stream) { return ::inflatePrime(&Stream, Bits, Value); });
}

int InflateStreamValidate(uint64_t GuestStream, int Check) noexcept {
  return WithInflateControlSession(GuestStream, Z_STREAM_ERROR,
                                   [Check](z_stream& Stream) { return ::inflateValidate(&Stream, Check); });
}

int InflateStreamUndermine(uint64_t GuestStream, int Subvert) noexcept {
  return WithInflateControlSession(GuestStream, Z_STREAM_ERROR,
                                   [Subvert](z_stream& Stream) { return ::inflateUndermine(&Stream, Subvert); });
}

uint64_t InflateStreamCodesUsed(uint64_t GuestStream) noexcept {
  return WithInflateControlSession(GuestStream, std::numeric_limits<uint64_t>::max(),
                                   [](z_stream& Stream) {
    return static_cast<uint64_t>(::inflateCodesUsed(&Stream));
  });
}

int64_t InflateStreamMarkResult(uint64_t GuestStream) noexcept {
  constexpr int64_t InvalidMark = -(INT64_C(1) << 16);
  return WithInflateControlSession(GuestStream, InvalidMark,
                                   [](z_stream& Stream) { return static_cast<int64_t>(::inflateMark(&Stream)); });
}

uint64_t InflateStreamEndResult(uint64_t GuestStream) noexcept {
  if (GuestStream == 0) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  uint64_t GuestAllocate {};
  uint64_t GuestFree {};
  uint64_t Token {};
  if (!ReadField(GuestStream, offsetof(GuestZStream64, Allocate), &GuestAllocate) || GuestAllocate == 0 ||
      !ReadField(GuestStream, offsetof(GuestZStream64, Free), &GuestFree) || GuestFree == 0 ||
      !ReadField(GuestStream, offsetof(GuestZStream64, State), &Token) || Token == 0) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  SessionReference Session = AcquireSession(GuestStream, Token, StreamFamily::Inflate);
  if (!Session) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  std::lock_guard SessionLock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->EndCalled) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  if (GuestAllocate != Session->GuestDefaultAllocate || GuestFree != Session->GuestDefaultFree) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  Session->EndCalled = true;
  const int Result = ::inflateEnd(&Session->Stream);
  if (Result != Z_OK) {
    Session->Ended = true;
    Session->Active = false;
    UnregisterSession(Session.get());
    return ResultWithMessage(Result, InflateMessagePreserve);
  }

  Session->Ended = true;
  Session->Active = false;
  const uint64_t NullState {};
  const bool StateWriteSucceeded = WriteField(GuestStream, offsetof(GuestZStream64, State), NullState);
  UnregisterSession(Session.get());
  if (!StateWriteSucceeded) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  return ResultWithMessage(Z_OK, InflateMessagePreserve);
}

FEXWASM_LIBZ_INTERNAL int InflateStreamEnd(uint64_t GuestStream) noexcept {
  return InflateResultStatus(InflateStreamEndResult(GuestStream));
}

enum class InflateResetMode {
  Reset,
  ResetWindowBits,
  KeepWindow,
};

static uint64_t ResetInflateStreamResult(uint64_t GuestStream, InflateResetMode Mode, int WindowBits) noexcept {
  if (GuestStream == 0) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  uint64_t GuestAllocate {};
  uint64_t GuestFree {};
  uint64_t Token {};
  if (!ReadField(GuestStream, offsetof(GuestZStream64, Allocate), &GuestAllocate) || GuestAllocate == 0 ||
      !ReadField(GuestStream, offsetof(GuestZStream64, Free), &GuestFree) || GuestFree == 0 ||
      !ReadField(GuestStream, offsetof(GuestZStream64, State), &Token) || Token == 0) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  SessionReference Session = AcquireSession(GuestStream, Token, StreamFamily::Inflate);
  if (!Session) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  std::lock_guard SessionLock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->EndCalled) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  if (GuestAllocate != Session->GuestDefaultAllocate || GuestFree != Session->GuestDefaultFree) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  // Keep zlib's own state and allocator. In particular, inflateReset2() may
  // free a differently-sized window; ending and reinitializing would change
  // that allocation lifecycle and the existing stream handle.
  int Result {};
  switch (Mode) {
  case InflateResetMode::Reset:
    Result = ::inflateReset(&Session->Stream);
    break;
  case InflateResetMode::ResetWindowBits:
    Result = ::inflateReset2(&Session->Stream, WindowBits);
    break;
  case InflateResetMode::KeepWindow:
    Result = ::inflateResetKeep(&Session->Stream);
    break;
  }
  if (Result != Z_OK) {
    return ResultWithMessage(Result, InflateMessagePreserve);
  }

  Session->InflateHeader = {};
  if (Mode == InflateResetMode::ResetWindowBits) {
    Session->ResetAdler = ResetAdlerForWindowBits(WindowBits);
  }
  CaptureMessage(*Session);

  // inflateResetKeep assigns total_in = total_out = 0, clears msg, then
  // conditionally resets adler. The guest wrapper applies the msg ID only
  // after these owned scalar copies have succeeded.
  const uint64_t Zero {};
  if (!WriteField(GuestStream, offsetof(GuestZStream64, TotalOut), Zero) ||
      !WriteField(GuestStream, offsetof(GuestZStream64, TotalIn), Zero) ||
      (Session->ResetAdler &&
       !WriteField(GuestStream, offsetof(GuestZStream64, Adler), Session->Stream.adler))) {
    Session->Poisoned = true;
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessageNull);
  }

  Session->Poisoned = false;
  return ResultWithMessage(Result, InflateMessageNull);
}

uint64_t InflateStreamResetResult(uint64_t GuestStream) noexcept {
  return ResetInflateStreamResult(GuestStream, InflateResetMode::Reset, 0);
}

uint64_t InflateStreamReset2Result(uint64_t GuestStream, int WindowBits) noexcept {
  return ResetInflateStreamResult(GuestStream, InflateResetMode::ResetWindowBits, WindowBits);
}

uint64_t InflateStreamResetKeepResult(uint64_t GuestStream) noexcept {
  return ResetInflateStreamResult(GuestStream, InflateResetMode::KeepWindow, 0);
}

FEXWASM_LIBZ_INTERNAL int InflateStreamReset(uint64_t GuestStream) noexcept {
  return InflateResultStatus(InflateStreamResetResult(GuestStream));
}

FEXWASM_LIBZ_INTERNAL int InflateStreamReset2(uint64_t GuestStream, int WindowBits) noexcept {
  return InflateResultStatus(InflateStreamReset2Result(GuestStream, WindowBits));
}

uint64_t InflateStreamSetDictionaryResult(uint64_t GuestStream, uint64_t GuestDictionary,
                                          uint32_t DictionaryLength) noexcept {
  if (GuestStream == 0) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  uint64_t GuestAllocate {};
  uint64_t GuestFree {};
  uint64_t Token {};
  if (!ReadField(GuestStream, offsetof(GuestZStream64, Allocate), &GuestAllocate) || GuestAllocate == 0 ||
      !ReadField(GuestStream, offsetof(GuestZStream64, Free), &GuestFree) || GuestFree == 0 ||
      !ReadField(GuestStream, offsetof(GuestZStream64, State), &Token) || Token == 0) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  SessionReference Session = AcquireSession(GuestStream, Token, StreamFamily::Inflate);
  if (!Session) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  std::lock_guard SessionLock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->EndCalled || Session->Poisoned ||
      GuestAllocate != Session->GuestDefaultAllocate || GuestFree != Session->GuestDefaultFree ||
      Session->Stream.state == Z_NULL) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  auto* State = reinterpret_cast<inflate_state*>(Session->Stream.state);
  // inflateSetDictionary rejects a wrapped stream outside DICT before it
  // examines the caller's dictionary bytes.
  if (State->wrap != 0 && State->mode != DICT) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  const uint32_t RawWindowSize = State->wsize != 0
    ? State->wsize
    : (State->wbits <= MAX_WBITS
      ? static_cast<uint32_t>(1U << State->wbits)
      : static_cast<uint32_t>(InflateDictionaryWindowCapacity));
  const uint32_t WindowSize = std::min<uint32_t>(RawWindowSize, static_cast<uint32_t>(InflateDictionaryWindowCapacity));
  std::array<Bytef, InflateDictionaryWindowCapacity> Tail {};
  uint32_t TailLength {};
  uLong FullAdler = ::adler32(0L, Z_NULL, 0);
  const bool VerifyDictionary = State->mode == DICT;
  if (!ReadInflateDictionary(GuestDictionary, DictionaryLength, WindowSize,
                             VerifyDictionary, FullAdler, &Tail, &TailLength, &FullAdler)) {
    return ResultWithMessage(Z_DATA_ERROR, InflateMessagePreserve);
  }
  if (VerifyDictionary && FullAdler != State->check) {
    // zlib leaves DICT state untouched on a wrong dictionary, so the caller
    // can retry with the right bytes.
    return ResultWithMessage(Z_DATA_ERROR, InflateMessagePreserve);
  }

  Bytef EmptyDictionary {};
  Bytef* Dictionary = TailLength == 0 ? &EmptyDictionary : Tail.data();
  const uLong OriginalCheck = State->check;
  if (VerifyDictionary) {
    // The full id was checked above while reading bounded chunks. The real
    // entrypoint only needs the suffix it stores; present the suffix's id for
    // its own pinned validation, then restore the original stream check.
    State->check = InflateDictionaryAdler(Dictionary, TailLength);
  }
  const int Result = ::inflateSetDictionary(&Session->Stream, Dictionary, TailLength);
  if (VerifyDictionary) {
    State->check = OriginalCheck;
  }
  return ResultWithMessage(Result, InflateMessagePreserve);
}

FEXWASM_LIBZ_INTERNAL int InflateStreamSetDictionary(uint64_t GuestStream,
                                                       uint64_t GuestDictionary,
                                                       uint32_t DictionaryLength) noexcept {
  return InflateResultStatus(InflateStreamSetDictionaryResult(
    GuestStream, GuestDictionary, DictionaryLength));
}

uint64_t InflateStreamGetDictionaryResult(uint64_t GuestStream, uint64_t GuestDictionary,
                                          uint64_t GuestDictionaryLength) noexcept {
  if (GuestStream == 0) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  uint64_t GuestAllocate {};
  uint64_t GuestFree {};
  uint64_t Token {};
  if (!ReadField(GuestStream, offsetof(GuestZStream64, Allocate), &GuestAllocate) || GuestAllocate == 0 ||
      !ReadField(GuestStream, offsetof(GuestZStream64, Free), &GuestFree) || GuestFree == 0 ||
      !ReadField(GuestStream, offsetof(GuestZStream64, State), &Token) || Token == 0) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  SessionReference Session = AcquireSession(GuestStream, Token, StreamFamily::Inflate);
  if (!Session) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  std::lock_guard SessionLock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->EndCalled ||
      GuestAllocate != Session->GuestDefaultAllocate || GuestFree != Session->GuestDefaultFree ||
      Session->Stream.state == Z_NULL) {
    return ResultWithMessage(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  std::array<Bytef, InflateDictionaryWindowCapacity> Dictionary {};
  uInt DictionaryLength {};
  const int Result = ::inflateGetDictionary(&Session->Stream,
                                             GuestDictionary == 0 ? Z_NULL : Dictionary.data(),
                                             GuestDictionaryLength == 0 ? Z_NULL : &DictionaryLength);
  if (Result != Z_OK) {
    return ResultWithMessage(Result, InflateMessagePreserve);
  }
  if (GuestDictionary != 0 && DictionaryLength != 0 &&
      !FEXWasmWriteThunkResult(GuestDictionary, Dictionary.data(), DictionaryLength)) {
    return ResultWithMessage(Z_DATA_ERROR, InflateMessagePreserve);
  }
  if (GuestDictionaryLength != 0 &&
      !FEXWasmWriteThunkResult(GuestDictionaryLength, &DictionaryLength, sizeof(DictionaryLength))) {
    return ResultWithMessage(Z_DATA_ERROR, InflateMessagePreserve);
  }
  return ResultWithMessage(Result, InflateMessagePreserve);
}

FEXWASM_LIBZ_INTERNAL int InflateStreamGetDictionary(uint64_t GuestStream,
                                                       uint64_t GuestDictionary,
                                                       uint64_t GuestDictionaryLength) noexcept {
  return InflateResultStatus(InflateStreamGetDictionaryResult(
    GuestStream, GuestDictionary, GuestDictionaryLength));
}

bool GetInflateStreamMessage(uint64_t GuestStream, InflateMessageSnapshot* Message) noexcept {
  if (GuestStream == 0 || Message == nullptr) {
    return false;
  }
  uint64_t Token {};
  if (!ReadField(GuestStream, offsetof(GuestZStream64, State), &Token) || Token == 0) {
    return false;
  }
  SessionReference Session = AcquireSession(GuestStream, Token, StreamFamily::Inflate);
  if (!Session) {
    return false;
  }
  std::lock_guard SessionLock {Session->Mutex};
  if (!Session->Active || Session->Ended) {
    return false;
  }
  *Message = Session->Message;
  return true;
}

#undef FEXWASM_LIBZ_INTERNAL

} // namespace FEXWasm::LibZInternal
