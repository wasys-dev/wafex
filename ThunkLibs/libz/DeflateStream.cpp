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
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <zlib.h>

#include "zutil.h"
#include "deflate.h"
#undef Code

namespace FEXWasm::LibZInternal {
namespace {

using DeflateSession = StreamSession;

static_assert(sizeof(uInt) == sizeof(uint32_t));
static_assert(sizeof(uLong) == sizeof(uint64_t));
static_assert(sizeof(z_stream) == sizeof(GuestZStream64));

struct DeflateFreeBytes {
  void operator()(Bytef* Buffer) const noexcept {
    std::free(Buffer);
  }
};

using DeflateOwnedBytes = std::unique_ptr<Bytef, DeflateFreeBytes>;

DeflateOwnedBytes DeflateAllocateBytes(std::size_t Size) noexcept {
  if (Size == 0) {
    return {};
  }
  return DeflateOwnedBytes {static_cast<Bytef*>(std::malloc(Size))};
}

bool DeflateAddOffset(uint64_t Base, std::size_t Offset, uint64_t* Address) noexcept {
  if (Offset > std::numeric_limits<uint64_t>::max() - Base) {
    uint8_t Byte {};
    (void)FEXWasmReadThunkArguments(&Byte, std::numeric_limits<uint64_t>::max(), sizeof(Byte));
    return false;
  }
  *Address = Base + static_cast<uint64_t>(Offset);
  return true;
}

template<typename T>
bool DeflateReadField(uint64_t Base, std::size_t Offset, T* Value) noexcept {
  uint64_t Address {};
  return DeflateAddOffset(Base, Offset, &Address) &&
         FEXWasmReadThunkArguments(Value, Address, sizeof(*Value));
}

struct GuestGzipHeader64 {
  int32_t Text;
  uint64_t Time;
  int32_t XFlags;
  int32_t OS;
  uint64_t Extra;
  uint32_t ExtraLength;
  uint32_t ExtraMax;
  uint64_t Name;
  uint32_t NameMax;
  uint64_t Comment;
  uint32_t CommentMax;
  int32_t HeaderCRC;
  int32_t Done;
};

static_assert(sizeof(GuestGzipHeader64) == 80);
static_assert(offsetof(GuestGzipHeader64, Time) == 8);
static_assert(offsetof(GuestGzipHeader64, Extra) == 24);
static_assert(offsetof(GuestGzipHeader64, ExtraLength) == 32);
static_assert(offsetof(GuestGzipHeader64, Name) == 40);
static_assert(offsetof(GuestGzipHeader64, Comment) == 56);
static_assert(offsetof(GuestGzipHeader64, HeaderCRC) == 68);

int CopyDeflateHeaderString(uint64_t Address, Bytef*& Output) noexcept {
  if (Address == 0) {
    return Z_OK;
  }

  constexpr std::size_t MaxSize = 64 * 1024;
  std::size_t Capacity {};
  for (std::size_t Length = 0; Length < MaxSize; ++Length) {
    if (Length == Capacity) {
      Capacity = Capacity == 0 ? 64 : Capacity * 2;
      auto* Buffer = static_cast<Bytef*>(std::realloc(Output, Capacity));
      if (!Buffer) {
        return Z_MEM_ERROR;
      }
      Output = Buffer;
    }
    // Read through the NUL without requiring storage beyond it.
    if (!DeflateReadField(Address, Length, &Output[Length])) {
      return Z_STREAM_ERROR;
    }
    if (Output[Length] == 0) {
      return Z_OK;
    }
  }
  return Z_STREAM_ERROR;
}

int CopyDeflateHeader(uint64_t Address, gz_header& Output) noexcept {
  GuestGzipHeader64 Header {};
  if (!FEXWasmReadThunkArguments(&Header, Address, sizeof(Header))) {
    return Z_STREAM_ERROR;
  }
  Output.text = Header.Text;
  Output.time = Header.Time;
  Output.os = Header.OS;
  Output.hcrc = Header.HeaderCRC;
  if (Header.Extra != 0) {
    // Upstream emits only the low 16 bits, but deflateBound sees extra_len
    // unchanged. Preserve non-null extra even when the wire length is zero.
    Output.extra_len = Header.ExtraLength;
    const std::size_t WireLength = Header.ExtraLength & 0xffffU;
    Output.extra = static_cast<Bytef*>(std::malloc(std::max<std::size_t>(1, WireLength)));
    if (!Output.extra) {
      return Z_MEM_ERROR;
    }
    if (WireLength != 0 && !FEXWasmReadThunkArguments(Output.extra, Header.Extra, WireLength)) {
      return Z_STREAM_ERROR;
    }
  }
  const int NameStatus = CopyDeflateHeaderString(Header.Name, Output.name);
  return NameStatus == Z_OK ? CopyDeflateHeaderString(Header.Comment, Output.comment) : NameStatus;
}

template<typename T>
bool DeflateWriteField(uint64_t Base, std::size_t Offset, const T& Value) noexcept {
  uint64_t Address {};
  if (Offset > std::numeric_limits<uint64_t>::max() - Base) {
    uint8_t Byte {};
    (void)FEXWasmWriteThunkResult(std::numeric_limits<uint64_t>::max(), &Byte, sizeof(Byte));
    return false;
  }
  Address = Base + static_cast<uint64_t>(Offset);
  return FEXWasmWriteThunkResult(Address, &Value, sizeof(Value));
}

bool DeflateReadStream(uint64_t GuestAddress, GuestZStream64* Stream) noexcept {
  return FEXWasmReadThunkArguments(Stream, GuestAddress, sizeof(*Stream));
}

uint64_t DeflateResult(int Status, uint32_t MessageID) noexcept {
  return PackInflateResult(Status, MessageID);
}

void DeflateCaptureMessage(DeflateSession& Session) noexcept {
  Session.Message = {};
  if (Session.Stream.msg == Z_NULL) {
    return;
  }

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

bool DeflateSameMessage(const InflateMessageSnapshot& Left,
                        const InflateMessageSnapshot& Right) noexcept {
  return Left.ID == Right.ID && Left.Length == Right.Length &&
         Left.Truncated == Right.Truncated &&
         std::memcmp(Left.Text, Right.Text, sizeof(Left.Text)) == 0;
}

uint32_t DeflateChangedMessageID(const InflateMessageSnapshot& Before,
                                 const InflateMessageSnapshot& After) noexcept {
  return DeflateSameMessage(Before, After) ? InflateMessagePreserve : After.ID;
}

bool DeflateRangesOverlap(uint64_t LeftStart, uint32_t LeftSize,
                          uint64_t RightStart, uint32_t RightSize) noexcept {
  if (LeftSize == 0 || RightSize == 0) {
    return false;
  }
  return LeftStart <= RightStart
    ? RightStart - LeftStart < LeftSize
    : LeftStart - RightStart < RightSize;
}

bool DeflateParametersValid(int Level, int Method, int WindowBits,
                            int MemoryLevel, int Strategy) noexcept {
  int Wrap = 1;
#ifdef FASTEST
  if (Level != Z_NO_COMPRESSION) {
    Level = 1;
  }
#else
  if (Level == Z_DEFAULT_COMPRESSION) {
    Level = 6;
  }
#endif

  if (WindowBits < 0) {
    Wrap = 0;
    if (WindowBits < -15) {
      return false;
    }
    WindowBits = -WindowBits;
  }
#ifdef GZIP
  else if (WindowBits > 15) {
    Wrap = 2;
    WindowBits -= 16;
  }
#endif

  return MemoryLevel >= 1 && MemoryLevel <= MAX_MEM_LEVEL && Method == Z_DEFLATED &&
         WindowBits >= 8 && WindowBits <= 15 && Level >= 0 && Level <= 9 &&
         Strategy >= 0 && Strategy <= Z_FIXED && !(WindowBits == 8 && Wrap != 1);
}

bool NormalizeDeflateParameterLevel(int Level, int* NormalizedLevel) noexcept {
#ifdef FASTEST
  if (Level != Z_NO_COMPRESSION) {
    Level = 1;
  }
#else
  if (Level == Z_DEFAULT_COMPRESSION) {
    Level = 6;
  }
#endif
  *NormalizedLevel = Level;
  return Level >= 0 && Level <= 9;
}

unsigned DeflateParameterFunctionClass(int Level) noexcept {
#ifdef FASTEST
  return Level == Z_NO_COMPRESSION ? 0U : 1U;
#else
  if (Level == Z_NO_COMPRESSION) {
    return 0U;
  }
  return Level <= 3 ? 1U : 2U;
#endif
}

inline constexpr std::size_t DeflateDictionaryChunkCapacity = 4096;
inline constexpr std::size_t DeflateDictionaryWindowCapacity = 1U << MAX_WBITS;

bool ReadDeflateDictionary(uint64_t GuestAddress, uint32_t Length, uint32_t WindowSize,
                           bool CalculateAdler, uLong AdlerSeed,
                           std::array<Bytef, DeflateDictionaryWindowCapacity>* Tail,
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

  std::array<Bytef, DeflateDictionaryChunkCapacity> Chunk {};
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

} // namespace

#if defined(FEXWASM_LIBZ_LOCAL_STREAM_ENGINE)
#define FEXWASM_LIBZ_INTERNAL static
#elif defined(__GNUC__) || defined(__clang__)
#define FEXWASM_LIBZ_INTERNAL __attribute__((visibility("hidden")))
#else
#define FEXWASM_LIBZ_INTERNAL
#endif

uint64_t DeflateStreamInit2Result(uint64_t GuestStream, int Level, int Method,
                                  int WindowBits, int MemoryLevel, int Strategy,
                                  uint64_t GuestVersion, int StreamSize,
                                  uint64_t GuestDefaultAllocate,
                                  uint64_t GuestDefaultFree,
                                  uint64_t AllocateUnpacker,
                                  uint64_t FreeUnpacker) noexcept {
  if (GuestVersion == 0) {
    return DeflateResult(Z_VERSION_ERROR, InflateMessagePreserve);
  }

  Bytef GuestVersionFirstByte {};
  if (!FEXWasmReadThunkArguments(&GuestVersionFirstByte, GuestVersion, sizeof(GuestVersionFirstByte))) {
    return DeflateResult(Z_VERSION_ERROR, InflateMessagePreserve);
  }
  if (GuestVersionFirstByte != static_cast<Bytef>(ZLIB_VERSION[0]) ||
      StreamSize != static_cast<int>(sizeof(GuestZStream64))) {
    return DeflateResult(Z_VERSION_ERROR, InflateMessagePreserve);
  }
  if (GuestStream == 0) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  // deflateInit2_ clears msg before touching allocator fields. A NULL guest
  // allocator is replaced with the guest DSO's default callback and clears
  // opaque before zfree is examined.
  const uint64_t NullPointer {};
  if (!DeflateWriteField(GuestStream, offsetof(GuestZStream64, Message), NullPointer)) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessageNull);
  }

