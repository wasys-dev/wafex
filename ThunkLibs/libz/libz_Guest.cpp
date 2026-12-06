// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|libz
$end_info$
*/

#include "common/Guest.h"

#include <zlib.h>
#include <stdarg.h>
#include <stdio.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <unistd.h>

#include "ChecksumCombine.h"
#include "GuestAllocatorPackets.h"
#include "InflateBackPackets.h"
#include "InflateStream.h"
#include "GzipStream.h"

#if defined(__clang__)
// Clang gives generated pack functions external linkage. Keep the private
// stream bridge calls out of the guest library's dynamic symbol table while
// still letting this translation unit call them below.
extern "C" {
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmZlibVersionBridge(uint64_t, uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmInflateInit2WithAllocatorBridge(
  uint64_t, int, uint64_t, int, uint64_t, uint64_t, uint64_t, uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmInflateRunBridge(uint64_t, int);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmInflateBackInitBridge(
  uint64_t, int, uint64_t, uint64_t, int, uint64_t, uint64_t, uint64_t, uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmInflateBackRunBridge(
  uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmInflateBackEndBridge(uint64_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmInflateGetHeaderBridge(uint64_t, uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmInflateSyncBridge(uint64_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmInflateSyncPointBridge(uint64_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmInflatePrimeBridge(uint64_t, int, int);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmInflateValidateBridge(uint64_t, int);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmInflateUndermineBridge(uint64_t, int);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmInflateCodesUsedBridge(uint64_t);
__attribute__((visibility("hidden"))) int64_t fexfn_pack_FEXWasmInflateMarkBridge(uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmInflateEndBridge(uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmInflateResetBridge(uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmInflateResetKeepBridge(uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmInflateReset2Bridge(uint64_t, int);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmInflateSetDictionaryBridge(
  uint64_t, uint64_t, uint32_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmInflateGetDictionaryBridge(
  uint64_t, uint64_t, uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmInflateCopyBridge(uint64_t, uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmDeflateInit2WithAllocatorBridge(
  uint64_t, int, int, int, int, int, uint64_t, int, uint64_t, uint64_t, uint64_t, uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmDeflateParamsBridge(
  uint64_t, int, int);
__attribute__((visibility("hidden"))) uLong fexfn_pack_FEXWasmDeflateBoundBridge(uint64_t, uLong);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmDeflatePendingBridge(
  uint64_t, uint64_t, uint64_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmDeflateTuneBridge(
  uint64_t, int, int, int, int);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmDeflatePrimeBridge(uint64_t, int, int);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmDeflateSetHeaderBridge(uint64_t, uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmDeflateRunBridge(uint64_t, int);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmDeflateEndBridge(uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmDeflateResetBridge(uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmDeflateResetKeepBridge(uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmDeflateSetDictionaryBridge(
  uint64_t, uint64_t, uint32_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmDeflateGetDictionaryBridge(
  uint64_t, uint64_t, uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmDeflateCopyBridge(uint64_t, uint64_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipOpenBridge(uint64_t, int, uint64_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipReadBridge(uint64_t, uint64_t, unsigned);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipWriteBridge(uint64_t, uint64_t, unsigned);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmGzipReadItemsBridge(
  uint64_t, uint64_t, uint64_t, uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmGzipWriteItemsBridge(
  uint64_t, uint64_t, uint64_t, uint64_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipPutSBridge(uint64_t, uint64_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipGetSBridge(
  uint64_t, uint64_t, int);
__attribute__((visibility("hidden"))) int64_t fexfn_pack_FEXWasmGzipPrintfPrepareBridge(
  uint64_t, uint64_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipPrintfFinishBridge(
  uint64_t, uint64_t, uint64_t, uint32_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipPrintfOutOfMemoryBridge(
  uint64_t, uint64_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipBufferBridge(uint64_t, unsigned);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipSetParamsBridge(
  uint64_t, int, int);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipDirectBridge(uint64_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipFlushBridge(uint64_t, int);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipGetCBridge(uint64_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipUngetCBridge(uint64_t, int);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipPutCBridge(uint64_t, int);
__attribute__((visibility("hidden"))) int64_t fexfn_pack_FEXWasmGzipSeekBridge(
  uint64_t, int64_t, int);
__attribute__((visibility("hidden"))) int64_t fexfn_pack_FEXWasmGzipTellBridge(uint64_t);
__attribute__((visibility("hidden"))) int64_t fexfn_pack_FEXWasmGzipOffsetBridge(uint64_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipEofBridge(uint64_t);
__attribute__((visibility("hidden"))) void fexfn_pack_FEXWasmGzipClearErrorBridge(uint64_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipRewindBridge(uint64_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipErrorBeginBridge(
  uint64_t, uint64_t, uint64_t);
__attribute__((visibility("hidden"))) int fexfn_pack_FEXWasmGzipErrorCopyBridge(
  uint64_t, uint64_t, uint64_t, uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmGzipCloseBridge(uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmGzipCloseReadBridge(uint64_t);
__attribute__((visibility("hidden"))) uint64_t fexfn_pack_FEXWasmGzipCloseWriteBridge(uint64_t);
}
#endif

#include "thunkgen_guest_libz.inl"

#ifdef gzgetc
#undef gzgetc
#endif
#ifdef gzseek
#undef gzseek
#endif
#ifdef gztell
#undef gztell
#endif
#ifdef gzoffset
#undef gzoffset
#endif
#ifdef gzopen
#undef gzopen
#endif

namespace {
static_assert(sizeof(void*) == sizeof(uint64_t));
static_assert(sizeof(long) == sizeof(int64_t));
static_assert(sizeof(uInt) == sizeof(uint32_t));
static_assert(sizeof(uLong) == sizeof(uint64_t));
static_assert(sizeof(z_size_t) == sizeof(uint64_t));
static_assert(sizeof(z_off_t) == sizeof(int64_t));
static_assert(sizeof(z_off64_t) == sizeof(int64_t));
static_assert(sizeof(z_crc_t) == sizeof(uint32_t));

constexpr auto GuestCrcTable = [] {
  constexpr z_crc_t ReflectedPolynomial = 0xedb88320U;
  std::array<z_crc_t, 256> Table {};
  for (std::size_t Value = 0; Value < Table.size(); ++Value) {
    z_crc_t Entry = static_cast<z_crc_t>(Value);
    for (unsigned Bit = 0; Bit < 8; ++Bit) {
      Entry = (Entry & 1) ? (Entry >> 1) ^ ReflectedPolynomial : Entry >> 1;
    }
    Table[Value] = Entry;
  }
  return Table;
}();

constexpr std::size_t ZlibVersionCapacity = 128;
constinit std::atomic<char*> CachedZlibVersion {nullptr};
static_assert(decltype(CachedZlibVersion)::is_always_lock_free);

// Match the lifetime of the upstream DSO's static version string.
__attribute__((destructor)) void ReleaseZlibVersion() noexcept {
  if (char* Version = CachedZlibVersion.exchange(nullptr, std::memory_order_acq_rel)) {
    const int SavedErrno = errno;
    std::free(Version);
    errno = SavedErrno;
  }
}

struct GuestGzFileStorage {
  FEXWasm::LibZInternal::GuestGzFile64 Prefix;
  char* ErrorMessage;
  uint64_t ErrorMessageCapacity;
};

static_assert(sizeof(GuestGzFileStorage) == 48);
static_assert(offsetof(GuestGzFileStorage, Prefix) == 0);
static_assert(offsetof(GuestGzFileStorage, ErrorMessage) == 32);
static_assert(offsetof(GuestGzFileStorage, ErrorMessageCapacity) == 40);

struct GuestGzipErrorQueryResult {
  int32_t ErrorCode;
  uint32_t Reserved;
  uint64_t MessageLength;
  uint64_t SnapshotToken;
};

static_assert(sizeof(GuestGzipErrorQueryResult) ==
              sizeof(FEXWasm::LibZInternal::GuestGzipErrorQueryResult));

constexpr char GzipErrorOutOfMemory[] = "out of memory";

voidpf GuestDefaultAllocate(voidpf Opaque, uInt Items, uInt Size) {
  (void)Opaque;
  return std::calloc(Items, Size);
}

void GuestDefaultFree(voidpf Opaque, voidpf Address) {
  (void)Opaque;
  std::free(Address);
}

uint64_t GuestAddress(const void* Pointer) {
  return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Pointer));
}

__attribute__((force_align_arg_pointer)) void THUNK_ABI GuestUnpackAllocate(uintptr_t Target, void* Argument) {
  auto& Packet = *static_cast<FEXWasm::LibZInternal::GuestAllocatePacket*>(Argument);
  const auto Allocate = reinterpret_cast<alloc_func>(Target);
  Packet.Result = GuestAddress(Allocate(reinterpret_cast<voidpf>(Packet.Opaque), Packet.Items, Packet.Size));
}

__attribute__((force_align_arg_pointer)) void THUNK_ABI GuestUnpackFree(uintptr_t Target, void* Argument) {
  const auto& Packet = *static_cast<const FEXWasm::LibZInternal::GuestFreePacket*>(Argument);
  const auto Free = reinterpret_cast<free_func>(Target);
  Free(reinterpret_cast<voidpf>(Packet.Opaque), reinterpret_cast<voidpf>(Packet.Address));
}

__attribute__((force_align_arg_pointer)) void THUNK_ABI GuestUnpackBackInput(uintptr_t Target, void* Argument) {
  auto& Packet = *static_cast<FEXWasm::LibZInternal::BackInputPacket*>(Argument);
  z_const unsigned char* Data {};
  Packet.Length = reinterpret_cast<in_func>(Target)(reinterpret_cast<void*>(Packet.Opaque), &Data);
  Packet.Address = GuestAddress(Data);
}

__attribute__((force_align_arg_pointer)) void THUNK_ABI GuestUnpackBackOutput(uintptr_t Target, void* Argument) {
  auto& Packet = *static_cast<FEXWasm::LibZInternal::BackOutputPacket*>(Argument);
  Packet.Result = reinterpret_cast<out_func>(Target)(reinterpret_cast<void*>(Packet.Opaque),
                                                    reinterpret_cast<Bytef*>(Packet.Address), Packet.Length);
}

const char MessageIncorrectHeaderCheck[] = "incorrect header check";
const char MessageUnknownCompressionMethod[] = "unknown compression method";
const char MessageInvalidWindowSize[] = "invalid window size";
const char MessageUnknownHeaderFlags[] = "unknown header flags set";
const char MessageHeaderCRCMismatch[] = "header crc mismatch";
const char MessageInvalidBlockType[] = "invalid block type";
const char MessageInvalidStoredBlockLengths[] = "invalid stored block lengths";
const char MessageTooManyLengthOrDistanceSymbols[] = "too many length or distance symbols";
const char MessageInvalidCodeLengths[] = "invalid code lengths set";
const char MessageInvalidBitLengthRepeat[] = "invalid bit length repeat";
const char MessageMissingEndOfBlock[] = "invalid code -- missing end-of-block";
const char MessageInvalidLiteralLengths[] = "invalid literal/lengths set";
const char MessageInvalidDistances[] = "invalid distances set";
const char MessageInvalidLiteralLengthCode[] = "invalid literal/length code";
const char MessageInvalidDistanceCode[] = "invalid distance code";
const char MessageDistanceTooFarBack[] = "invalid distance too far back";
const char MessageIncorrectDataCheck[] = "incorrect data check";
const char MessageIncorrectLengthCheck[] = "incorrect length check";
const char MessageStreamError[] = "stream error";
const char MessageInsufficientMemory[] = "insufficient memory";
const char MessageBufferError[] = "buffer error";
const char MessageIncompatibleVersion[] = "incompatible version";

const char* MessageFromID(uint32_t ID) {
  switch (ID) {
  case FEXWasm::LibZInternal::InflateMessageIncorrectHeaderCheck: return MessageIncorrectHeaderCheck;
  case FEXWasm::LibZInternal::InflateMessageUnknownCompressionMethod: return MessageUnknownCompressionMethod;
  case FEXWasm::LibZInternal::InflateMessageInvalidWindowSize: return MessageInvalidWindowSize;
  case FEXWasm::LibZInternal::InflateMessageUnknownHeaderFlags: return MessageUnknownHeaderFlags;
  case FEXWasm::LibZInternal::InflateMessageHeaderCRCMismatch: return MessageHeaderCRCMismatch;
  case FEXWasm::LibZInternal::InflateMessageInvalidBlockType: return MessageInvalidBlockType;
  case FEXWasm::LibZInternal::InflateMessageInvalidStoredBlockLengths: return MessageInvalidStoredBlockLengths;
  case FEXWasm::LibZInternal::InflateMessageTooManyLengthOrDistanceSymbols: return MessageTooManyLengthOrDistanceSymbols;
  case FEXWasm::LibZInternal::InflateMessageInvalidCodeLengths: return MessageInvalidCodeLengths;
  case FEXWasm::LibZInternal::InflateMessageInvalidBitLengthRepeat: return MessageInvalidBitLengthRepeat;
  case FEXWasm::LibZInternal::InflateMessageMissingEndOfBlock: return MessageMissingEndOfBlock;
  case FEXWasm::LibZInternal::InflateMessageInvalidLiteralLengths: return MessageInvalidLiteralLengths;
  case FEXWasm::LibZInternal::InflateMessageInvalidDistances: return MessageInvalidDistances;
  case FEXWasm::LibZInternal::InflateMessageInvalidLiteralLengthCode: return MessageInvalidLiteralLengthCode;
  case FEXWasm::LibZInternal::InflateMessageInvalidDistanceCode: return MessageInvalidDistanceCode;
  case FEXWasm::LibZInternal::InflateMessageDistanceTooFarBack: return MessageDistanceTooFarBack;
  case FEXWasm::LibZInternal::InflateMessageIncorrectDataCheck: return MessageIncorrectDataCheck;
  case FEXWasm::LibZInternal::InflateMessageIncorrectLengthCheck: return MessageIncorrectLengthCheck;
  case FEXWasm::LibZInternal::InflateMessageStreamError: return MessageStreamError;
  case FEXWasm::LibZInternal::InflateMessageInsufficientMemory: return MessageInsufficientMemory;
  case FEXWasm::LibZInternal::InflateMessageBufferError: return MessageBufferError;
  case FEXWasm::LibZInternal::InflateMessageIncompatibleVersion: return MessageIncompatibleVersion;
  default: return nullptr;
  }
}

int DecodeStatus(uint64_t Result) {
  const uint32_t Low = static_cast<uint32_t>(Result);
  return Low <= static_cast<uint32_t>(INT32_MAX)
    ? static_cast<int>(Low)
    : -1 - static_cast<int>(~Low);
}

int ApplyResult(z_streamp Stream, uint64_t Result) {
  const uint32_t ID = static_cast<uint32_t>(Result >> 32);
  if (ID == FEXWasm::LibZInternal::InflateMessagePreserve) {
    return DecodeStatus(Result);
  }
  if (ID == FEXWasm::LibZInternal::InflateMessageNull) {
    Stream->msg = Z_NULL;
  } else if (const char* Message = MessageFromID(ID)) {
    Stream->msg = const_cast<char*>(Message);
  }
  // A host message outside the pinned zlib message table is never exposed as
  // a host pointer. The ID is currently exhaustive for inflate 1.3.1.
  return DecodeStatus(Result);
}
} // namespace

extern "C" const char* ZEXPORT zlibVersion() {
  if (const char* Version = CachedZlibVersion.load(std::memory_order_acquire)) {
    return Version;
  }

  const int SavedErrno = errno;
  auto* Buffer = static_cast<char*>(std::malloc(ZlibVersionCapacity));
  char* Published = nullptr;
  if (Buffer && fexfn_pack_FEXWasmZlibVersionBridge(GuestAddress(Buffer), ZlibVersionCapacity) == Z_OK &&
      CachedZlibVersion.compare_exchange_strong(Published, Buffer, std::memory_order_acq_rel)) {
    // Match zlib's stable version pointer without exposing a host address.
    Published = Buffer;
  } else {
    // A failed allocation or copy never publishes partial data. If another
    // caller has not published a valid version, report failure as null and
    // allow the next call to retry.
    std::free(Buffer);
    Published = CachedZlibVersion.load(std::memory_order_acquire);
  }
  errno = SavedErrno;
  return Published;
}

extern "C" const char* ZEXPORT zError(int Error) {
  // The pinned zlib defines these strings independently of build options.
  static constexpr const char* Messages[] = {
    "need dictionary",
    "stream end",
    "",
    "file error",
    "stream error",
    "data error",
    "insufficient memory",
    "buffer error",
    "incompatible version",
  };
  if (Error < Z_VERSION_ERROR || Error > Z_NEED_DICT) {
    return "";
  }
  return Messages[Z_NEED_DICT - Error];
}

extern "C" int ZEXPORT compress(Bytef* Output, uLongf* OutputSize, const Bytef* Input, uLong InputSize) {
  return ::compress2(Output, OutputSize, Input, InputSize, Z_DEFAULT_COMPRESSION);
}

extern "C" const z_crc_t* ZEXPORT get_crc_table() {
  return GuestCrcTable.data();
}

extern "C" int ZEXPORT inflateInit2_(z_streamp Stream, int WindowBits,
                                       const char* Version, int StreamSize) {
  const uint64_t Result = fexfn_pack_FEXWasmInflateInit2WithAllocatorBridge(
    GuestAddress(Stream), WindowBits, GuestAddress(Version), StreamSize,
    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&GuestDefaultAllocate)),
    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&GuestDefaultFree)),
    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&GuestUnpackAllocate)),
    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&GuestUnpackFree)));
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT inflateInit_(z_streamp Stream, const char* Version, int StreamSize) {
  return inflateInit2_(Stream, MAX_WBITS, Version, StreamSize);
}

extern "C" int ZEXPORT inflateBackInit_(z_streamp Stream, int WindowBits, unsigned char* Window,
                                       const char* Version, int StreamSize) {
  const auto Result = fexfn_pack_FEXWasmInflateBackInitBridge(
    GuestAddress(Stream), WindowBits, GuestAddress(Window), GuestAddress(Version), StreamSize,
    reinterpret_cast<uintptr_t>(&GuestDefaultAllocate), reinterpret_cast<uintptr_t>(&GuestDefaultFree),
    reinterpret_cast<uintptr_t>(&GuestUnpackAllocate), reinterpret_cast<uintptr_t>(&GuestUnpackFree));
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT inflateBack(z_streamp Stream, in_func In, void* InputDescriptor,
                                  out_func Out, void* OutputDescriptor) {
  auto Result = fexfn_pack_FEXWasmInflateBackRunBridge(
    GuestAddress(Stream), reinterpret_cast<uintptr_t>(In), GuestAddress(InputDescriptor),
    reinterpret_cast<uintptr_t>(Out), GuestAddress(OutputDescriptor), reinterpret_cast<uintptr_t>(&GuestUnpackBackInput),
    reinterpret_cast<uintptr_t>(&GuestUnpackBackOutput));
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT inflateBackEnd(z_streamp Stream) {
  return ApplyResult(Stream, fexfn_pack_FEXWasmInflateBackEndBridge(GuestAddress(Stream)));
}

extern "C" int ZEXPORT inflate(z_streamp Stream, int Flush) {
  const uint64_t Result = fexfn_pack_FEXWasmInflateRunBridge(GuestAddress(Stream), Flush);
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT inflateGetHeader(z_streamp Stream, gz_headerp Header) {
  return fexfn_pack_FEXWasmInflateGetHeaderBridge(GuestAddress(Stream), GuestAddress(Header));
}

extern "C" int ZEXPORT inflateSync(z_streamp Stream) {
  return ApplyResult(Stream, fexfn_pack_FEXWasmInflateSyncBridge(GuestAddress(Stream)));
}

extern "C" int ZEXPORT inflateSyncPoint(z_streamp Stream) {
  return fexfn_pack_FEXWasmInflateSyncPointBridge(GuestAddress(Stream));
}

extern "C" int ZEXPORT inflatePrime(z_streamp Stream, int Bits, int Value) {
  return fexfn_pack_FEXWasmInflatePrimeBridge(GuestAddress(Stream), Bits, Value);
}

extern "C" int ZEXPORT inflateValidate(z_streamp Stream, int Check) {
  return fexfn_pack_FEXWasmInflateValidateBridge(GuestAddress(Stream), Check);
}

extern "C" int ZEXPORT inflateUndermine(z_streamp Stream, int Subvert) {
  return fexfn_pack_FEXWasmInflateUndermineBridge(GuestAddress(Stream), Subvert);
}

extern "C" uLong ZEXPORT inflateCodesUsed(z_streamp Stream) {
  return static_cast<uLong>(fexfn_pack_FEXWasmInflateCodesUsedBridge(GuestAddress(Stream)));
}

extern "C" long ZEXPORT inflateMark(z_streamp Stream) {
  return static_cast<long>(fexfn_pack_FEXWasmInflateMarkBridge(GuestAddress(Stream)));
}

extern "C" int ZEXPORT inflateEnd(z_streamp Stream) {
  const uint64_t Result = fexfn_pack_FEXWasmInflateEndBridge(GuestAddress(Stream));
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT inflateReset(z_streamp Stream) {
  const uint64_t Result = fexfn_pack_FEXWasmInflateResetBridge(GuestAddress(Stream));
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT inflateResetKeep(z_streamp Stream) {
  const uint64_t Result = fexfn_pack_FEXWasmInflateResetKeepBridge(GuestAddress(Stream));
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT inflateReset2(z_streamp Stream, int WindowBits) {
  const uint64_t Result = fexfn_pack_FEXWasmInflateReset2Bridge(GuestAddress(Stream), WindowBits);
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT inflateSetDictionary(z_streamp Stream, const Bytef* Dictionary,
                                              uInt DictionaryLength) {
  const uint64_t Result = fexfn_pack_FEXWasmInflateSetDictionaryBridge(
    GuestAddress(Stream), GuestAddress(Dictionary), DictionaryLength);
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT inflateGetDictionary(z_streamp Stream, Bytef* Dictionary,
                                              uInt* DictionaryLength) {
  const uint64_t Result = fexfn_pack_FEXWasmInflateGetDictionaryBridge(
    GuestAddress(Stream), GuestAddress(Dictionary), GuestAddress(DictionaryLength));
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT inflateCopy(z_streamp Destination, z_streamp Source) {
  const uint64_t Result = fexfn_pack_FEXWasmInflateCopyBridge(
    GuestAddress(Destination), GuestAddress(Source));
  return ApplyResult(Destination, Result);
}

extern "C" int ZEXPORT deflateInit2_(z_streamp Stream, int Level, int Method,
                                       int WindowBits, int MemoryLevel, int Strategy,
                                       const char* Version, int StreamSize) {
  const uint64_t Result = fexfn_pack_FEXWasmDeflateInit2WithAllocatorBridge(
    GuestAddress(Stream), Level, Method, WindowBits, MemoryLevel, Strategy,
    GuestAddress(Version), StreamSize,
    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&GuestDefaultAllocate)),
    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&GuestDefaultFree)),
    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&GuestUnpackAllocate)),
    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&GuestUnpackFree)));
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT deflateInit_(z_streamp Stream, int Level,
                                      const char* Version, int StreamSize) {
#if MAX_MEM_LEVEL >= 8
  constexpr int DefaultMemoryLevel = 8;
#else
  constexpr int DefaultMemoryLevel = MAX_MEM_LEVEL;
#endif
  return deflateInit2_(Stream, Level, Z_DEFLATED, MAX_WBITS, DefaultMemoryLevel,
                       Z_DEFAULT_STRATEGY, Version, StreamSize);
}

extern "C" int ZEXPORT deflate(z_streamp Stream, int Flush) {
  const uint64_t Result = fexfn_pack_FEXWasmDeflateRunBridge(GuestAddress(Stream), Flush);
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT deflateParams(z_streamp Stream, int Level, int Strategy) {
  const uint64_t Result = fexfn_pack_FEXWasmDeflateParamsBridge(
    GuestAddress(Stream), Level, Strategy);
  return ApplyResult(Stream, Result);
}

extern "C" uLong ZEXPORT deflateBound(z_streamp Stream, uLong SourceLength) {
  return fexfn_pack_FEXWasmDeflateBoundBridge(GuestAddress(Stream), SourceLength);
}

extern "C" int ZEXPORT deflatePending(z_streamp Stream, unsigned* Pending, int* Bits) {
  return fexfn_pack_FEXWasmDeflatePendingBridge(
    GuestAddress(Stream), GuestAddress(Pending), GuestAddress(Bits));
}

extern "C" int ZEXPORT deflateTune(z_streamp Stream, int GoodLength, int MaxLazy,
                                    int NiceLength, int MaxChain) {
  return fexfn_pack_FEXWasmDeflateTuneBridge(GuestAddress(Stream), GoodLength, MaxLazy, NiceLength, MaxChain);
}

extern "C" int ZEXPORT deflatePrime(z_streamp Stream, int Bits, int Value) {
  return fexfn_pack_FEXWasmDeflatePrimeBridge(GuestAddress(Stream), Bits, Value);
}

extern "C" int ZEXPORT deflateSetHeader(z_streamp Stream, gz_headerp Header) {
  return fexfn_pack_FEXWasmDeflateSetHeaderBridge(GuestAddress(Stream), GuestAddress(Header));
}

extern "C" int ZEXPORT deflateEnd(z_streamp Stream) {
  const uint64_t Result = fexfn_pack_FEXWasmDeflateEndBridge(GuestAddress(Stream));
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT deflateReset(z_streamp Stream) {
  const uint64_t Result = fexfn_pack_FEXWasmDeflateResetBridge(GuestAddress(Stream));
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT deflateResetKeep(z_streamp Stream) {
  const uint64_t Result = fexfn_pack_FEXWasmDeflateResetKeepBridge(GuestAddress(Stream));
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT deflateSetDictionary(z_streamp Stream, const Bytef* Dictionary,
                                              uInt DictionaryLength) {
  const uint64_t Result = fexfn_pack_FEXWasmDeflateSetDictionaryBridge(
    GuestAddress(Stream), GuestAddress(Dictionary), DictionaryLength);
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT deflateGetDictionary(z_streamp Stream, Bytef* Dictionary,
                                              uInt* DictionaryLength) {
  const uint64_t Result = fexfn_pack_FEXWasmDeflateGetDictionaryBridge(
    GuestAddress(Stream), GuestAddress(Dictionary), GuestAddress(DictionaryLength));
  return ApplyResult(Stream, Result);
}

extern "C" int ZEXPORT deflateCopy(z_streamp Destination, z_streamp Source) {
  const uint64_t Result = fexfn_pack_FEXWasmDeflateCopyBridge(
    GuestAddress(Destination), GuestAddress(Source));
  return ApplyResult(Destination, Result);
}

namespace {
gzFile OpenGzipDescriptor(int FD, const char* Mode) {
  if (FD < 0 || !Mode) {
    return Z_NULL;
  }

  const std::size_t ModeLength = std::strlen(Mode);
  if (ModeLength == std::numeric_limits<std::size_t>::max()) {
    return Z_NULL;
  }

  auto* OwnedMode = static_cast<char*>(std::malloc(ModeLength + 1));
  if (!OwnedMode) {
    return Z_NULL;
  }
  std::memcpy(OwnedMode, Mode, ModeLength + 1);

  auto* GuestFile = static_cast<GuestGzFileStorage*>(
    std::calloc(1, sizeof(GuestGzFileStorage)));
  if (!GuestFile) {
    const int Error = errno;
    std::free(OwnedMode);
    errno = Error;
    return Z_NULL;
  }

  const int Opened = fexfn_pack_FEXWasmGzipOpenBridge(
    GuestAddress(&GuestFile->Prefix), FD, GuestAddress(OwnedMode));
  const int Error = errno;
  std::free(OwnedMode);
  if (!Opened) {
    std::free(GuestFile);
    errno = Error;
    return Z_NULL;
  }
  errno = Error;
  return reinterpret_cast<gzFile>(GuestFile);
}

gzFile OpenGzipPath(const char* Path, const char* Mode) {
  if (!Path || !Mode) {
    return Z_NULL;
  }

  // Select only the options needed before opening the guest path. The host
  // gzdopen still handles the original compression level and strategy.
  int Access = -1;
  int Flags = 0;
  bool Exclusive = false;
  bool Transparent = false;
  for (const char* Option = Mode; *Option; ++Option) {
    switch (*Option) {
    case 'r': Access = O_RDONLY; break;
    case 'w': Access = O_WRONLY | O_CREAT | O_TRUNC; break;
    case 'a': Access = O_WRONLY | O_CREAT | O_APPEND; break;
    case 'e': Flags |= O_CLOEXEC; break;
    case 'x': Exclusive = true; break;
    case 'T': Transparent = true; break;
    case '+': return Z_NULL;
    default: break;
    }
  }
  if (Access == -1 || (Access == O_RDONLY && Transparent)) {
    return Z_NULL;
  }
  if (Access != O_RDONLY && Exclusive) {
    Flags |= O_EXCL;
  }
#ifdef O_LARGEFILE
  Flags |= O_LARGEFILE;
#endif

  // Resolve paths through the normal x86 libc syscall and filesystem view.
  const int FD = ::open(Path, Flags | Access, 0666);
  if (FD < 0) {
    return Z_NULL;
  }
  gzFile Result = OpenGzipDescriptor(FD, Mode);
  if (!Result) {
    const int Error = errno;
    // Failed descriptor setup never takes ownership of FD.
    (void)::close(FD);
    errno = Error;
  }
  return Result;
}
} // namespace

extern "C" gzFile ZEXPORT gzdopen(int FD, const char* Mode) {
  return OpenGzipDescriptor(FD, Mode);
}

extern "C" gzFile ZEXPORT gzopen(const char* Path, const char* Mode) {
  return OpenGzipPath(Path, Mode);
}

extern "C" gzFile ZEXPORT gzopen64(const char* Path, const char* Mode) {
  return OpenGzipPath(Path, Mode);
}

extern "C" int ZEXPORT gzread(gzFile File, voidp Buffer, unsigned Length) {
  return fexfn_pack_FEXWasmGzipReadBridge(GuestAddress(File), GuestAddress(Buffer), Length);
}

extern "C" int ZEXPORT gzwrite(gzFile File, voidpc Buffer, unsigned Length) {
  return fexfn_pack_FEXWasmGzipWriteBridge(GuestAddress(File), GuestAddress(Buffer), Length);
}

extern "C" z_size_t ZEXPORT gzfread(voidp Buffer, z_size_t Size, z_size_t Items, gzFile File) {
  return fexfn_pack_FEXWasmGzipReadItemsBridge(GuestAddress(File), GuestAddress(Buffer), Size, Items);
}

extern "C" z_size_t ZEXPORT gzfwrite(voidpc Buffer, z_size_t Size, z_size_t Items, gzFile File) {
  return fexfn_pack_FEXWasmGzipWriteItemsBridge(GuestAddress(File), GuestAddress(Buffer), Size, Items);
}

extern "C" int ZEXPORT gzputs(gzFile File, const char* String) {
  return fexfn_pack_FEXWasmGzipPutSBridge(GuestAddress(File), GuestAddress(String));
}

extern "C" char* ZEXPORT gzgets(gzFile File, char* Buffer, int Length) {
  const int Copied = fexfn_pack_FEXWasmGzipGetSBridge(
    GuestAddress(File), GuestAddress(Buffer), Length);
  return Copied ? Buffer : nullptr;
}

extern "C" int ZEXPORT gzbuffer(gzFile File, unsigned Size) {
  return fexfn_pack_FEXWasmGzipBufferBridge(GuestAddress(File), Size);
}

extern "C" int ZEXPORT gzsetparams(gzFile File, int Level, int Strategy) {
  return fexfn_pack_FEXWasmGzipSetParamsBridge(GuestAddress(File), Level, Strategy);
}

extern "C" int ZEXPORT gzdirect(gzFile File) {
  return fexfn_pack_FEXWasmGzipDirectBridge(GuestAddress(File));
}

extern "C" int ZEXPORTVA gzvprintf(gzFile File, const char* Format, va_list Arguments) {
  // Prepare first, as zlib checks the stream and performs a pending seek before
  // it reads the format string or any variadic arguments.
  uint64_t SessionToken {};
  const int64_t PreparedCapacity = fexfn_pack_FEXWasmGzipPrintfPrepareBridge(
    GuestAddress(File), GuestAddress(&SessionToken));
  if (PreparedCapacity <= 0) {
    return static_cast<int>(PreparedCapacity);
  }
  if (static_cast<uint64_t>(PreparedCapacity) >
        static_cast<uint64_t>(std::numeric_limits<std::size_t>::max()) ||
      static_cast<uint64_t>(PreparedCapacity) >
        static_cast<uint64_t>(std::numeric_limits<unsigned>::max())) {
    return Z_STREAM_ERROR;
  }

  const std::size_t Capacity = static_cast<std::size_t>(PreparedCapacity);
  auto* Buffer = static_cast<char*>(std::malloc(Capacity));
  if (!Buffer) {
    return fexfn_pack_FEXWasmGzipPrintfOutOfMemoryBridge(
      GuestAddress(File), SessionToken);
  }

  Buffer[Capacity - 1] = '\0';
  const int Length = ::vsnprintf(Buffer, Capacity, Format, Arguments);
  if (Length <= 0 || static_cast<unsigned>(Length) >= Capacity ||
      Buffer[Capacity - 1] != '\0') {
    std::free(Buffer);
    return 0;
  }

  const int Result = fexfn_pack_FEXWasmGzipPrintfFinishBridge(
    GuestAddress(File), SessionToken, GuestAddress(Buffer), static_cast<uint32_t>(Length));
  std::free(Buffer);
  return Result;
}

extern "C" int ZEXPORTVA gzprintf(gzFile File, const char* Format, ...) {
  va_list Arguments;
  va_start(Arguments, Format);
  const int Result = ::gzvprintf(File, Format, Arguments);
  va_end(Arguments);
  return Result;
}

extern "C" int ZEXPORT gzflush(gzFile File, int Flush) {
  return fexfn_pack_FEXWasmGzipFlushBridge(GuestAddress(File), Flush);
}

extern "C" int ZEXPORT gzgetc(gzFile File) {
  return fexfn_pack_FEXWasmGzipGetCBridge(GuestAddress(File));
}

// The zlib 1.2.5.2 macro calls this symbol when the buffer is empty.
extern "C" int ZEXPORT gzgetc_(gzFile File) {
  return ::gzgetc(File);
}

extern "C" int ZEXPORT gzungetc(int Character, gzFile File) {
  return fexfn_pack_FEXWasmGzipUngetCBridge(GuestAddress(File), Character);
}

extern "C" int ZEXPORT gzputc(gzFile File, int Character) {
  return fexfn_pack_FEXWasmGzipPutCBridge(GuestAddress(File), Character);
}

extern "C" z_off_t ZEXPORT gzseek(gzFile File, z_off_t Offset, int Whence) {
  return static_cast<z_off_t>(
    fexfn_pack_FEXWasmGzipSeekBridge(GuestAddress(File), static_cast<int64_t>(Offset), Whence));
}

extern "C" z_off64_t ZEXPORT gzseek64(gzFile File, z_off64_t Offset, int Whence) {
  return static_cast<z_off64_t>(
    fexfn_pack_FEXWasmGzipSeekBridge(GuestAddress(File), static_cast<int64_t>(Offset), Whence));
}

extern "C" z_off_t ZEXPORT gztell(gzFile File) {
  return static_cast<z_off_t>(fexfn_pack_FEXWasmGzipTellBridge(GuestAddress(File)));
}

extern "C" z_off64_t ZEXPORT gztell64(gzFile File) {
  return static_cast<z_off64_t>(fexfn_pack_FEXWasmGzipTellBridge(GuestAddress(File)));
}

extern "C" z_off_t ZEXPORT gzoffset(gzFile File) {
  return static_cast<z_off_t>(fexfn_pack_FEXWasmGzipOffsetBridge(GuestAddress(File)));
}

extern "C" z_off64_t ZEXPORT gzoffset64(gzFile File) {
  return static_cast<z_off64_t>(fexfn_pack_FEXWasmGzipOffsetBridge(GuestAddress(File)));
}

extern "C" int ZEXPORT gzeof(gzFile File) {
  return fexfn_pack_FEXWasmGzipEofBridge(GuestAddress(File));
}

extern "C" void ZEXPORT gzclearerr(gzFile File) {
  fexfn_pack_FEXWasmGzipClearErrorBridge(GuestAddress(File));
}

extern "C" int ZEXPORT gzrewind(gzFile File) {
  return fexfn_pack_FEXWasmGzipRewindBridge(GuestAddress(File));
}

extern "C" const char* ZEXPORT gzerror(gzFile File, int* ErrorNumber) {
  if (!File) {
    return nullptr;
  }

  GuestGzipErrorQueryResult Query {};
  const int Begin = fexfn_pack_FEXWasmGzipErrorBeginBridge(
    GuestAddress(File), GuestAddress(ErrorNumber), GuestAddress(&Query));
  if (Begin == FEXWasm::LibZInternal::GzipErrorBeginOutOfMemory) {
    if (ErrorNumber) {
      *ErrorNumber = Z_MEM_ERROR;
    }
    return GzipErrorOutOfMemory;
  }
  if (Begin != FEXWasm::LibZInternal::GzipErrorBeginReady ||
      Query.MessageLength == 0 || Query.SnapshotToken == 0 ||
      Query.MessageLength > std::numeric_limits<std::size_t>::max()) {
    return nullptr;
  }

  auto* Storage = reinterpret_cast<GuestGzFileStorage*>(File);
  char* Message = Storage->ErrorMessage;
  if (Storage->ErrorMessageCapacity < Query.MessageLength) {
    char* Replacement = static_cast<char*>(
      std::malloc(static_cast<std::size_t>(Query.MessageLength)));
    if (!Replacement) {
      if (ErrorNumber) {
        *ErrorNumber = Z_MEM_ERROR;
      }
      return GzipErrorOutOfMemory;
    }
    const int Copied = fexfn_pack_FEXWasmGzipErrorCopyBridge(
      GuestAddress(File), Query.SnapshotToken, GuestAddress(Replacement), Query.MessageLength);
    if (Copied != FEXWasm::LibZInternal::GzipErrorCopySucceeded) {
      std::free(Replacement);
      return nullptr;
    }
    std::free(Message);
    Storage->ErrorMessage = Replacement;
    Storage->ErrorMessageCapacity = Query.MessageLength;
    Message = Replacement;
  } else {
    const int Copied = fexfn_pack_FEXWasmGzipErrorCopyBridge(
      GuestAddress(File), Query.SnapshotToken, GuestAddress(Message), Query.MessageLength);
    if (Copied != FEXWasm::LibZInternal::GzipErrorCopySucceeded) {
      return nullptr;
    }
  }
  return Message;
}

extern "C" int ZEXPORT gzclose(gzFile File) {
  const uint64_t Result = fexfn_pack_FEXWasmGzipCloseBridge(GuestAddress(File));
  if (FEXWasm::LibZInternal::GzipCloseConsumed(Result)) {
    const int SavedErrno = errno;
    auto* Storage = reinterpret_cast<GuestGzFileStorage*>(File);
    std::free(Storage->ErrorMessage);
    std::free(File);
    errno = SavedErrno;
  }
  return FEXWasm::LibZInternal::GzipCloseStatus(Result);
}

extern "C" int ZEXPORT gzclose_r(gzFile File) {
  const uint64_t Result = fexfn_pack_FEXWasmGzipCloseReadBridge(GuestAddress(File));
  if (FEXWasm::LibZInternal::GzipCloseConsumed(Result)) {
    const int SavedErrno = errno;
    auto* Storage = reinterpret_cast<GuestGzFileStorage*>(File);
    std::free(Storage->ErrorMessage);
    std::free(File);
    errno = SavedErrno;
  }
  return FEXWasm::LibZInternal::GzipCloseStatus(Result);
}

extern "C" int ZEXPORT gzclose_w(gzFile File) {
  const uint64_t Result = fexfn_pack_FEXWasmGzipCloseWriteBridge(GuestAddress(File));
  if (FEXWasm::LibZInternal::GzipCloseConsumed(Result)) {
    const int SavedErrno = errno;
    auto* Storage = reinterpret_cast<GuestGzFileStorage*>(File);
    std::free(Storage->ErrorMessage);
    std::free(File);
    errno = SavedErrno;
  }
  return FEXWasm::LibZInternal::GzipCloseStatus(Result);
}

LOAD_LIB(libz)
