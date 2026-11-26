// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|libz
$end_info$
*/

#include <algorithm>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <array>
#include <limits>
#include <memory>
#include <type_traits>
#include <zlib.h>

#include "ChecksumCombine.h"
#include "common/Host.h"
#include "FEXWasm/ThunkArguments.h"

#define FEXWASM_LIBZ_LOCAL_STREAM_ENGINE
#include "InflateStream.cpp"
#include "InflateBackStream.cpp"
#include "DeflateStream.cpp"
#include "CopyStream.cpp"
#undef FEXWASM_LIBZ_LOCAL_STREAM_ENGINE

#define FEXWASM_LIBZ_LOCAL_GZIP_STREAM
#include "GzipStream.cpp"
#undef FEXWASM_LIBZ_LOCAL_GZIP_STREAM

#include "thunkgen_host_libz.inl"

static_assert(sizeof(uLong) == sizeof(std::size_t));
static_assert(sizeof(uLongf) == sizeof(uLong));
static_assert(sizeof(uInt) == sizeof(uint32_t));
static_assert(sizeof(z_size_t) == sizeof(uint64_t));
static_assert(sizeof(voidpf) == sizeof(uint64_t));
static_assert(sizeof(z_off_t) == sizeof(int64_t));
static_assert(std::is_same_v<uLong, uLongf>);

namespace {
struct FreeBytes {
  void operator()(Bytef* Buffer) const noexcept {
    std::free(Buffer);
  }
};

using OwnedBytes = std::unique_ptr<Bytef, FreeBytes>;

OwnedBytes AllocateBytes(uLong Size) noexcept {
  if (Size == 0) {
    return {};
  }
  return OwnedBytes{static_cast<Bytef*>(std::malloc(static_cast<std::size_t>(Size)))};
}

bool ReadAndClearLength(guest_layout<uLongf*> GuestLength, uLongf* Capacity) {
  if (!FEXWasmReadThunkArguments(Capacity, GuestLength.data, sizeof(*Capacity))) {
    return false;
  }

  uint64_t ValidatedAddress {};
  if (!FEXWasmValidateThunkResultRange(GuestLength.data, 0, sizeof(*Capacity), &ValidatedAddress)) {
    return false;
  }

  const uLongf Zero {};
  return FEXWasmWriteThunkResult(ValidatedAddress, &Zero, sizeof(Zero));
}

bool ReadInput(guest_layout<const Bytef*> GuestInput, uLong InputSize, OwnedBytes* Input) {
  if (InputSize == 0) {
    Input->reset();
    return true;
  }

  *Input = AllocateBytes(InputSize);
  if (!*Input) {
    return false;
  }
  return FEXWasmReadThunkArguments(Input->get(), GuestInput.data, static_cast<std::size_t>(InputSize));
}

bool WriteOutput(guest_layout<Bytef*> GuestOutput, const Bytef* Output, uLongf OutputSize) {
  if (OutputSize == 0) {
    return true;
  }
  return FEXWasmWriteThunkResult(GuestOutput.data, Output, static_cast<std::size_t>(OutputSize));
}

using ChecksumFunction = uLong (*)(uLong, const Bytef*, z_size_t);

uLong ChecksumGuestInput(uLong Initial, guest_layout<const Bytef*> GuestInput, z_size_t InputSize,
                         ChecksumFunction Checksum) {
  // Both zlib checksum functions use NULL as a reset request and do not read
  // the buffer in that case. Preserve that API meaning without touching the
  // guest address. For a non-NULL zero-length buffer, pass a local non-NULL
  // pointer so the caller's seed is preserved rather than reset.
  if (GuestInput.data == 0) {
    // The pinned Adler implementation tests len == 1 before testing for NULL.
    return Checksum(Initial, nullptr, 0);
  }

  std::array<Bytef, 4096> Buffer {};
  if (InputSize == 0) {
    return Checksum(Initial, Buffer.data(), 0);
  }

  uLong Result = Initial;
  for (z_size_t Offset = 0; Offset < InputSize;) {
    if (Offset > std::numeric_limits<uint64_t>::max() - GuestInput.data) {
      // Reuse the normal guest read-fault path rather than wrapping the guest
      // pointer and accidentally reading from a low address.
      Bytef InvalidByte {};
      (void)FEXWasmReadThunkArguments(&InvalidByte, std::numeric_limits<uint64_t>::max(), 1);
      return Result;
    }

    const z_size_t ChunkSize = std::min<z_size_t>(InputSize - Offset, Buffer.size());
    if (!FEXWasmReadThunkArguments(Buffer.data(), GuestInput.data + Offset, ChunkSize)) {
      return Result;
    }
    Result = Checksum(Result, Buffer.data(), ChunkSize);
    Offset += ChunkSize;
  }
  return Result;
}
} // namespace