  const bool CanUseGuestAllocator = AllocateUnpacker != 0 && FreeUnpacker != 0;
  uint64_t GuestAllocate {};
  if (!DeflateReadField(GuestStream, offsetof(GuestZStream64, Allocate), &GuestAllocate)) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessageNull);
  }
  const bool SetDefaultAllocate = GuestAllocate == 0;
  if (SetDefaultAllocate) {
    if (!DeflateWriteField(GuestStream, offsetof(GuestZStream64, Allocate), GuestDefaultAllocate)) {
      return DeflateResult(Z_STREAM_ERROR, InflateMessageNull);
    }
    if (!DeflateWriteField(GuestStream, offsetof(GuestZStream64, Opaque), NullPointer)) {
      return DeflateResult(Z_STREAM_ERROR, InflateMessageNull);
    }
    GuestAllocate = GuestDefaultAllocate;
  } else if (GuestAllocate != GuestDefaultAllocate && !CanUseGuestAllocator) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessageNull);
  }

  uint64_t GuestFree {};
  if (!DeflateReadField(GuestStream, offsetof(GuestZStream64, Free), &GuestFree)) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessageNull);
  }
  if (GuestFree == 0) {
    if (!DeflateWriteField(GuestStream, offsetof(GuestZStream64, Free), GuestDefaultFree)) {
      return DeflateResult(Z_STREAM_ERROR, InflateMessageNull);
    }
    GuestFree = GuestDefaultFree;
  } else if (GuestFree != GuestDefaultFree && !CanUseGuestAllocator) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessageNull);
  }

  // zlib performs its argument checks after the visible allocator writes and
  // before allocating deflate state. Keep invalid configurations ahead of
  // session allocation so they retain Z_STREAM_ERROR priority.
  if (!DeflateParametersValid(Level, Method, WindowBits, MemoryLevel, Strategy)) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessageNull);
  }

  uint64_t Opaque {};
  const bool CustomAllocator = GuestAllocate != GuestDefaultAllocate || GuestFree != GuestDefaultFree;
  if (CustomAllocator && !SetDefaultAllocate &&
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, Opaque), &Opaque)) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessageNull);
  }

  SessionReference Session {AllocateSession(GuestStream, StreamFamily::Deflate)};
  if (!Session) {
    return DeflateResult(Z_MEM_ERROR, InflateMessageNull);
  }
  if (!InsertInitializingSession(Session.get())) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessageNull);
  }

  Session->Stream = {};
  if (!ConfigureGuestStreamAllocator(*Session, GuestAllocate, GuestFree, GuestDefaultAllocate, GuestDefaultFree,
                                     Opaque, AllocateUnpacker, FreeUnpacker)) {
    UnregisterSession(Session.get());
    return DeflateResult(Z_MEM_ERROR, InflateMessageNull);
  }

  const int Result = ::deflateInit2_(&Session->Stream, Level, Method, WindowBits,
                                     MemoryLevel, Strategy, ZLIB_VERSION,
                                     static_cast<int>(sizeof(z_stream)));
  DeflateCaptureMessage(*Session);
  if (Result != Z_OK) {
    const uint32_t MessageID = Session->Message.ID;
    UnregisterSession(Session.get());
    return DeflateResult(Result, MessageID);
  }
  Session->Initialized = true;

  if (!AssignSessionToken(Session.get())) {
    UnregisterSession(Session.get());
    return DeflateResult(Z_MEM_ERROR, InflateMessageNull);
  }

  const uint64_t TotalOut = Session->Stream.total_out;
  const uint64_t TotalIn = Session->Stream.total_in;
  const uint64_t Adler = Session->Stream.adler;
  const int32_t DataType = Session->Stream.data_type;
  if (!DeflateWriteField(GuestStream, offsetof(GuestZStream64, TotalOut), TotalOut) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, TotalIn), TotalIn) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, DataType), DataType) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, Adler), Adler) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, State), Session->Token)) {
    UnregisterSession(Session.get());
    return DeflateResult(Z_STREAM_ERROR, InflateMessageNull);
  }
  if (!ActivateSession(Session.get())) {
    UnregisterSession(Session.get());
    return DeflateResult(Z_STREAM_ERROR, InflateMessageNull);
  }
  return DeflateResult(Z_OK, Session->Message.ID);
}

