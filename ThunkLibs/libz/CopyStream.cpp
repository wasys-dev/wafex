// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|libz
$end_info$
*/

#include "InflateStream.h"
#include "StreamRegistry.h"

#include <FEXWasm/ThunkArguments.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <zlib.h>

namespace FEXWasm::LibZInternal {
namespace {

#if defined(FEXWASM_LIBZ_LOCAL_STREAM_ENGINE)
#define FEXWASM_LIBZ_COPY_INTERNAL static
#elif defined(__GNUC__) || defined(__clang__)
#define FEXWASM_LIBZ_COPY_INTERNAL __attribute__((visibility("hidden")))
#else
#define FEXWASM_LIBZ_COPY_INTERNAL
#endif

constexpr uint64_t StreamError() noexcept {
  return PackInflateResult(Z_STREAM_ERROR, InflateMessagePreserve);
}

constexpr uint64_t MemoryError() noexcept {
  return PackInflateResult(Z_MEM_ERROR, InflateMessagePreserve);
}

bool GuestRangeOverlap(uint64_t Left, uint64_t Right) noexcept {
  return Left <= Right ? Right - Left < sizeof(GuestZStream64)
                       : Left - Right < sizeof(GuestZStream64);
}

bool ReadGuestStream(uint64_t Address, GuestZStream64* Stream) noexcept {
  return FEXWasmReadThunkArguments(Stream, Address, sizeof(*Stream));
}

template<StreamFamily Family>
uint64_t CopyStream(uint64_t GuestDestination, uint64_t GuestSource) noexcept {
  if (GuestDestination == 0 || GuestSource == 0 ||
      (GuestDestination != GuestSource && GuestRangeOverlap(GuestDestination, GuestSource))) {
    return StreamError();
  }

  GuestZStream64 InitialSource {};
  if (!ReadGuestStream(GuestSource, &InitialSource) || InitialSource.Allocate == 0 ||
      InitialSource.Free == 0 || InitialSource.State == 0) {
    return StreamError();
  }

  SessionReference Source = AcquireSession(GuestSource, InitialSource.State, Family);
  if (!Source) {
    return StreamError();
  }

  // The pinned zlib copy routines accept an identical source and destination
  // stream and report Z_OK. Replacing the host session in place would leak its
  // previous zlib state, so preserve its observable state as a no-op.
  if (GuestDestination == GuestSource) {
    std::lock_guard SourceLock {Source->Mutex};
    GuestZStream64 SourceGuest {};
    if (!Source->Active || Source->Ended || Source->EndCalled || Source->Poisoned ||
        Source->Stream.state == Z_NULL ||
        InitialSource.Allocate != Source->GuestDefaultAllocate ||
        InitialSource.Free != Source->GuestDefaultFree ||
        !ReadGuestStream(GuestSource, &SourceGuest) || SourceGuest.State != Source->Token ||
        SourceGuest.Allocate != Source->GuestDefaultAllocate ||
        SourceGuest.Free != Source->GuestDefaultFree) {
      return StreamError();
    }
    return PackInflateResult(Z_OK, InflateMessagePreserve);
  }

  SessionReference Destination {AllocateSession(GuestDestination, Family)};
  if (!Destination) {
    return MemoryError();
  }
  Destination->GuestDefaultAllocate = Source->GuestDefaultAllocate;
  Destination->GuestDefaultFree = Source->GuestDefaultFree;
  Destination->Allocator = Source->Allocator;
#if defined(ARCHITECTURE_wasm64)
  if (Destination->Allocator) {
    Destination->Allocator->Retain();
  }
#endif
  if (!InsertInitializingSession(Destination.get())) {
    return StreamError();
  }
  if (!AssignSessionToken(Destination.get())) {
    UnregisterSession(Destination.get());
    return MemoryError();
  }

  // Do not hold both session mutexes: while the source is locked, zlib deep
  // copies its private state directly into the reserved, non-acquirable
  // destination session.
  std::lock_guard SourceLock {Source->Mutex};
  if (!Source->Active || Source->Ended || Source->EndCalled || Source->Poisoned ||
      Source->Stream.state == Z_NULL ||
      InitialSource.Allocate != Source->GuestDefaultAllocate ||
      InitialSource.Free != Source->GuestDefaultFree) {
    UnregisterSession(Destination.get());
    return StreamError();
  }

  GuestZStream64 SourceGuest {};
  if (!ReadGuestStream(GuestSource, &SourceGuest) ||
      SourceGuest.State != Source->Token ||
      SourceGuest.Allocate != Source->GuestDefaultAllocate ||
      SourceGuest.Free != Source->GuestDefaultFree) {
    UnregisterSession(Destination.get());
    return StreamError();
  }

  // The public guest stream carries guest addresses, but zlib's host session
  // never retains those pointers between calls. Synchronize the scalar state
  // it copies while keeping next_in/next_out null in both host streams.
  Source->Stream.next_in = Z_NULL;
  Source->Stream.avail_in = SourceGuest.AvailableIn;
  Source->Stream.total_in = SourceGuest.TotalIn;
  Source->Stream.next_out = Z_NULL;
  Source->Stream.avail_out = SourceGuest.AvailableOut;
  Source->Stream.total_out = SourceGuest.TotalOut;
  Source->Stream.data_type = SourceGuest.DataType;
  Source->Stream.adler = SourceGuest.Adler;
  Source->Stream.reserved = SourceGuest.Reserved;

  int Result {};
  if constexpr (Family == StreamFamily::Inflate) {
    Result = ::inflateCopy(&Destination->Stream, &Source->Stream);
  } else {
    Result = ::deflateCopy(&Destination->Stream, &Source->Stream);
  }
  if (Result != Z_OK) {
    // inflateCopy leaves its destination uninitialized on allocation failure.
    // deflateCopy can either leave a shallow source pointer after its first
    // allocation fails or clean up a partial destination itself; in either
    // case Initialized remains false so this wrapper never ends source state.
    UnregisterSession(Destination.get());
    return PackInflateResult(Result, InflateMessagePreserve);
  }

  Destination->Initialized = true;
  if constexpr (Family == StreamFamily::Inflate) {
    CopyInflateHeader(*Destination, *Source);
  } else {
    if (auto* Header = Source->DeflateHeader.get()) {
      Header->Retain();
      Destination->DeflateHeader.reset(Header);
    }
  }
  Destination->Message = Source->Message;
  Destination->ResetAdler = Source->ResetAdler;

  GuestZStream64 DestinationGuest = SourceGuest;
  DestinationGuest.State = Destination->Token;
  if (!FEXWasmWriteThunkResult(GuestDestination, &DestinationGuest,
                               sizeof(DestinationGuest))) {
    // The deep copy is live, but the guest cannot reach it reliably. Removing
    // the initializing registry entry drops it and calls the matching zlib
    // end routine when the local reference leaves scope.
    UnregisterSession(Destination.get());
    return StreamError();
  }
  if (!ActivateSession(Destination.get())) {
    UnregisterSession(Destination.get());
    return StreamError();
  }
  return PackInflateResult(Z_OK, InflateMessagePreserve);
}

} // namespace

FEXWASM_LIBZ_COPY_INTERNAL uint64_t InflateStreamCopyResult(
  uint64_t GuestDestination, uint64_t GuestSource) noexcept {
  return CopyStream<StreamFamily::Inflate>(GuestDestination, GuestSource);
}

FEXWASM_LIBZ_COPY_INTERNAL uint64_t DeflateStreamCopyResult(
  uint64_t GuestDestination, uint64_t GuestSource) noexcept {
  return CopyStream<StreamFamily::Deflate>(GuestDestination, GuestSource);
}

#undef FEXWASM_LIBZ_COPY_INTERNAL
} // namespace FEXWasm::LibZInternal
