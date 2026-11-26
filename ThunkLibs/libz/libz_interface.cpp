// SPDX-License-Identifier: MIT
#include "ChecksumCombine.h"

#include <common/GeneratorInterface.h>

#include <cstdint>

template<auto>
struct fex_gen_config {};

template<typename>
struct fex_gen_type {};

template<auto, int, typename = void>
struct fex_gen_param {};

using CompressBound = uLong (*)(uLong);
using ZlibCompileFlags = uLong (*)();
using Compress2 = int (*)(Bytef*, uLongf*, const Bytef*, uLong, int);
using Uncompress = int (*)(Bytef*, uLongf*, const Bytef*, uLong);
using Uncompress2 = int (*)(Bytef*, uLongf*, const Bytef*, uLong*);
using Crc32 = uLong (*)(uLong, const Bytef*, uInt);
using Adler32 = uLong (*)(uLong, const Bytef*, uInt);
using ChecksumSize = uLong (*)(uLong, const Bytef*, z_size_t);
using ZlibVersionBridge = int (*)(uint64_t, uint64_t);
using InflateInit2WithAllocatorBridge = uint64_t (*)(uint64_t, int, uint64_t, int,
                                                      uint64_t, uint64_t, uint64_t, uint64_t);
using InflateRunBridge = uint64_t (*)(uint64_t, int);
using InflateGetHeaderBridge = int (*)(uint64_t, uint64_t);
using InflateSyncBridge = uint64_t (*)(uint64_t);
using InflateSyncPointBridge = int (*)(uint64_t);
using InflatePrimeBridge = int (*)(uint64_t, int, int);
using InflateValidateBridge = int (*)(uint64_t, int);
using InflateUndermineBridge = int (*)(uint64_t, int);
using InflateCodesUsedBridge = uint64_t (*)(uint64_t);
using InflateMarkBridge = int64_t (*)(uint64_t);
using InflateEndBridge = uint64_t (*)(uint64_t);
using InflateResetBridge = uint64_t (*)(uint64_t);
using InflateReset2Bridge = uint64_t (*)(uint64_t, int);
using InflateSetDictionaryBridge = uint64_t (*)(uint64_t, uint64_t, uint32_t);
using InflateGetDictionaryBridge = uint64_t (*)(uint64_t, uint64_t, uint64_t);
using InflateCopyBridge = uint64_t (*)(uint64_t, uint64_t);
using DeflateInit2WithAllocatorBridge = uint64_t (*)(uint64_t, int, int, int, int, int, uint64_t, int,
                                                      uint64_t, uint64_t, uint64_t, uint64_t);
using DeflateParamsBridge = uint64_t (*)(uint64_t, int, int);
using DeflateBoundBridge = uLong (*)(uint64_t, uLong);
using DeflatePendingBridge = int (*)(uint64_t, uint64_t, uint64_t);
using DeflateTuneBridge = int (*)(uint64_t, int, int, int, int);
using DeflatePrimeBridge = int (*)(uint64_t, int, int);
using DeflateSetHeaderBridge = int (*)(uint64_t, uint64_t);
using DeflateRunBridge = uint64_t (*)(uint64_t, int);
using DeflateEndBridge = uint64_t (*)(uint64_t);
using DeflateResetBridge = uint64_t (*)(uint64_t);
using DeflateResetKeepBridge = uint64_t (*)(uint64_t);
using DeflateSetDictionaryBridge = uint64_t (*)(uint64_t, uint64_t, uint32_t);
using DeflateGetDictionaryBridge = uint64_t (*)(uint64_t, uint64_t, uint64_t);
using DeflateCopyBridge = uint64_t (*)(uint64_t, uint64_t);
using GzipOpenBridge = int (*)(uint64_t, int, uint64_t);
using GzipReadBridge = int (*)(uint64_t, uint64_t, unsigned);
using GzipWriteBridge = int (*)(uint64_t, uint64_t, unsigned);
using GzipItemsBridge = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t);
using GzipPutSBridge = int (*)(uint64_t, uint64_t);
using GzipGetSBridge = int (*)(uint64_t, uint64_t, int);
using GzipPrintfPrepareBridge = int64_t (*)(uint64_t, uint64_t);
using GzipPrintfFinishBridge = int (*)(uint64_t, uint64_t, uint64_t, uint32_t);
using GzipPrintfOutOfMemoryBridge = int (*)(uint64_t, uint64_t);
using GzipBufferBridge = int (*)(uint64_t, unsigned);
using GzipSetParamsBridge = int (*)(uint64_t, int, int);
using GzipDirectBridge = int (*)(uint64_t);
using GzipFlushBridge = int (*)(uint64_t, int);
using GzipGetCBridge = int (*)(uint64_t);
using GzipPutCBridge = int (*)(uint64_t, int);
using GzipUngetCBridge = int (*)(uint64_t, int);
using GzipSeekBridge = int64_t (*)(uint64_t, int64_t, int);
using GzipTellBridge = int64_t (*)(uint64_t);
using GzipOffsetBridge = int64_t (*)(uint64_t);
using GzipEofBridge = int (*)(uint64_t);
using GzipClearErrorBridge = void (*)(uint64_t);
using GzipRewindBridge = int (*)(uint64_t);
using GzipErrorBeginBridge = int (*)(uint64_t, uint64_t, uint64_t);
using GzipErrorCopyBridge = int (*)(uint64_t, uint64_t, uint64_t, uint64_t);
using GzipCloseBridge = uint64_t (*)(uint64_t);
using GzipCloseReadBridge = uint64_t (*)(uint64_t);
using GzipCloseWriteBridge = uint64_t (*)(uint64_t);