FEXWASM_LIBZ_INTERNAL int DeflateStreamInit2(uint64_t GuestStream, int Level, int Method,
                                             int WindowBits, int MemoryLevel, int Strategy,
                                             uint64_t GuestVersion, int StreamSize) noexcept {
  return InflateResultStatus(DeflateStreamInit2Result(
    GuestStream, Level, Method, WindowBits, MemoryLevel, Strategy, GuestVersion,
    StreamSize, InflateTestDefaultAllocate, InflateTestDefaultFree));
}

uint64_t DeflateStreamParamsResult(uint64_t GuestStream, int Level, int Strategy) noexcept {
  if (GuestStream == 0) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  uint64_t GuestAllocate {};
  uint64_t GuestFree {};
  uint64_t Token {};
  if (!DeflateReadField(GuestStream, offsetof(GuestZStream64, Allocate), &GuestAllocate) ||
      GuestAllocate == 0 ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, Free), &GuestFree) ||
      GuestFree == 0 ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, State), &Token) || Token == 0) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  GuestZStream64 Guest {};
  if (!DeflateReadStream(GuestStream, &Guest)) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  SessionReference Session = AcquireSession(GuestStream, Token, StreamFamily::Deflate);
  if (!Session) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  std::lock_guard SessionLock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->Poisoned || Session->EndCalled ||
      Session->Stream.state == Z_NULL ||
      GuestAllocate != Session->GuestDefaultAllocate || GuestFree != Session->GuestDefaultFree) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  // Match zlib's argument normalization and validation before touching the
  // nested guest input or output ranges. The pinned implementation accepts
  // every nonzero level as 1 in FASTEST builds, and maps the default to 6
  // otherwise.
  int NormalizedLevel {};
  if (!NormalizeDeflateParameterLevel(Level, &NormalizedLevel) ||
      Strategy < 0 || Strategy > Z_FIXED) {
    Session->Stream.next_in = Z_NULL;
    Session->Stream.next_out = Z_NULL;
    Session->Stream.avail_in = 0;
    Session->Stream.avail_out = 0;
    const InflateMessageSnapshot MessageBefore = Session->Message;
    const int Result = ::deflateParams(&Session->Stream, Level, Strategy);
    DeflateCaptureMessage(*Session);
    return DeflateResult(Result, DeflateChangedMessageID(MessageBefore, Session->Message));
  }

  auto* State = reinterpret_cast<deflate_state*>(Session->Stream.state);
  const bool NeedsFlush =
    (Strategy != State->strategy ||
     DeflateParameterFunctionClass(NormalizedLevel) !=
       DeflateParameterFunctionClass(State->level)) &&
    State->last_flush != -2;

  if (!NeedsFlush) {
    // In this zlib case the parameters change without calling deflate(), so
    // the guest's next_in/next_out ranges must remain untouched.
    Session->Stream.next_in = Z_NULL;
    Session->Stream.next_out = Z_NULL;
    Session->Stream.avail_in = 0;
    Session->Stream.avail_out = 0;
    const InflateMessageSnapshot MessageBefore = Session->Message;
    const int Result = ::deflateParams(&Session->Stream, Level, Strategy);
    DeflateCaptureMessage(*Session);
    return DeflateResult(Result, DeflateChangedMessageID(MessageBefore, Session->Message));
  }

  // deflate() rejects these conditions before reading input or writing output.
  // Keep that check order without probing either guest buffer: even a non-NULL
  // but inaccessible guest address is irrelevant when zlib will return here.
  if (Guest.NextOut == 0 ||
      (Guest.AvailableIn != 0 && Guest.NextIn == 0) ||
      State->status == FINISH_STATE || Guest.AvailableOut == 0) {
    Bytef DummyInput {};
    Bytef DummyOutput {};
    Session->Stream.next_in = Guest.NextIn == 0 ? Z_NULL : &DummyInput;
    Session->Stream.avail_in = Guest.AvailableIn;
    Session->Stream.next_out = Guest.NextOut == 0 ? Z_NULL : &DummyOutput;
    Session->Stream.avail_out = Guest.AvailableOut;
    const InflateMessageSnapshot MessageBefore = Session->Message;
    const int Result = ::deflateParams(&Session->Stream, Level, Strategy);
    DeflateCaptureMessage(*Session);
    const uint32_t MessageID = DeflateChangedMessageID(MessageBefore, Session->Message);
    Session->Stream.next_in = Z_NULL;
    Session->Stream.next_out = Z_NULL;
    return DeflateResult(Result, MessageID);
  }

  Session->Stream.total_in = Guest.TotalIn;
  Session->Stream.total_out = Guest.TotalOut;
  Session->Stream.data_type = Guest.DataType;
  Session->Stream.adler = Guest.Adler;
  Session->Stream.reserved = Guest.Reserved;

  const std::size_t InputSize = Guest.AvailableIn;
  const std::size_t OutputSize = Guest.AvailableOut;
  DeflateOwnedBytes Input;
  DeflateOwnedBytes Output;
  if (InputSize != 0) {
    Input = DeflateAllocateBytes(InputSize);
    if (!Input) {
      return DeflateResult(Z_MEM_ERROR, InflateMessagePreserve);
    }
    if (!FEXWasmReadThunkArguments(Input.get(), Guest.NextIn, InputSize)) {
      return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
    }
  }
  if (OutputSize != 0) {
    Output = DeflateAllocateBytes(OutputSize);
    if (!Output) {
      return DeflateResult(Z_MEM_ERROR, InflateMessagePreserve);
    }
  }

  Bytef DummyOutput {};
  Session->Stream.next_in = InputSize == 0 ? Z_NULL : Input.get();
  Session->Stream.avail_in = Guest.AvailableIn;
  Session->Stream.next_out = OutputSize == 0 ? &DummyOutput : Output.get();
  Session->Stream.avail_out = Guest.AvailableOut;

  const InflateMessageSnapshot MessageBefore = Session->Message;
  const int Result = ::deflateParams(&Session->Stream, Level, Strategy);
  DeflateCaptureMessage(*Session);
  const uint32_t MessageID = DeflateChangedMessageID(MessageBefore, Session->Message);

  if (Session->Stream.avail_in > Guest.AvailableIn ||
      Session->Stream.avail_out > Guest.AvailableOut) {
    Session->Stream.next_in = Z_NULL;
    Session->Stream.next_out = Z_NULL;
    Session->Poisoned = true;
    return DeflateResult(Z_STREAM_ERROR, MessageID);
  }
  const uint32_t Consumed = Guest.AvailableIn - Session->Stream.avail_in;
  const uint32_t Produced = Guest.AvailableOut - Session->Stream.avail_out;

  // Deflate may have emitted output or consumed input even when Params returns
  // Z_BUF_ERROR. Publish that progress before the caller retries with more
  // output space; if publication faults, the host stream cannot be replayed.
  Session->Stream.next_in = Z_NULL;
  Session->Stream.next_out = Z_NULL;
  if (Produced != 0 && !FEXWasmWriteThunkResult(Guest.NextOut, Output.get(), Produced)) {
    Session->Poisoned = true;
    return DeflateResult(Z_DATA_ERROR, MessageID);
  }
  if (Consumed > std::numeric_limits<uint64_t>::max() - Guest.NextIn ||
      Produced > std::numeric_limits<uint64_t>::max() - Guest.NextOut) {
    Session->Poisoned = true;
    return DeflateResult(Z_DATA_ERROR, MessageID);
  }
  const uint64_t NewNextIn = Guest.NextIn + Consumed;
  const uint64_t NewNextOut = Guest.NextOut + Produced;
  if (!DeflateWriteField(GuestStream, offsetof(GuestZStream64, NextOut), NewNextOut) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, AvailableOut), Session->Stream.avail_out) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, NextIn), NewNextIn) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, AvailableIn), Session->Stream.avail_in) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, TotalIn), Session->Stream.total_in) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, TotalOut), Session->Stream.total_out) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, DataType), Session->Stream.data_type) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, Adler), Session->Stream.adler)) {
    Session->Poisoned = true;
    return DeflateResult(Z_DATA_ERROR, MessageID);
  }
  return DeflateResult(Result, MessageID);
}