static uLong fexfn_impl_libz_zlibCompileFlags() {
  return ::zlibCompileFlags();
}

static int fexfn_impl_libz_FEXWasmZlibVersionBridge(uint64_t GuestOutput, uint64_t Capacity) {
  const char* Version = ::zlibVersion();
  const std::size_t Length = std::strlen(Version);
  if (Length >= Capacity) {
    return Z_BUF_ERROR;
  }
  return FEXWasmWriteThunkResult(GuestOutput, Version, Length + 1) ? Z_OK : Z_STREAM_ERROR;
}

static uLong fexfn_impl_libz_compressBound(uLong SourceSize) {
  return ::compressBound(SourceSize);
}

static uLong fexfn_impl_libz_crc32(uLong Crc, guest_layout<const Bytef*> GuestInput, uInt InputSize) {
  return ChecksumGuestInput(Crc, GuestInput, InputSize, ::crc32_z);
}

static uLong fexfn_impl_libz_adler32(uLong Adler, guest_layout<const Bytef*> GuestInput, uInt InputSize) {
  return ChecksumGuestInput(Adler, GuestInput, InputSize, ::adler32_z);
}

static uLong fexfn_impl_libz_crc32_z(uLong Crc, guest_layout<const Bytef*> GuestInput, z_size_t InputSize) {
  return ChecksumGuestInput(Crc, GuestInput, InputSize, ::crc32_z);
}

static uLong fexfn_impl_libz_adler32_z(uLong Adler, guest_layout<const Bytef*> GuestInput, z_size_t InputSize) {
  return ChecksumGuestInput(Adler, GuestInput, InputSize, ::adler32_z);
}

static uLong fexfn_impl_libz_crc32_combine(uLong First, uLong Second, z_off_t SecondLength) {
  return ::crc32_combine(First, Second, SecondLength);
}

static uLong fexfn_impl_libz_crc32_combine64(uLong First, uLong Second, z_off64_t SecondLength) {
  return ::crc32_combine64(First, Second, SecondLength);
}

static uLong fexfn_impl_libz_crc32_combine_gen(z_off_t SecondLength) {
  return ::crc32_combine_gen(SecondLength);
}

static uLong fexfn_impl_libz_crc32_combine_gen64(z_off64_t SecondLength) {
  return ::crc32_combine_gen64(SecondLength);
}

static uLong fexfn_impl_libz_crc32_combine_op(uLong First, uLong Second, uLong Operator) {
  return ::crc32_combine_op(First, Second, Operator);
}

static uLong fexfn_impl_libz_adler32_combine(uLong First, uLong Second, z_off_t SecondLength) {
  return ::adler32_combine(First, Second, SecondLength);
}

static uLong fexfn_impl_libz_adler32_combine64(uLong First, uLong Second, z_off64_t SecondLength) {
  return ::adler32_combine64(First, Second, SecondLength);
}