extern "C" int FEXWasmZlibVersionBridge(uint64_t GuestOutput, uint64_t Capacity);
extern "C" uint64_t FEXWasmInflateInit2WithAllocatorBridge(
  uint64_t GuestStream, int WindowBits, uint64_t GuestVersion, int StreamSize,
  uint64_t GuestDefaultAllocate, uint64_t GuestDefaultFree,
  uint64_t GuestAllocateUnpacker, uint64_t GuestFreeUnpacker);
extern "C" uint64_t FEXWasmInflateRunBridge(uint64_t GuestStream, int Flush);
extern "C" uint64_t FEXWasmInflateBackInitBridge(
  uint64_t Stream, int WindowBits, uint64_t Window, uint64_t Version, int StreamSize,
  uint64_t Allocate, uint64_t Free, uint64_t AllocateUnpacker, uint64_t FreeUnpacker);
extern "C" uint64_t FEXWasmInflateBackRunBridge(
  uint64_t Stream, uint64_t In, uint64_t InDesc, uint64_t Out, uint64_t OutDesc,
  uint64_t InputUnpacker, uint64_t OutputUnpacker);
extern "C" uint64_t FEXWasmInflateBackEndBridge(uint64_t Stream);
extern "C" int FEXWasmInflateGetHeaderBridge(uint64_t GuestStream, uint64_t GuestHeader);
extern "C" uint64_t FEXWasmInflateSyncBridge(uint64_t GuestStream);
extern "C" int FEXWasmInflateSyncPointBridge(uint64_t GuestStream);
extern "C" int FEXWasmInflatePrimeBridge(uint64_t GuestStream, int Bits, int Value);
extern "C" int FEXWasmInflateValidateBridge(uint64_t GuestStream, int Check);
extern "C" int FEXWasmInflateUndermineBridge(uint64_t GuestStream, int Subvert);
extern "C" uint64_t FEXWasmInflateCodesUsedBridge(uint64_t GuestStream);
extern "C" int64_t FEXWasmInflateMarkBridge(uint64_t GuestStream);
extern "C" uint64_t FEXWasmInflateEndBridge(uint64_t GuestStream);
extern "C" uint64_t FEXWasmInflateResetBridge(uint64_t GuestStream);
extern "C" uint64_t FEXWasmInflateResetKeepBridge(uint64_t GuestStream);
extern "C" uint64_t FEXWasmInflateReset2Bridge(uint64_t GuestStream, int WindowBits);
extern "C" uint64_t FEXWasmInflateSetDictionaryBridge(uint64_t GuestStream,
                                                       uint64_t GuestDictionary,
                                                       uint32_t DictionaryLength);
extern "C" uint64_t FEXWasmInflateGetDictionaryBridge(uint64_t GuestStream,
                                                       uint64_t GuestDictionary,
                                                       uint64_t GuestDictionaryLength);