uint64_t DeflateStreamBound(uint64_t GuestStream, uint64_t SourceLength) noexcept {
  // zlib 1.3.1 deliberately accepts NULL (and invalid) streams and returns a
  // conservative bound. Preserve that behavior without treating a guest
  // address as a host z_stream pointer.
  if (GuestStream == 0) {
    return ::deflateBound(Z_NULL, SourceLength);
  }

  uint64_t GuestAllocate {};
  uint64_t GuestFree {};
  uint64_t Token {};
  if (!DeflateReadField(GuestStream, offsetof(GuestZStream64, Allocate), &GuestAllocate) ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, Free), &GuestFree) ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, State), &Token)) {
    return 0;
  }
  if (GuestAllocate == 0 || GuestFree == 0 || Token == 0) {
    return ::deflateBound(Z_NULL, SourceLength);
  }

  SessionReference Session = AcquireSession(GuestStream, Token, StreamFamily::Deflate);
  if (!Session) {
    return ::deflateBound(Z_NULL, SourceLength);
  }

  std::lock_guard SessionLock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->EndCalled ||
      GuestAllocate != Session->GuestDefaultAllocate || GuestFree != Session->GuestDefaultFree) {
    return ::deflateBound(Z_NULL, SourceLength);
  }
  return ::deflateBound(&Session->Stream, SourceLength);
}