static int fexfn_impl_libz_compress2(guest_layout<Bytef*> GuestOutput,
                                     guest_layout<uLongf*> GuestOutputSize,
                                     guest_layout<const Bytef*> GuestInput,
                                     uLong InputSize,
                                     int Level) {
  uLongf OutputCapacity {};
  if (!ReadAndClearLength(GuestOutputSize, &OutputCapacity)) {
    return Z_STREAM_ERROR;
  }

  // deflateInit rejects an invalid level before reading either data pointer.
  // Preserve that ordering after compress2's mandatory *destLen = 0 update.
  if (Level != Z_DEFAULT_COMPRESSION && (Level < Z_NO_COMPRESSION || Level > Z_BEST_COMPRESSION)) {
    return Z_STREAM_ERROR;
  }

  // zlib checks next_out and then next_in (when avail_in is nonzero) before
  // it checks avail_out or reads either buffer. Keep those NULL cases inside
  // zlib so a NULL guest pointer returns its real status instead of becoming
  // a guest-memory fault. A non-NULL destination with zero capacity must also
  // stay non-NULL: deflate reports Z_BUF_ERROR for it, but Z_STREAM_ERROR for
  // a NULL destination.
  if (GuestOutput.data == 0 || OutputCapacity == 0 || (InputSize != 0 && GuestInput.data == 0)) {
    Bytef DummyOutput {};
    Bytef DummyInput {};
    Bytef* LocalOutput = GuestOutput.data == 0 ? nullptr : &DummyOutput;
    const Bytef* LocalInput = GuestInput.data == 0 ? nullptr : &DummyInput;
    uLongf Produced = OutputCapacity;
    const int Result = ::compress2(LocalOutput, &Produced, LocalInput, InputSize, Level);
    if (Produced > OutputCapacity) {
      return Z_STREAM_ERROR;
    }
    if (!FEXWasmWriteThunkResult(GuestOutputSize.data, &Produced, sizeof(Produced))) {
      return Z_STREAM_ERROR;
    }
    return Result;
  }

  OwnedBytes Input;
  if (!ReadInput(GuestInput, InputSize, &Input)) {
    return Z_MEM_ERROR;
  }

  OwnedBytes Output = AllocateBytes(OutputCapacity);
  if (OutputCapacity != 0 && !Output) {
    return Z_MEM_ERROR;
  }

  uLongf Produced = OutputCapacity;
  const int Result = ::compress2(Output.get(), &Produced, Input.get(), InputSize, Level);
  if (Produced > OutputCapacity) {
    return Z_STREAM_ERROR;
  }

  if (!WriteOutput(GuestOutput, Output.get(), Produced)) {
    return Z_STREAM_ERROR;
  }
  if (!FEXWasmWriteThunkResult(GuestOutputSize.data, &Produced, sizeof(Produced))) {
    return Z_STREAM_ERROR;
  }
  return Result;
}

static int fexfn_impl_libz_uncompress(guest_layout<Bytef*> GuestOutput,
                                      guest_layout<uLongf*> GuestOutputSize,
                                      guest_layout<const Bytef*> GuestInput,
                                      uLong InputSize) {
  uLongf OutputCapacity {};
  if (!FEXWasmReadThunkArguments(&OutputCapacity, GuestOutputSize.data, sizeof(OutputCapacity))) {
    return Z_DATA_ERROR;
  }

  // zlib's uncompress2 does not write *destLen when the initial capacity is
  // zero; in that case it uses its private one-byte buffer for validation.
  if (OutputCapacity != 0) {
    uint64_t ValidatedAddress {};
    if (!FEXWasmValidateThunkResultRange(GuestOutputSize.data, 0, sizeof(OutputCapacity), &ValidatedAddress)) {
      return Z_DATA_ERROR;
    }
    const uLongf Zero {};
    if (!FEXWasmWriteThunkResult(ValidatedAddress, &Zero, sizeof(Zero))) {
      return Z_DATA_ERROR;
    }
  }

  // inflate checks next_out before next_in. For either NULL-with-data case,
  // call zlib with local dummy storage so its own validation returns
  // Z_STREAM_ERROR without dereferencing guest memory. When capacity is zero,
  // uncompress deliberately substitutes its private one-byte buffer, so a
  // NULL guest destination remains valid and is not handled here.
  if ((OutputCapacity != 0 && GuestOutput.data == 0) || (InputSize != 0 && GuestInput.data == 0)) {
    Bytef DummyOutput {};
    Bytef DummyInput {};
    Bytef* LocalOutput = GuestOutput.data == 0 ? nullptr : &DummyOutput;
    const Bytef* LocalInput = GuestInput.data == 0 ? nullptr : &DummyInput;
    uLongf Produced = OutputCapacity;
    const int Result = ::uncompress(LocalOutput, &Produced, LocalInput, InputSize);
    if (Produced > OutputCapacity) {
      return Z_DATA_ERROR;
    }
    if (OutputCapacity != 0 && !FEXWasmWriteThunkResult(GuestOutputSize.data, &Produced, sizeof(Produced))) {
      return Z_DATA_ERROR;
    }
    return Result;
  }

  OwnedBytes Input;
  if (!ReadInput(GuestInput, InputSize, &Input)) {
    return Z_MEM_ERROR;
  }

  OwnedBytes Output = AllocateBytes(OutputCapacity);
  if (OutputCapacity != 0 && !Output) {
    return Z_MEM_ERROR;
  }

  uLongf Produced = OutputCapacity;
  const int Result = ::uncompress(Output.get(), &Produced, Input.get(), InputSize);
  if (Produced > OutputCapacity) {
    return Z_DATA_ERROR;
  }

  if (!WriteOutput(GuestOutput, Output.get(), Produced)) {
    return Z_DATA_ERROR;
  }
  if (OutputCapacity != 0 && !FEXWasmWriteThunkResult(GuestOutputSize.data, &Produced, sizeof(Produced))) {
    return Z_DATA_ERROR;
  }
  return Result;
}

