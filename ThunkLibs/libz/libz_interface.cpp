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

extern "C" int WafexZlibVersionBridge(uint64_t GuestOutput, uint64_t Capacity);
extern "C" uint64_t WafexInflateInit2WithAllocatorBridge(
  uint64_t GuestStream, int WindowBits, uint64_t GuestVersion, int StreamSize,
  uint64_t GuestDefaultAllocate, uint64_t GuestDefaultFree,
  uint64_t GuestAllocateUnpacker, uint64_t GuestFreeUnpacker);
extern "C" uint64_t WafexInflateRunBridge(uint64_t GuestStream, int Flush);
extern "C" uint64_t WafexInflateBackInitBridge(
  uint64_t Stream, int WindowBits, uint64_t Window, uint64_t Version, int StreamSize,
  uint64_t Allocate, uint64_t Free, uint64_t AllocateUnpacker, uint64_t FreeUnpacker);
extern "C" uint64_t WafexInflateBackRunBridge(
  uint64_t Stream, uint64_t In, uint64_t InDesc, uint64_t Out, uint64_t OutDesc,
  uint64_t InputUnpacker, uint64_t OutputUnpacker);
extern "C" uint64_t WafexInflateBackEndBridge(uint64_t Stream);
extern "C" int WafexInflateGetHeaderBridge(uint64_t GuestStream, uint64_t GuestHeader);
extern "C" uint64_t WafexInflateSyncBridge(uint64_t GuestStream);
extern "C" int WafexInflateSyncPointBridge(uint64_t GuestStream);
extern "C" int WafexInflatePrimeBridge(uint64_t GuestStream, int Bits, int Value);
extern "C" int WafexInflateValidateBridge(uint64_t GuestStream, int Check);
extern "C" int WafexInflateUndermineBridge(uint64_t GuestStream, int Subvert);
extern "C" uint64_t WafexInflateCodesUsedBridge(uint64_t GuestStream);
extern "C" int64_t WafexInflateMarkBridge(uint64_t GuestStream);
extern "C" uint64_t WafexInflateEndBridge(uint64_t GuestStream);
extern "C" uint64_t WafexInflateResetBridge(uint64_t GuestStream);
extern "C" uint64_t WafexInflateResetKeepBridge(uint64_t GuestStream);
extern "C" uint64_t WafexInflateReset2Bridge(uint64_t GuestStream, int WindowBits);
extern "C" uint64_t WafexInflateSetDictionaryBridge(uint64_t GuestStream,
                                                       uint64_t GuestDictionary,
                                                       uint32_t DictionaryLength);
extern "C" uint64_t WafexInflateGetDictionaryBridge(uint64_t GuestStream,
                                                       uint64_t GuestDictionary,
                                                       uint64_t GuestDictionaryLength);
extern "C" uint64_t WafexInflateCopyBridge(uint64_t GuestDestination,
                                               uint64_t GuestSource);
extern "C" uint64_t WafexDeflateInit2WithAllocatorBridge(
  uint64_t GuestStream, int Level, int Method, int WindowBits, int MemoryLevel,
  int Strategy, uint64_t GuestVersion, int StreamSize, uint64_t GuestDefaultAllocate,
  uint64_t GuestDefaultFree, uint64_t GuestAllocateUnpacker, uint64_t GuestFreeUnpacker);
extern "C" uint64_t WafexDeflateParamsBridge(uint64_t GuestStream, int Level, int Strategy);
extern "C" uLong WafexDeflateBoundBridge(uint64_t GuestStream, uLong SourceLength);
extern "C" int WafexDeflatePendingBridge(uint64_t GuestStream,
                                             uint64_t GuestPending,
                                             uint64_t GuestBits);
extern "C" int WafexDeflateTuneBridge(uint64_t GuestStream, int GoodLength, int MaxLazy,
                                          int NiceLength, int MaxChain);
extern "C" int WafexDeflatePrimeBridge(uint64_t GuestStream, int Bits, int Value);
extern "C" int WafexDeflateSetHeaderBridge(uint64_t GuestStream, uint64_t GuestHeader);
extern "C" uint64_t WafexDeflateRunBridge(uint64_t GuestStream, int Flush);
extern "C" uint64_t WafexDeflateEndBridge(uint64_t GuestStream);
extern "C" uint64_t WafexDeflateResetBridge(uint64_t GuestStream);
extern "C" uint64_t WafexDeflateResetKeepBridge(uint64_t GuestStream);
extern "C" uint64_t WafexDeflateSetDictionaryBridge(uint64_t GuestStream,
                                                       uint64_t GuestDictionary,
                                                       uint32_t DictionaryLength);