template<typename Operation>
static int WithDeflateControlSession(uint64_t GuestStream, Operation Run) noexcept {
  if (GuestStream == 0) {
    return Z_STREAM_ERROR;
  }

  uint64_t GuestAllocate {};
  uint64_t GuestFree {};
  uint64_t Token {};
  if (!DeflateReadField(GuestStream, offsetof(GuestZStream64, Allocate), &GuestAllocate) ||
      GuestAllocate == 0 ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, Free), &GuestFree) ||
      GuestFree == 0 ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, State), &Token) ||
      Token == 0) {
    return Z_STREAM_ERROR;
  }
  SessionReference Session = AcquireSession(GuestStream, Token, StreamFamily::Deflate);
  if (!Session) {
    return Z_STREAM_ERROR;
  }

  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->EndCalled || Session->Poisoned ||
      Session->Stream.state == Z_NULL ||
      GuestAllocate != Session->GuestDefaultAllocate || GuestFree != Session->GuestDefaultFree) {
    return Z_STREAM_ERROR;
  }
  return Run(*Session);
}

int DeflateStreamTune(uint64_t GuestStream, int GoodLength, int MaxLazy,
                      int NiceLength, int MaxChain) noexcept {
  return WithDeflateControlSession(GuestStream, [=](DeflateSession& Session) {
    return ::deflateTune(&Session.Stream, GoodLength, MaxLazy, NiceLength, MaxChain);
  });
}

int DeflateStreamPrime(uint64_t GuestStream, int Bits, int Value) noexcept {
  return WithDeflateControlSession(GuestStream, [=](DeflateSession& Session) {
    return ::deflatePrime(&Session.Stream, Bits, Value);
  });
}

int DeflateStreamSetHeader(uint64_t GuestStream, uint64_t GuestHeader) noexcept {
  return WithDeflateControlSession(GuestStream, [=](DeflateSession& Session) {
    const auto* State = reinterpret_cast<const deflate_state*>(Session.Stream.state);
    if (!State || State->wrap != 2) {
      return Z_STREAM_ERROR;
    }
    // Replacing storage during header emission would reuse the old gzindex
    // with a different buffer. The public contract permits setting headers
    // before the first deflate call, including after deflateReset.
    if (State->status == EXTRA_STATE || State->status == NAME_STATE ||
        State->status == COMMENT_STATE || State->status == HCRC_STATE) {
      return Z_STREAM_ERROR;
    }

    // Snapshot the caller's bytes once. The guest must keep the supplied
    // header and its payload unchanged while zlib can consume it. Native
    // Both deflate resets retain gzhead, as does a successfully copied stream.
    DeflateHeaderReference Header;
    if (GuestHeader != 0) {
      Header.reset(OwnedDeflateHeader::Create());
      if (!Header) {
        return Z_MEM_ERROR;
      }
      const int Copied = CopyDeflateHeader(GuestHeader, Header->Value);
      if (Copied != Z_OK) {
        return Copied;
      }
    }
    const int Result = ::deflateSetHeader(&Session.Stream, Header ? &Header->Value : nullptr);
    if (Result == Z_OK) {
      Session.DeflateHeader = std::move(Header);
    }
    return Result;
  });
}

int DeflateStreamPending(uint64_t GuestStream, uint64_t GuestPending,
                         uint64_t GuestBits) noexcept {
  static_assert(sizeof(unsigned) == sizeof(uint32_t));
  static_assert(sizeof(int) == sizeof(int32_t));

  if (GuestStream == 0) {
    return Z_STREAM_ERROR;
  }

  uint64_t GuestAllocate {};
  uint64_t GuestFree {};
  uint64_t Token {};
  // Preserve deflateStateCheck's stream-field order: allocator, free callback,
  // then state. No output pointer is touched unless the stream validates.
  if (!DeflateReadField(GuestStream, offsetof(GuestZStream64, Allocate), &GuestAllocate) ||
      GuestAllocate == 0 ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, Free), &GuestFree) ||
      GuestFree == 0 ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, State), &Token) ||
      Token == 0) {
    return Z_STREAM_ERROR;
  }

  SessionReference Session = AcquireSession(GuestStream, Token, StreamFamily::Deflate);
  if (!Session) {
    return Z_STREAM_ERROR;
  }

  std::lock_guard SessionLock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->EndCalled ||
      GuestAllocate != Session->GuestDefaultAllocate ||
      GuestFree != Session->GuestDefaultFree) {
    return Z_STREAM_ERROR;
  }

  unsigned Pending {};
  int Bits {};
  const int Result = ::deflatePending(&Session->Stream,
                                      GuestPending == 0 ? Z_NULL : &Pending,
                                      GuestBits == 0 ? Z_NULL : &Bits);
  if (Result != Z_OK) {
    return Result;
  }

  // The upstream routine writes pending before bits. Keep that order and stop
  // immediately on a guest fault so an invalid bits pointer cannot undo the
  // already-visible pending value.
  if (GuestPending != 0 && !FEXWasmWriteThunkResult(GuestPending, &Pending, sizeof(Pending))) {
    return Z_STREAM_ERROR;
  }
  if (GuestBits != 0 && !FEXWasmWriteThunkResult(GuestBits, &Bits, sizeof(Bits))) {
    return Z_STREAM_ERROR;
  }
  return Result;
}