static int fexfn_impl_libz_uncompress2(guest_layout<Bytef*> GuestOutput,
                                       guest_layout<uLongf*> GuestOutputSize,
                                       guest_layout<const Bytef*> GuestInput,
                                       guest_layout<uLong*> GuestInputSize) {
  // uncompress2 reads sourceLen before destLen. Keep that order, including
  // when the two guest length pointers alias.
  uLong InputCapacity {};
  if (!FEXWasmReadThunkArguments(&InputCapacity, GuestInputSize.data, sizeof(InputCapacity))) {
    return Z_DATA_ERROR;
  }

  uLongf OutputCapacity {};
  if (!FEXWasmReadThunkArguments(&OutputCapacity, GuestOutputSize.data, sizeof(OutputCapacity))) {
    return Z_DATA_ERROR;
  }

  // zlib clears destLen only when the caller's output capacity is nonzero.
  // At zero capacity, it substitutes an internal byte and leaves destLen
  // untouched while still writing sourceLen after inflate.
  if (OutputCapacity != 0) {
    uint64_t ValidatedAddress {};
    if (!FEXWasmValidateThunkResultRange(GuestOutputSize.data, 0, sizeof(OutputCapacity), &ValidatedAddress)) {
      return Z_DATA_ERROR;
    }
    const uLongf Zero {};
    if (!FEXWasmWriteThunkResult(ValidatedAddress, &Zero, sizeof(Zero))) {
      return Z_DATA_ERROR;
    }
  }

  const bool LengthsAlias = GuestInputSize.data == GuestOutputSize.data;
  const bool MustDelegateWithoutInputSnapshot =
    (OutputCapacity != 0 && GuestOutput.data == 0) ||
    (InputCapacity != 0 && GuestInput.data == 0);

  OwnedBytes Output;
  OwnedBytes Input;
  Bytef DummyOutput {};
  Bytef DummyInput {};

  Bytef* LocalOutput {};
  if (OutputCapacity != 0) {
    if (GuestOutput.data == 0) {
      // inflate checks next_out before next_in. Do not read a potentially bad
      // source pointer when zlib will return Z_STREAM_ERROR for this output.
      LocalOutput = nullptr;
    } else if (MustDelegateWithoutInputSnapshot) {
      // For a NULL source with nonzero length, keep next_out non-NULL so the
      // real inflate validation reaches next_in and reports zlib's status.
      LocalOutput = &DummyOutput;
    } else {
      Output = AllocateBytes(OutputCapacity);
      if (!Output) {
        return Z_MEM_ERROR;
      }
      LocalOutput = Output.get();
    }
  }

  const Bytef* LocalInput {};
  if (GuestInput.data == 0) {
    LocalInput = nullptr;
  } else if (InputCapacity == 0 || MustDelegateWithoutInputSnapshot) {
    // With no available input, inflate does not dereference next_in. In the
    // output-NULL case, a local pointer preserves validation order without
    // touching the guest source.
    LocalInput = &DummyInput;
  } else {
    if (!ReadInput(GuestInput, InputCapacity, &Input)) {
      return Z_MEM_ERROR;
    }
    LocalInput = Input.get();
  }

  uLongf Produced = OutputCapacity;
  uLong SourceRemaining = InputCapacity;
  int Result {};
  if (LengthsAlias) {
    // uncompress2 reads sourceLen, then clears *destLen, later updates
    // *sourceLen, and finally writes *destLen for a nonzero output capacity.
    // A shared local preserves those exact alias effects and final value.
    uLong SharedLength = InputCapacity;
    Result = ::uncompress2(LocalOutput, &SharedLength, LocalInput, &SharedLength);
    Produced = SharedLength;
    SourceRemaining = SharedLength;
  } else {
    Result = ::uncompress2(LocalOutput, &Produced, LocalInput, &SourceRemaining);
  }

  if (OutputCapacity != 0 && GuestOutput.data != 0 && Produced > OutputCapacity) {
    return Z_DATA_ERROR;
  }

  // zlib writes output before updating sourceLen, then destLen. Keep that
  // order and only publish bytes actually produced.
  if (OutputCapacity != 0 && GuestOutput.data != 0 && Produced != 0 &&
      !WriteOutput(GuestOutput, Output.get(), Produced)) {
    return Z_DATA_ERROR;
  }

  if (!FEXWasmWriteThunkResult(GuestInputSize.data, &SourceRemaining, sizeof(SourceRemaining))) {
    return Z_DATA_ERROR;
  }
  if (!LengthsAlias && OutputCapacity != 0 &&
      !FEXWasmWriteThunkResult(GuestOutputSize.data, &Produced, sizeof(Produced))) {
    return Z_DATA_ERROR;
  }
  return Result;
}