extern "C" uint64_t FEXWasmInflateCopyBridge(uint64_t GuestDestination,
                                               uint64_t GuestSource);
extern "C" uint64_t FEXWasmDeflateInit2WithAllocatorBridge(
  uint64_t GuestStream, int Level, int Method, int WindowBits, int MemoryLevel,
  int Strategy, uint64_t GuestVersion, int StreamSize, uint64_t GuestDefaultAllocate,
  uint64_t GuestDefaultFree, uint64_t GuestAllocateUnpacker, uint64_t GuestFreeUnpacker);
extern "C" uint64_t FEXWasmDeflateParamsBridge(uint64_t GuestStream, int Level, int Strategy);
extern "C" uLong FEXWasmDeflateBoundBridge(uint64_t GuestStream, uLong SourceLength);
extern "C" int FEXWasmDeflatePendingBridge(uint64_t GuestStream,
                                             uint64_t GuestPending,
                                             uint64_t GuestBits);
extern "C" int FEXWasmDeflateTuneBridge(uint64_t GuestStream, int GoodLength, int MaxLazy,
                                          int NiceLength, int MaxChain);
extern "C" int FEXWasmDeflatePrimeBridge(uint64_t GuestStream, int Bits, int Value);
extern "C" int FEXWasmDeflateSetHeaderBridge(uint64_t GuestStream, uint64_t GuestHeader);
extern "C" uint64_t FEXWasmDeflateRunBridge(uint64_t GuestStream, int Flush);
extern "C" uint64_t FEXWasmDeflateEndBridge(uint64_t GuestStream);
extern "C" uint64_t FEXWasmDeflateResetBridge(uint64_t GuestStream);
extern "C" uint64_t FEXWasmDeflateResetKeepBridge(uint64_t GuestStream);
extern "C" uint64_t FEXWasmDeflateSetDictionaryBridge(uint64_t GuestStream,
                                                       uint64_t GuestDictionary,
                                                       uint32_t DictionaryLength);
extern "C" uint64_t FEXWasmDeflateGetDictionaryBridge(uint64_t GuestStream,
                                                       uint64_t GuestDictionary,
                                                       uint64_t GuestDictionaryLength);
extern "C" uint64_t FEXWasmDeflateCopyBridge(uint64_t GuestDestination,
                                               uint64_t GuestSource);
extern "C" int FEXWasmGzipOpenBridge(uint64_t GuestFile, int FD, uint64_t GuestMode);
extern "C" int FEXWasmGzipReadBridge(uint64_t GuestFile, uint64_t GuestBuffer, unsigned Length);
extern "C" int FEXWasmGzipWriteBridge(uint64_t GuestFile, uint64_t GuestBuffer, unsigned Length);
extern "C" uint64_t FEXWasmGzipReadItemsBridge(
  uint64_t GuestFile, uint64_t GuestBuffer, uint64_t Size, uint64_t Items);
extern "C" uint64_t FEXWasmGzipWriteItemsBridge(
  uint64_t GuestFile, uint64_t GuestBuffer, uint64_t Size, uint64_t Items);
extern "C" int FEXWasmGzipPutSBridge(uint64_t GuestFile, uint64_t GuestString);
extern "C" int FEXWasmGzipGetSBridge(uint64_t GuestFile, uint64_t GuestBuffer, int Length);
extern "C" int64_t FEXWasmGzipPrintfPrepareBridge(
  uint64_t GuestFile, uint64_t GuestSessionToken);
extern "C" int FEXWasmGzipPrintfFinishBridge(
  uint64_t GuestFile, uint64_t SessionToken, uint64_t GuestBytes, uint32_t Length);