uint64_t DeflateStreamRunResult(uint64_t GuestStream, int Flush) noexcept {
  if (GuestStream == 0) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  uint64_t GuestAllocate {};
  uint64_t GuestFree {};
  uint64_t Token {};
  if (!DeflateReadField(GuestStream, offsetof(GuestZStream64, Allocate), &GuestAllocate) || GuestAllocate == 0 ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, Free), &GuestFree) || GuestFree == 0 ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, State), &Token) || Token == 0) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  GuestZStream64 Guest {};
  if (!DeflateReadStream(GuestStream, &Guest)) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  SessionReference Session = AcquireSession(GuestStream, Token, StreamFamily::Deflate);
  if (!Session) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  std::lock_guard SessionLock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->Poisoned || Session->EndCalled ||
      Session->Stream.state == Z_NULL ||
      GuestAllocate != Session->GuestDefaultAllocate || GuestFree != Session->GuestDefaultFree) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  if (Flush < Z_NO_FLUSH || Flush > Z_BLOCK) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  Session->Stream.total_in = Guest.TotalIn;
  Session->Stream.total_out = Guest.TotalOut;
  Session->Stream.data_type = Guest.DataType;
  Session->Stream.adler = Guest.Adler;
  Session->Stream.reserved = Guest.Reserved;

  Bytef DummyInput {};
  Bytef DummyOutput {};
  if (Guest.NextOut == 0 || (Guest.AvailableIn != 0 && Guest.NextIn == 0) ||
      Guest.AvailableOut == 0) {
    Session->Stream.next_in = Guest.NextIn == 0 ? Z_NULL : &DummyInput;
    Session->Stream.avail_in = Guest.AvailableIn;
    Session->Stream.next_out = Guest.NextOut == 0 ? Z_NULL : &DummyOutput;
    Session->Stream.avail_out = Guest.AvailableOut;
    const InflateMessageSnapshot MessageBefore = Session->Message;
    const int Result = ::deflate(&Session->Stream, Flush);
    DeflateCaptureMessage(*Session);
    const uint32_t MessageID = DeflateChangedMessageID(MessageBefore, Session->Message);
    Session->Stream.next_in = Z_NULL;
    Session->Stream.next_out = Z_NULL;
    return DeflateResult(Result, MessageID);
  }

  const std::size_t InputSize = Guest.AvailableIn;
  const std::size_t OutputSize = Guest.AvailableOut;
  std::size_t OutputOffset {};
  const Bytef* LocalInput = Guest.NextIn == 0 ? Z_NULL : &DummyInput;
  Bytef* LocalOutput = &DummyOutput;
  DeflateOwnedBytes Input;
  DeflateOwnedBytes Output;
  DeflateOwnedBytes Aliased;

  const bool AliasedGuestRanges = DeflateRangesOverlap(
    Guest.NextIn, Guest.AvailableIn, Guest.NextOut, Guest.AvailableOut);
  if (AliasedGuestRanges) {
    const uint64_t Start = std::min(Guest.NextIn, Guest.NextOut);
    const uint64_t InputOffset64 = Guest.NextIn - Start;
    const uint64_t OutputOffset64 = Guest.NextOut - Start;
    const uint64_t RegionSize64 = std::max(InputOffset64 + InputSize, OutputOffset64 + OutputSize);
    if (RegionSize64 > std::numeric_limits<std::size_t>::max()) {
      return DeflateResult(Z_MEM_ERROR, InflateMessagePreserve);
    }
    Aliased = DeflateAllocateBytes(static_cast<std::size_t>(RegionSize64));
    if (!Aliased) {
      return DeflateResult(Z_MEM_ERROR, InflateMessagePreserve);
    }
    std::memset(Aliased.get(), 0, static_cast<std::size_t>(RegionSize64));
    const std::size_t InputOffset = static_cast<std::size_t>(InputOffset64);
    OutputOffset = static_cast<std::size_t>(OutputOffset64);
    if (InputSize != 0 && !FEXWasmReadThunkArguments(Aliased.get() + InputOffset, Guest.NextIn, InputSize)) {
      return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
    }
    LocalInput = Aliased.get() + InputOffset;
    LocalOutput = Aliased.get() + OutputOffset;
  } else {
    if (InputSize != 0) {
      Input = DeflateAllocateBytes(InputSize);
      if (!Input) {
        return DeflateResult(Z_MEM_ERROR, InflateMessagePreserve);
      }
      if (!FEXWasmReadThunkArguments(Input.get(), Guest.NextIn, InputSize)) {
        return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
      }
      LocalInput = Input.get();
    }
    Output = DeflateAllocateBytes(OutputSize);
    if (!Output) {
      return DeflateResult(Z_MEM_ERROR, InflateMessagePreserve);
    }
    LocalOutput = Output.get();
  }

  Session->Stream.next_in = const_cast<Bytef*>(LocalInput);
  Session->Stream.avail_in = Guest.AvailableIn;
  Session->Stream.next_out = LocalOutput;
  Session->Stream.avail_out = Guest.AvailableOut;
  const InflateMessageSnapshot MessageBefore = Session->Message;
  const int Result = ::deflate(&Session->Stream, Flush);
  DeflateCaptureMessage(*Session);
  const uint32_t MessageID = DeflateChangedMessageID(MessageBefore, Session->Message);

  if (Session->Stream.avail_in > Guest.AvailableIn || Session->Stream.avail_out > Guest.AvailableOut) {
    Session->Stream.next_in = Z_NULL;
    Session->Stream.next_out = Z_NULL;
    Session->Poisoned = true;
    return DeflateResult(Z_STREAM_ERROR, MessageID);
  }
  const uint32_t Consumed = Guest.AvailableIn - Session->Stream.avail_in;
  const uint32_t Produced = Guest.AvailableOut - Session->Stream.avail_out;
  const Bytef* ProducedBytes = AliasedGuestRanges ? Aliased.get() + OutputOffset : Output.get();

  // The actual zlib operation has advanced even if a later guest copy faults.
  // In that case mark the session unusable until deflateReset or deflateEnd.
  Session->Stream.next_in = Z_NULL;
  Session->Stream.next_out = Z_NULL;
  if (Produced != 0 && !FEXWasmWriteThunkResult(Guest.NextOut, ProducedBytes, Produced)) {
    Session->Poisoned = true;
    return DeflateResult(Z_DATA_ERROR, MessageID);
  }
  if (Consumed > std::numeric_limits<uint64_t>::max() - Guest.NextIn ||
      Produced > std::numeric_limits<uint64_t>::max() - Guest.NextOut) {
    // A successful input snapshot or output publication should make these
    // additions representable. Keep this defensive check without wrapping a
    // guest cursor if a copy provider ever accepts a crossing range.
    Session->Poisoned = true;
    return DeflateResult(Z_DATA_ERROR, MessageID);
  }
  const uint64_t NewNextIn = Guest.NextIn + Consumed;
  const uint64_t NewNextOut = Guest.NextOut + Produced;

  if (!DeflateWriteField(GuestStream, offsetof(GuestZStream64, NextOut), NewNextOut) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, AvailableOut), Session->Stream.avail_out) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, NextIn), NewNextIn) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, AvailableIn), Session->Stream.avail_in) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, TotalIn), Session->Stream.total_in) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, TotalOut), Session->Stream.total_out) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, DataType), Session->Stream.data_type) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, Adler), Session->Stream.adler)) {
    Session->Poisoned = true;
    return DeflateResult(Z_DATA_ERROR, MessageID);
  }
  return DeflateResult(Result, MessageID);
}