extern "C" uint64_t WafexDeflateGetDictionaryBridge(uint64_t GuestStream,
                                                       uint64_t GuestDictionary,
                                                       uint64_t GuestDictionaryLength);
extern "C" uint64_t WafexDeflateCopyBridge(uint64_t GuestDestination,
                                               uint64_t GuestSource);
extern "C" int WafexGzipOpenBridge(uint64_t GuestFile, int FD, uint64_t GuestMode);
extern "C" int WafexGzipReadBridge(uint64_t GuestFile, uint64_t GuestBuffer, unsigned Length);
extern "C" int WafexGzipWriteBridge(uint64_t GuestFile, uint64_t GuestBuffer, unsigned Length);
extern "C" uint64_t WafexGzipReadItemsBridge(
  uint64_t GuestFile, uint64_t GuestBuffer, uint64_t Size, uint64_t Items);
extern "C" uint64_t WafexGzipWriteItemsBridge(
  uint64_t GuestFile, uint64_t GuestBuffer, uint64_t Size, uint64_t Items);
extern "C" int WafexGzipPutSBridge(uint64_t GuestFile, uint64_t GuestString);
extern "C" int WafexGzipGetSBridge(uint64_t GuestFile, uint64_t GuestBuffer, int Length);
extern "C" int64_t WafexGzipPrintfPrepareBridge(
  uint64_t GuestFile, uint64_t GuestSessionToken);
extern "C" int WafexGzipPrintfFinishBridge(
  uint64_t GuestFile, uint64_t SessionToken, uint64_t GuestBytes, uint32_t Length);
extern "C" int WafexGzipPrintfOutOfMemoryBridge(uint64_t GuestFile, uint64_t SessionToken);
extern "C" int WafexGzipBufferBridge(uint64_t GuestFile, unsigned Size);
extern "C" int WafexGzipSetParamsBridge(uint64_t GuestFile, int Level, int Strategy);
extern "C" int WafexGzipDirectBridge(uint64_t GuestFile);
extern "C" int WafexGzipFlushBridge(uint64_t GuestFile, int Flush);
extern "C" int WafexGzipGetCBridge(uint64_t GuestFile);
extern "C" int WafexGzipUngetCBridge(uint64_t GuestFile, int Character);
extern "C" int WafexGzipPutCBridge(uint64_t GuestFile, int Character);
extern "C" int64_t WafexGzipSeekBridge(uint64_t GuestFile, int64_t Offset, int Whence);
extern "C" int64_t WafexGzipTellBridge(uint64_t GuestFile);
extern "C" int64_t WafexGzipOffsetBridge(uint64_t GuestFile);
extern "C" int WafexGzipEofBridge(uint64_t GuestFile);
extern "C" void WafexGzipClearErrorBridge(uint64_t GuestFile);
extern "C" int WafexGzipRewindBridge(uint64_t GuestFile);
extern "C" int WafexGzipErrorBeginBridge(
  uint64_t GuestFile, uint64_t GuestErrnum, uint64_t GuestQueryResult);
extern "C" int WafexGzipErrorCopyBridge(
  uint64_t GuestFile, uint64_t SnapshotToken, uint64_t GuestMessage, uint64_t MessageLength);