static uint64_t fexfn_impl_libz_FEXWasmInflateInit2WithAllocatorBridge(uint64_t GuestStream, int WindowBits,
                                                           uint64_t GuestVersion, int StreamSize,
                                                           uint64_t GuestDefaultAllocate,
                                                           uint64_t GuestDefaultFree,
                                                           uint64_t AllocateUnpacker, uint64_t FreeUnpacker) {
  return FEXWasm::LibZInternal::InflateStreamInit2Result(
    GuestStream, WindowBits, GuestVersion, StreamSize,
    GuestDefaultAllocate, GuestDefaultFree, AllocateUnpacker, FreeUnpacker);
}

static uint64_t fexfn_impl_libz_FEXWasmInflateRunBridge(uint64_t GuestStream, int Flush) {
  return FEXWasm::LibZInternal::InflateStreamRunResult(GuestStream, Flush);
}

static uint64_t fexfn_impl_libz_FEXWasmInflateBackInitBridge(
  uint64_t Stream, int WindowBits, uint64_t Window, uint64_t Version, int StreamSize,
  uint64_t Allocate, uint64_t Free, uint64_t AllocateUnpacker, uint64_t FreeUnpacker) {
  return FEXWasm::LibZInternal::InflateBackInitResult(
    Stream, WindowBits, Window, Version, StreamSize, Allocate, Free, AllocateUnpacker, FreeUnpacker);
}

static uint64_t fexfn_impl_libz_FEXWasmInflateBackRunBridge(
  uint64_t Stream, uint64_t In, uint64_t InDesc, uint64_t Out, uint64_t OutDesc,
  uint64_t InputUnpacker, uint64_t OutputUnpacker) {
  return FEXWasm::LibZInternal::InflateBackRunResult(Stream, In, InDesc, Out, OutDesc, InputUnpacker, OutputUnpacker);
}

static uint64_t fexfn_impl_libz_FEXWasmInflateBackEndBridge(uint64_t Stream) {
  return FEXWasm::LibZInternal::InflateBackEndResult(Stream);
}

static int fexfn_impl_libz_FEXWasmInflateGetHeaderBridge(uint64_t GuestStream, uint64_t GuestHeader) {
  return FEXWasm::LibZInternal::InflateStreamGetHeader(GuestStream, GuestHeader);
}

static uint64_t fexfn_impl_libz_FEXWasmInflateSyncBridge(uint64_t GuestStream) {
  return FEXWasm::LibZInternal::InflateStreamSyncResult(GuestStream);
}

static int fexfn_impl_libz_FEXWasmInflateSyncPointBridge(uint64_t GuestStream) {
  return FEXWasm::LibZInternal::InflateStreamSyncPointResult(GuestStream);
}

static int fexfn_impl_libz_FEXWasmInflatePrimeBridge(uint64_t GuestStream, int Bits, int Value) {
  return FEXWasm::LibZInternal::InflateStreamPrimeResult(GuestStream, Bits, Value);
}

static int fexfn_impl_libz_FEXWasmInflateValidateBridge(uint64_t GuestStream, int Check) {
  return FEXWasm::LibZInternal::InflateStreamValidate(GuestStream, Check);
}

static int fexfn_impl_libz_FEXWasmInflateUndermineBridge(uint64_t GuestStream, int Subvert) {
  return FEXWasm::LibZInternal::InflateStreamUndermine(GuestStream, Subvert);
}

static uint64_t fexfn_impl_libz_FEXWasmInflateCodesUsedBridge(uint64_t GuestStream) {
  return FEXWasm::LibZInternal::InflateStreamCodesUsed(GuestStream);
}

static int64_t fexfn_impl_libz_FEXWasmInflateMarkBridge(uint64_t GuestStream) {
  return FEXWasm::LibZInternal::InflateStreamMarkResult(GuestStream);
}