FEXWASM_LIBZ_INTERNAL int DeflateStreamRun(uint64_t GuestStream, int Flush) noexcept {
  return InflateResultStatus(DeflateStreamRunResult(GuestStream, Flush));
}

uint64_t DeflateStreamEndResult(uint64_t GuestStream) noexcept {
  if (GuestStream == 0) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  uint64_t GuestAllocate {};
  uint64_t GuestFree {};
  uint64_t Token {};
  if (!DeflateReadField(GuestStream, offsetof(GuestZStream64, Allocate), &GuestAllocate) || GuestAllocate == 0 ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, Free), &GuestFree) || GuestFree == 0 ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, State), &Token) || Token == 0) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  SessionReference Session = AcquireSession(GuestStream, Token, StreamFamily::Deflate);
  if (!Session) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  std::lock_guard SessionLock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->EndCalled ||
      GuestAllocate != Session->GuestDefaultAllocate || GuestFree != Session->GuestDefaultFree) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  Session->EndCalled = true;
  const int Result = ::deflateEnd(&Session->Stream);
  Session->Ended = true;
  Session->Active = false;
  const uint64_t NullState {};
  const bool StateWriteSucceeded = DeflateWriteField(
    GuestStream, offsetof(GuestZStream64, State), NullState);
  UnregisterSession(Session.get());
  if (!StateWriteSucceeded) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  return DeflateResult(Result, InflateMessagePreserve);
}

FEXWASM_LIBZ_INTERNAL int DeflateStreamEnd(uint64_t GuestStream) noexcept {
  return InflateResultStatus(DeflateStreamEndResult(GuestStream));
}

static uint64_t ResetDeflateStreamResult(uint64_t GuestStream, bool KeepHistory) noexcept {
  if (GuestStream == 0) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  uint64_t GuestAllocate {};
  uint64_t GuestFree {};
  uint64_t Token {};
  if (!DeflateReadField(GuestStream, offsetof(GuestZStream64, Allocate), &GuestAllocate) || GuestAllocate == 0 ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, Free), &GuestFree) || GuestFree == 0 ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, State), &Token) || Token == 0) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  SessionReference Session = AcquireSession(GuestStream, Token, StreamFamily::Deflate);
  if (!Session) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  std::lock_guard SessionLock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->EndCalled ||
      GuestAllocate != Session->GuestDefaultAllocate || GuestFree != Session->GuestDefaultFree) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  const int Result = KeepHistory ? ::deflateResetKeep(&Session->Stream) : ::deflateReset(&Session->Stream);
  if (Result != Z_OK) {
    return DeflateResult(Result, InflateMessagePreserve);
  }
  DeflateCaptureMessage(*Session);

  const uint64_t TotalOut = Session->Stream.total_out;
  const uint64_t TotalIn = Session->Stream.total_in;
  const uint64_t Adler = Session->Stream.adler;
  const int32_t DataType = Session->Stream.data_type;
  if (!DeflateWriteField(GuestStream, offsetof(GuestZStream64, TotalOut), TotalOut) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, TotalIn), TotalIn) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, DataType), DataType) ||
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, Adler), Adler)) {
    Session->Poisoned = true;
    return DeflateResult(Z_STREAM_ERROR, InflateMessageNull);
  }
  Session->Poisoned = false;
  return DeflateResult(Z_OK, InflateMessageNull);
}

uint64_t DeflateStreamResetResult(uint64_t GuestStream) noexcept {
  return ResetDeflateStreamResult(GuestStream, false);
}

uint64_t DeflateStreamResetKeepResult(uint64_t GuestStream) noexcept {
  return ResetDeflateStreamResult(GuestStream, true);
}

FEXWASM_LIBZ_INTERNAL int DeflateStreamReset(uint64_t GuestStream) noexcept {
  return InflateResultStatus(DeflateStreamResetResult(GuestStream));
}