extern "C" int FEXWasmGzipPrintfOutOfMemoryBridge(uint64_t GuestFile, uint64_t SessionToken);
extern "C" int FEXWasmGzipBufferBridge(uint64_t GuestFile, unsigned Size);
extern "C" int FEXWasmGzipSetParamsBridge(uint64_t GuestFile, int Level, int Strategy);
extern "C" int FEXWasmGzipDirectBridge(uint64_t GuestFile);
extern "C" int FEXWasmGzipFlushBridge(uint64_t GuestFile, int Flush);
extern "C" int FEXWasmGzipGetCBridge(uint64_t GuestFile);
extern "C" int FEXWasmGzipUngetCBridge(uint64_t GuestFile, int Character);
extern "C" int FEXWasmGzipPutCBridge(uint64_t GuestFile, int Character);
extern "C" int64_t FEXWasmGzipSeekBridge(uint64_t GuestFile, int64_t Offset, int Whence);
extern "C" int64_t FEXWasmGzipTellBridge(uint64_t GuestFile);
extern "C" int64_t FEXWasmGzipOffsetBridge(uint64_t GuestFile);
extern "C" int FEXWasmGzipEofBridge(uint64_t GuestFile);
extern "C" void FEXWasmGzipClearErrorBridge(uint64_t GuestFile);
extern "C" int FEXWasmGzipRewindBridge(uint64_t GuestFile);
extern "C" int FEXWasmGzipErrorBeginBridge(
  uint64_t GuestFile, uint64_t GuestErrnum, uint64_t GuestQueryResult);
extern "C" int FEXWasmGzipErrorCopyBridge(
  uint64_t GuestFile, uint64_t SnapshotToken, uint64_t GuestMessage, uint64_t MessageLength);
extern "C" uint64_t FEXWasmGzipCloseBridge(uint64_t GuestFile);
extern "C" uint64_t FEXWasmGzipCloseReadBridge(uint64_t GuestFile);
extern "C" uint64_t FEXWasmGzipCloseWriteBridge(uint64_t GuestFile);

template<>
struct fex_gen_config<static_cast<CompressBound>(&::compressBound)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<static_cast<ZlibCompileFlags>(&::zlibCompileFlags)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<static_cast<Compress2>(&::compress2)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_param<static_cast<Compress2>(&::compress2), 0, Bytef*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_param<static_cast<Compress2>(&::compress2), 1, uLongf*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_param<static_cast<Compress2>(&::compress2), 2, const Bytef*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_config<static_cast<Uncompress>(&::uncompress)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_param<static_cast<Uncompress>(&::uncompress), 0, Bytef*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_param<static_cast<Uncompress>(&::uncompress), 1, uLongf*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_param<static_cast<Uncompress>(&::uncompress), 2, const Bytef*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_config<static_cast<Uncompress2>(&::uncompress2)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_param<static_cast<Uncompress2>(&::uncompress2), 0, Bytef*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_param<static_cast<Uncompress2>(&::uncompress2), 1, uLongf*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_param<static_cast<Uncompress2>(&::uncompress2), 2, const Bytef*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_param<static_cast<Uncompress2>(&::uncompress2), 3, uLong*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_config<static_cast<Crc32>(&::crc32)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_param<static_cast<Crc32>(&::crc32), 1, const Bytef*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_config<static_cast<Adler32>(&::adler32)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_param<static_cast<Adler32>(&::adler32), 1, const Bytef*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_config<static_cast<ChecksumSize>(&::crc32_z)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_param<static_cast<ChecksumSize>(&::crc32_z), 1, const Bytef*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_config<static_cast<ChecksumSize>(&::adler32_z)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_param<static_cast<ChecksumSize>(&::adler32_z), 1, const Bytef*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_config<&::crc32_combine> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::crc32_combine64> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::crc32_combine_gen> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::crc32_combine_gen64> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::crc32_combine_op> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::adler32_combine> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::adler32_combine64> : fexgen::custom_host_impl {};