static uint64_t fexfn_impl_libz_FEXWasmInflateEndBridge(uint64_t GuestStream) {
  return FEXWasm::LibZInternal::InflateStreamEndResult(GuestStream);
}

static uint64_t fexfn_impl_libz_FEXWasmInflateResetBridge(uint64_t GuestStream) {
  return FEXWasm::LibZInternal::InflateStreamResetResult(GuestStream);
}

static uint64_t fexfn_impl_libz_FEXWasmInflateResetKeepBridge(uint64_t GuestStream) {
  return FEXWasm::LibZInternal::InflateStreamResetKeepResult(GuestStream);
}

static uint64_t fexfn_impl_libz_FEXWasmInflateReset2Bridge(uint64_t GuestStream, int WindowBits) {
  return FEXWasm::LibZInternal::InflateStreamReset2Result(GuestStream, WindowBits);
}

static uint64_t fexfn_impl_libz_FEXWasmInflateSetDictionaryBridge(
  uint64_t GuestStream, uint64_t GuestDictionary, uint32_t DictionaryLength) {
  return FEXWasm::LibZInternal::InflateStreamSetDictionaryResult(
    GuestStream, GuestDictionary, DictionaryLength);
}

static uint64_t fexfn_impl_libz_FEXWasmInflateGetDictionaryBridge(
  uint64_t GuestStream, uint64_t GuestDictionary, uint64_t GuestDictionaryLength) {
  return FEXWasm::LibZInternal::InflateStreamGetDictionaryResult(
    GuestStream, GuestDictionary, GuestDictionaryLength);
}

static uint64_t fexfn_impl_libz_FEXWasmInflateCopyBridge(
  uint64_t GuestDestination, uint64_t GuestSource) {
  return FEXWasm::LibZInternal::InflateStreamCopyResult(GuestDestination, GuestSource);
}

static uint64_t fexfn_impl_libz_FEXWasmDeflateInit2WithAllocatorBridge(
  uint64_t GuestStream, int Level, int Method, int WindowBits,
  int MemoryLevel, int Strategy, uint64_t GuestVersion, int StreamSize,
  uint64_t GuestDefaultAllocate, uint64_t GuestDefaultFree,
  uint64_t AllocateUnpacker, uint64_t FreeUnpacker) {
  return FEXWasm::LibZInternal::DeflateStreamInit2Result(
    GuestStream, Level, Method, WindowBits, MemoryLevel, Strategy,
    GuestVersion, StreamSize, GuestDefaultAllocate, GuestDefaultFree, AllocateUnpacker, FreeUnpacker);
}

static uint64_t fexfn_impl_libz_FEXWasmDeflateRunBridge(uint64_t GuestStream, int Flush) {
  return FEXWasm::LibZInternal::DeflateStreamRunResult(GuestStream, Flush);
}

static uint64_t fexfn_impl_libz_FEXWasmDeflateParamsBridge(
  uint64_t GuestStream, int Level, int Strategy) {
  return FEXWasm::LibZInternal::DeflateStreamParamsResult(GuestStream, Level, Strategy);
}

static uLong fexfn_impl_libz_FEXWasmDeflateBoundBridge(uint64_t GuestStream, uLong SourceLength) {
  return FEXWasm::LibZInternal::DeflateStreamBound(GuestStream, SourceLength);
}

static int fexfn_impl_libz_FEXWasmDeflatePendingBridge(
  uint64_t GuestStream, uint64_t GuestPending, uint64_t GuestBits) {
  return FEXWasm::LibZInternal::DeflateStreamPending(GuestStream, GuestPending, GuestBits);
}

static int fexfn_impl_libz_FEXWasmDeflateTuneBridge(
  uint64_t GuestStream, int GoodLength, int MaxLazy, int NiceLength, int MaxChain) {
  return FEXWasm::LibZInternal::DeflateStreamTune(GuestStream, GoodLength, MaxLazy, NiceLength, MaxChain);
}

static int fexfn_impl_libz_FEXWasmDeflatePrimeBridge(uint64_t GuestStream, int Bits, int Value) {
  return FEXWasm::LibZInternal::DeflateStreamPrime(GuestStream, Bits, Value);
}

static int fexfn_impl_libz_FEXWasmDeflateSetHeaderBridge(uint64_t GuestStream, uint64_t GuestHeader) {
  return FEXWasm::LibZInternal::DeflateStreamSetHeader(GuestStream, GuestHeader);
}