uint64_t DeflateStreamSetDictionaryResult(uint64_t GuestStream, uint64_t GuestDictionary,
                                          uint32_t DictionaryLength) noexcept {
  if (GuestStream == 0) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  uint64_t GuestAllocate {};
  uint64_t GuestFree {};
  uint64_t Token {};
  if (!DeflateReadField(GuestStream, offsetof(GuestZStream64, Allocate), &GuestAllocate) || GuestAllocate == 0 ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, Free), &GuestFree) || GuestFree == 0 ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, State), &Token) || Token == 0) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  SessionReference Session = AcquireSession(GuestStream, Token, StreamFamily::Deflate);
  if (!Session) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  std::lock_guard SessionLock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->EndCalled || Session->Poisoned ||
      GuestAllocate != Session->GuestDefaultAllocate || GuestFree != Session->GuestDefaultFree ||
      Session->Stream.state == Z_NULL) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  // Pinned deflateSetDictionary checks its stream, then the dictionary NULL
  // pointer, then gzip/wrapped-state/lookahead conditions before reading bytes.
  if (GuestDictionary == 0) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  auto* State = reinterpret_cast<deflate_state*>(Session->Stream.state);
  if (State->wrap == 2 || (State->wrap == 1 && State->status != INIT_STATE) || State->lookahead != 0) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  const bool CalculateAdler = State->wrap == 1;
  uLong GuestAdler {};
  if (CalculateAdler &&
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, Adler), &GuestAdler)) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  const uint32_t WindowSize = State->w_size;
  std::array<Bytef, DeflateDictionaryWindowCapacity> Tail {};
  uint32_t TailLength {};
  uLong FullAdler = GuestAdler;
  if (!ReadDeflateDictionary(GuestDictionary, DictionaryLength, WindowSize,
                             CalculateAdler, GuestAdler, &Tail, &TailLength, &FullAdler)) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  uint32_t GuestAvailableIn {};
  if (!DeflateReadField(GuestStream, offsetof(GuestZStream64, AvailableIn), &GuestAvailableIn)) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  uint64_t GuestTotalIn {};
  if (TailLength != 0 &&
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, TotalIn), &GuestTotalIn)) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  // deflateSetDictionary publishes the wrapped Adler value before it inserts
  // the dictionary into the window. Keep that order for the guest stream too:
  // first finish all guest input reads, then publish Adler, and only then let
  // zlib mutate its stream state. A failed guest write therefore leaves the
  // live dictionary and deflate history unchanged.
  if (CalculateAdler &&
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, Adler), FullAdler)) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  // The real function saves and restores next_in/avail_in around its private
  // dictionary read. Keep those host fields free of guest pointers while
  // retaining the exact guest avail_in value.
  Session->Stream.next_in = Z_NULL;
  Session->Stream.avail_in = GuestAvailableIn;
  if (CalculateAdler) {
    Session->Stream.adler = GuestAdler;
  }
  if (TailLength != 0) {
    Session->Stream.total_in = GuestTotalIn;
  }

  Bytef EmptyDictionary {};
  Bytef* Dictionary = TailLength == 0 ? &EmptyDictionary : Tail.data();
  const int Result = ::deflateSetDictionary(&Session->Stream, Dictionary, TailLength);
  if (Result != Z_OK) {
    return DeflateResult(Result, InflateMessagePreserve);
  }

  // zlib's wrapped mode checksums the complete caller dictionary before
  // retaining only the window suffix. We staged/checksummed that stream in
  // bounded chunks, then published it before mutation. The real function
  // computed a suffix-only checksum while inserting the retained bytes, so
  // restore the full value in the host-side stream afterward.
  if (CalculateAdler) {
    Session->Stream.adler = FullAdler;
  }
  if (TailLength != 0 &&
      !DeflateWriteField(GuestStream, offsetof(GuestZStream64, TotalIn), Session->Stream.total_in)) {
    Session->Poisoned = true;
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  return DeflateResult(Z_OK, InflateMessagePreserve);
}

FEXWASM_LIBZ_INTERNAL int DeflateStreamSetDictionary(uint64_t GuestStream,
                                                       uint64_t GuestDictionary,
                                                       uint32_t DictionaryLength) noexcept {
  return InflateResultStatus(DeflateStreamSetDictionaryResult(
    GuestStream, GuestDictionary, DictionaryLength));
}

uint64_t DeflateStreamGetDictionaryResult(uint64_t GuestStream, uint64_t GuestDictionary,
                                          uint64_t GuestDictionaryLength) noexcept {
  if (GuestStream == 0) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  uint64_t GuestAllocate {};
  uint64_t GuestFree {};
  uint64_t Token {};
  if (!DeflateReadField(GuestStream, offsetof(GuestZStream64, Allocate), &GuestAllocate) || GuestAllocate == 0 ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, Free), &GuestFree) || GuestFree == 0 ||
      !DeflateReadField(GuestStream, offsetof(GuestZStream64, State), &Token) || Token == 0) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  SessionReference Session = AcquireSession(GuestStream, Token, StreamFamily::Deflate);
  if (!Session) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  std::lock_guard SessionLock {Session->Mutex};
  if (!Session->Active || Session->Ended || Session->EndCalled ||
      GuestAllocate != Session->GuestDefaultAllocate || GuestFree != Session->GuestDefaultFree ||
      Session->Stream.state == Z_NULL) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }

  std::array<Bytef, DeflateDictionaryWindowCapacity> Dictionary {};
  uInt DictionaryLength {};
  const int Result = ::deflateGetDictionary(&Session->Stream,
                                             GuestDictionary == 0 ? Z_NULL : Dictionary.data(),
                                             GuestDictionaryLength == 0 ? Z_NULL : &DictionaryLength);
  if (Result != Z_OK) {
    return DeflateResult(Result, InflateMessagePreserve);
  }
  if (DictionaryLength > Dictionary.size()) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  if (GuestDictionary != 0 && DictionaryLength != 0 &&
      !FEXWasmWriteThunkResult(GuestDictionary, Dictionary.data(), DictionaryLength)) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  if (GuestDictionaryLength != 0 &&
      !FEXWasmWriteThunkResult(GuestDictionaryLength, &DictionaryLength, sizeof(DictionaryLength))) {
    return DeflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
  }
  return DeflateResult(Result, InflateMessagePreserve);
}

FEXWASM_LIBZ_INTERNAL int DeflateStreamGetDictionary(uint64_t GuestStream,
                                                       uint64_t GuestDictionary,
                                                       uint64_t GuestDictionaryLength) noexcept {
  return InflateResultStatus(DeflateStreamGetDictionaryResult(
    GuestStream, GuestDictionary, GuestDictionaryLength));
}

#undef FEXWASM_LIBZ_INTERNAL

} // namespace FEXWasm::LibZInternal