// These private bridges keep the generated guest pack ABI while letting the
// public zlib entrypoints be ordinary guest wrappers. custom_guest_entrypoint
// suppresses an application-facing generated alias for the bridge names.
template<>
struct fex_gen_config<static_cast<ZlibVersionBridge>(&::FEXWasmZlibVersionBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateInit2WithAllocatorBridge>(&::FEXWasmInflateInit2WithAllocatorBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateRunBridge>(&::FEXWasmInflateRunBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::FEXWasmInflateBackInitBridge>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::FEXWasmInflateBackRunBridge>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::FEXWasmInflateBackEndBridge>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateGetHeaderBridge>(&::FEXWasmInflateGetHeaderBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateSyncBridge>(&::FEXWasmInflateSyncBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateSyncPointBridge>(&::FEXWasmInflateSyncPointBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflatePrimeBridge>(&::FEXWasmInflatePrimeBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateValidateBridge>(&::FEXWasmInflateValidateBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateUndermineBridge>(&::FEXWasmInflateUndermineBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateCodesUsedBridge>(&::FEXWasmInflateCodesUsedBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateMarkBridge>(&::FEXWasmInflateMarkBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateEndBridge>(&::FEXWasmInflateEndBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateResetBridge>(&::FEXWasmInflateResetBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateResetBridge>(&::FEXWasmInflateResetKeepBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateReset2Bridge>(&::FEXWasmInflateReset2Bridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateSetDictionaryBridge>(&::FEXWasmInflateSetDictionaryBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateGetDictionaryBridge>(&::FEXWasmInflateGetDictionaryBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateCopyBridge>(&::FEXWasmInflateCopyBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateInit2WithAllocatorBridge>(&::FEXWasmDeflateInit2WithAllocatorBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateParamsBridge>(&::FEXWasmDeflateParamsBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateBoundBridge>(&::FEXWasmDeflateBoundBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflatePendingBridge>(&::FEXWasmDeflatePendingBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateTuneBridge>(&::FEXWasmDeflateTuneBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflatePrimeBridge>(&::FEXWasmDeflatePrimeBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateSetHeaderBridge>(&::FEXWasmDeflateSetHeaderBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateRunBridge>(&::FEXWasmDeflateRunBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateEndBridge>(&::FEXWasmDeflateEndBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateResetBridge>(&::FEXWasmDeflateResetBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateResetKeepBridge>(&::FEXWasmDeflateResetKeepBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateSetDictionaryBridge>(&::FEXWasmDeflateSetDictionaryBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateGetDictionaryBridge>(&::FEXWasmDeflateGetDictionaryBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateCopyBridge>(&::FEXWasmDeflateCopyBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<GzipOpenBridge>(&::FEXWasmGzipOpenBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipReadBridge>(&::FEXWasmGzipReadBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipWriteBridge>(&::FEXWasmGzipWriteBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipItemsBridge>(&::FEXWasmGzipReadItemsBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipItemsBridge>(&::FEXWasmGzipWriteItemsBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipPutSBridge>(&::FEXWasmGzipPutSBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipGetSBridge>(&::FEXWasmGzipGetSBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipPrintfPrepareBridge>(&::FEXWasmGzipPrintfPrepareBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipPrintfFinishBridge>(&::FEXWasmGzipPrintfFinishBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

// The guest formatter already reports its own allocation failure through
// guest errno. This bridge only marks the host gzip state as Z_MEM_ERROR.
template<>
struct fex_gen_config<static_cast<GzipPrintfOutOfMemoryBridge>(
  &::FEXWasmGzipPrintfOutOfMemoryBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<GzipBufferBridge>(&::FEXWasmGzipBufferBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipSetParamsBridge>(&::FEXWasmGzipSetParamsBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipDirectBridge>(&::FEXWasmGzipDirectBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipFlushBridge>(&::FEXWasmGzipFlushBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipGetCBridge>(&::FEXWasmGzipGetCBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipUngetCBridge>(&::FEXWasmGzipUngetCBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipPutCBridge>(&::FEXWasmGzipPutCBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipSeekBridge>(&::FEXWasmGzipSeekBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipTellBridge>(&::FEXWasmGzipTellBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipOffsetBridge>(&::FEXWasmGzipOffsetBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipEofBridge>(&::FEXWasmGzipEofBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipClearErrorBridge>(&::FEXWasmGzipClearErrorBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipRewindBridge>(&::FEXWasmGzipRewindBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
// gzerror's begin/copy helpers report their own status and keep host snapshot
// allocation/copy failures out of guest errno. The manual guest wrapper owns
// the message and OOM behavior, so these two bridges intentionally have no
// errno packet.
struct fex_gen_config<static_cast<GzipErrorBeginBridge>(&::FEXWasmGzipErrorBeginBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<GzipErrorCopyBridge>(&::FEXWasmGzipErrorCopyBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<GzipCloseBridge>(&::FEXWasmGzipCloseBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipCloseReadBridge>(&::FEXWasmGzipCloseReadBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipCloseWriteBridge>(&::FEXWasmGzipCloseWriteBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};