static uint64_t fexfn_impl_libz_FEXWasmDeflateEndBridge(uint64_t GuestStream) {
  return FEXWasm::LibZInternal::DeflateStreamEndResult(GuestStream);
}

static uint64_t fexfn_impl_libz_FEXWasmDeflateResetBridge(uint64_t GuestStream) {
  return FEXWasm::LibZInternal::DeflateStreamResetResult(GuestStream);
}

static uint64_t fexfn_impl_libz_FEXWasmDeflateResetKeepBridge(uint64_t GuestStream) {
  return FEXWasm::LibZInternal::DeflateStreamResetKeepResult(GuestStream);
}

static uint64_t fexfn_impl_libz_FEXWasmDeflateSetDictionaryBridge(
  uint64_t GuestStream, uint64_t GuestDictionary, uint32_t DictionaryLength) {
  return FEXWasm::LibZInternal::DeflateStreamSetDictionaryResult(
    GuestStream, GuestDictionary, DictionaryLength);
}

static uint64_t fexfn_impl_libz_FEXWasmDeflateGetDictionaryBridge(
  uint64_t GuestStream, uint64_t GuestDictionary, uint64_t GuestDictionaryLength) {
  return FEXWasm::LibZInternal::DeflateStreamGetDictionaryResult(
    GuestStream, GuestDictionary, GuestDictionaryLength);
}

static uint64_t fexfn_impl_libz_FEXWasmDeflateCopyBridge(
  uint64_t GuestDestination, uint64_t GuestSource) {
  return FEXWasm::LibZInternal::DeflateStreamCopyResult(GuestDestination, GuestSource);
}

static int fexfn_impl_libz_FEXWasmGzipOpenBridge(uint64_t GuestFile, int FD,
                                                  uint64_t GuestMode) {
  return FEXWasm::LibZInternal::GzipStreamOpenResult(GuestFile, FD, GuestMode);
}

static int fexfn_impl_libz_FEXWasmGzipReadBridge(uint64_t GuestFile,
                                                  uint64_t GuestBuffer,
                                                  unsigned Length) {
  return FEXWasm::LibZInternal::GzipStreamReadResult(GuestFile, GuestBuffer, Length);
}

static int fexfn_impl_libz_FEXWasmGzipWriteBridge(uint64_t GuestFile,
                                                   uint64_t GuestBuffer,
                                                   unsigned Length) {
  return FEXWasm::LibZInternal::GzipStreamWriteResult(GuestFile, GuestBuffer, Length);
}

static uint64_t fexfn_impl_libz_FEXWasmGzipReadItemsBridge(
  uint64_t GuestFile, uint64_t GuestBuffer, uint64_t Size, uint64_t Items) {
  return FEXWasm::LibZInternal::GzipStreamReadItemsResult(GuestFile, GuestBuffer, Size, Items);
}

static uint64_t fexfn_impl_libz_FEXWasmGzipWriteItemsBridge(
  uint64_t GuestFile, uint64_t GuestBuffer, uint64_t Size, uint64_t Items) {
  return FEXWasm::LibZInternal::GzipStreamWriteItemsResult(GuestFile, GuestBuffer, Size, Items);
}

static int fexfn_impl_libz_FEXWasmGzipPutSBridge(uint64_t GuestFile, uint64_t GuestString) {
  return FEXWasm::LibZInternal::GzipStreamPutSResult(GuestFile, GuestString);
}

static int fexfn_impl_libz_FEXWasmGzipGetSBridge(
  uint64_t GuestFile, uint64_t GuestBuffer, int Length) {
  return FEXWasm::LibZInternal::GzipStreamGetSResult(GuestFile, GuestBuffer, Length);
}

static int64_t fexfn_impl_libz_FEXWasmGzipPrintfPrepareBridge(
  uint64_t GuestFile, uint64_t GuestSessionToken) {
  return FEXWasm::LibZInternal::GzipStreamPrintfPrepareResult(
    GuestFile, GuestSessionToken);
}

static int fexfn_impl_libz_FEXWasmGzipPrintfFinishBridge(
  uint64_t GuestFile, uint64_t SessionToken, uint64_t GuestBytes, uint32_t Length) {
  return FEXWasm::LibZInternal::GzipStreamPrintfFinishResult(
    GuestFile, SessionToken, GuestBytes, Length);
}