extern "C" uint64_t WafexGzipCloseBridge(uint64_t GuestFile);
extern "C" uint64_t WafexGzipCloseReadBridge(uint64_t GuestFile);
extern "C" uint64_t WafexGzipCloseWriteBridge(uint64_t GuestFile);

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
struct fex_gen_config<static_cast<ZlibVersionBridge>(&::WafexZlibVersionBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateInit2WithAllocatorBridge>(&::WafexInflateInit2WithAllocatorBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateRunBridge>(&::WafexInflateRunBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::WafexInflateBackInitBridge>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::WafexInflateBackRunBridge>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::WafexInflateBackEndBridge>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateGetHeaderBridge>(&::WafexInflateGetHeaderBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateSyncBridge>(&::WafexInflateSyncBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateSyncPointBridge>(&::WafexInflateSyncPointBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflatePrimeBridge>(&::WafexInflatePrimeBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateValidateBridge>(&::WafexInflateValidateBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateUndermineBridge>(&::WafexInflateUndermineBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateCodesUsedBridge>(&::WafexInflateCodesUsedBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateMarkBridge>(&::WafexInflateMarkBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateEndBridge>(&::WafexInflateEndBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateResetBridge>(&::WafexInflateResetBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateResetBridge>(&::WafexInflateResetKeepBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateReset2Bridge>(&::WafexInflateReset2Bridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateSetDictionaryBridge>(&::WafexInflateSetDictionaryBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateGetDictionaryBridge>(&::WafexInflateGetDictionaryBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<InflateCopyBridge>(&::WafexInflateCopyBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateInit2WithAllocatorBridge>(&::WafexDeflateInit2WithAllocatorBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateParamsBridge>(&::WafexDeflateParamsBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateBoundBridge>(&::WafexDeflateBoundBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflatePendingBridge>(&::WafexDeflatePendingBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateTuneBridge>(&::WafexDeflateTuneBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflatePrimeBridge>(&::WafexDeflatePrimeBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateSetHeaderBridge>(&::WafexDeflateSetHeaderBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateRunBridge>(&::WafexDeflateRunBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateEndBridge>(&::WafexDeflateEndBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateResetBridge>(&::WafexDeflateResetBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateResetKeepBridge>(&::WafexDeflateResetKeepBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateSetDictionaryBridge>(&::WafexDeflateSetDictionaryBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateGetDictionaryBridge>(&::WafexDeflateGetDictionaryBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<DeflateCopyBridge>(&::WafexDeflateCopyBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<GzipOpenBridge>(&::WafexGzipOpenBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipReadBridge>(&::WafexGzipReadBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipWriteBridge>(&::WafexGzipWriteBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipItemsBridge>(&::WafexGzipReadItemsBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipItemsBridge>(&::WafexGzipWriteItemsBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipPutSBridge>(&::WafexGzipPutSBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipGetSBridge>(&::WafexGzipGetSBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipPrintfPrepareBridge>(&::WafexGzipPrintfPrepareBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipPrintfFinishBridge>(&::WafexGzipPrintfFinishBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

// The guest formatter already reports its own allocation failure through
// guest errno. This bridge only marks the host gzip state as Z_MEM_ERROR.
template<>
struct fex_gen_config<static_cast<GzipPrintfOutOfMemoryBridge>(
  &::WafexGzipPrintfOutOfMemoryBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<GzipBufferBridge>(&::WafexGzipBufferBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipSetParamsBridge>(&::WafexGzipSetParamsBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipDirectBridge>(&::WafexGzipDirectBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipFlushBridge>(&::WafexGzipFlushBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipGetCBridge>(&::WafexGzipGetCBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipUngetCBridge>(&::WafexGzipUngetCBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipPutCBridge>(&::WafexGzipPutCBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipSeekBridge>(&::WafexGzipSeekBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipTellBridge>(&::WafexGzipTellBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipOffsetBridge>(&::WafexGzipOffsetBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipEofBridge>(&::WafexGzipEofBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipClearErrorBridge>(&::WafexGzipClearErrorBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipRewindBridge>(&::WafexGzipRewindBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
// gzerror's begin/copy helpers report their own status and keep host snapshot
// allocation/copy failures out of guest errno. The manual guest wrapper owns
// the message and OOM behavior, so these two bridges intentionally have no
// errno packet.
struct fex_gen_config<static_cast<GzipErrorBeginBridge>(&::WafexGzipErrorBeginBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<GzipErrorCopyBridge>(&::WafexGzipErrorCopyBridge)>
  : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<static_cast<GzipCloseBridge>(&::WafexGzipCloseBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipCloseReadBridge>(&::WafexGzipCloseReadBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<GzipCloseWriteBridge>(&::WafexGzipCloseWriteBridge)>
  : fexgen::custom_host_impl, fexgen::propagate_errno {};