static int fexfn_impl_libz_FEXWasmGzipPrintfOutOfMemoryBridge(
  uint64_t GuestFile, uint64_t SessionToken) {
  return FEXWasm::LibZInternal::GzipStreamPrintfOutOfMemoryResult(
    GuestFile, SessionToken);
}

static int fexfn_impl_libz_FEXWasmGzipBufferBridge(uint64_t GuestFile, unsigned Size) {
  return FEXWasm::LibZInternal::GzipStreamBufferResult(GuestFile, Size);
}

static int fexfn_impl_libz_FEXWasmGzipSetParamsBridge(
  uint64_t GuestFile, int Level, int Strategy) {
  return FEXWasm::LibZInternal::GzipStreamSetParamsResult(GuestFile, Level, Strategy);
}

static int fexfn_impl_libz_FEXWasmGzipDirectBridge(uint64_t GuestFile) {
  return FEXWasm::LibZInternal::GzipStreamDirectResult(GuestFile);
}

static int fexfn_impl_libz_FEXWasmGzipFlushBridge(uint64_t GuestFile, int Flush) {
  return FEXWasm::LibZInternal::GzipStreamFlushResult(GuestFile, Flush);
}

static int fexfn_impl_libz_FEXWasmGzipGetCBridge(uint64_t GuestFile) {
  return FEXWasm::LibZInternal::GzipStreamGetCResult(GuestFile);
}

static int fexfn_impl_libz_FEXWasmGzipUngetCBridge(uint64_t GuestFile, int Character) {
  return FEXWasm::LibZInternal::GzipStreamUngetCResult(GuestFile, Character);
}

static int fexfn_impl_libz_FEXWasmGzipPutCBridge(uint64_t GuestFile, int Character) {
  return FEXWasm::LibZInternal::GzipStreamPutCResult(GuestFile, Character);
}

static int64_t fexfn_impl_libz_FEXWasmGzipSeekBridge(
  uint64_t GuestFile, int64_t Offset, int Whence) {
  return FEXWasm::LibZInternal::GzipStreamSeekResult(GuestFile, Offset, Whence);
}

static int64_t fexfn_impl_libz_FEXWasmGzipTellBridge(uint64_t GuestFile) {
  return FEXWasm::LibZInternal::GzipStreamTellResult(GuestFile);
}

static int64_t fexfn_impl_libz_FEXWasmGzipOffsetBridge(uint64_t GuestFile) {
  return FEXWasm::LibZInternal::GzipStreamOffsetResult(GuestFile);
}

static int fexfn_impl_libz_FEXWasmGzipEofBridge(uint64_t GuestFile) {
  return FEXWasm::LibZInternal::GzipStreamEofResult(GuestFile);
}

static void fexfn_impl_libz_FEXWasmGzipClearErrorBridge(uint64_t GuestFile) {
  FEXWasm::LibZInternal::GzipStreamClearErrorResult(GuestFile);
}

static int fexfn_impl_libz_FEXWasmGzipRewindBridge(uint64_t GuestFile) {
  return FEXWasm::LibZInternal::GzipStreamRewindResult(GuestFile);
}

static int fexfn_impl_libz_FEXWasmGzipErrorBeginBridge(
  uint64_t GuestFile, uint64_t GuestErrnum, uint64_t GuestQueryResult) {
  return FEXWasm::LibZInternal::GzipStreamErrorBeginResult(
    GuestFile, GuestErrnum, GuestQueryResult);
}

static int fexfn_impl_libz_FEXWasmGzipErrorCopyBridge(
  uint64_t GuestFile, uint64_t SnapshotToken, uint64_t GuestMessage,
  uint64_t MessageLength) {
  return FEXWasm::LibZInternal::GzipStreamErrorCopyResult(
    GuestFile, SnapshotToken, GuestMessage, MessageLength);
}

static uint64_t fexfn_impl_libz_FEXWasmGzipCloseBridge(uint64_t GuestFile) {
  return FEXWasm::LibZInternal::GzipStreamCloseResult(GuestFile);
}

static uint64_t fexfn_impl_libz_FEXWasmGzipCloseReadBridge(uint64_t GuestFile) {
  return FEXWasm::LibZInternal::GzipStreamCloseReadResult(GuestFile);
}

static uint64_t fexfn_impl_libz_FEXWasmGzipCloseWriteBridge(uint64_t GuestFile) {
  return FEXWasm::LibZInternal::GzipStreamCloseWriteResult(GuestFile);
}

extern "C" ExportEntry* fexthunks_exports_libz() {
  return exports;
}
