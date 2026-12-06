// SPDX-License-Identifier: MIT
#pragma once

#include "InflateStream.h"
#include "DeflateHeader.h"
#include "GuestAllocator.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <new>
#include <utility>
#include <zlib.h>

namespace FEXWasm::LibZInternal {

#if defined(__GNUC__) || defined(__clang__)
#define FEXWASM_LIBZ_REGISTRY_HIDDEN __attribute__((visibility("hidden")))
#else
#define FEXWASM_LIBZ_REGISTRY_HIDDEN
#endif

enum class StreamFamily : uint8_t {
  Inflate,
  Deflate,
  InflateBack,
};

struct InflateHeaderState {
  uint64_t GuestAddress {};
  gz_header Host {};
  uint32_t ExtraLength {};
  uint32_t StringOffset {};
};

struct FEXWASM_LIBZ_REGISTRY_HIDDEN StreamSession {
  explicit StreamSession(uint64_t Address, StreamFamily Kind) noexcept
    : GuestAddress {Address}
    , Family {Kind} {}

  ~StreamSession() {
    if (Initialized && !EndCalled) {
      EndCalled = true;
      if (Family == StreamFamily::Deflate) {
        (void)::deflateEnd(&Stream);
      } else if (Family == StreamFamily::InflateBack) {
        (void)::inflateBackEnd(&Stream);
      } else {
        (void)::inflateEnd(&Stream);
      }
    }
#if defined(ARCHITECTURE_wasm64)
    if (Allocator) {
      Allocator->Release();
    }
#endif
    std::free(BackWindow);
  }

  uint64_t GuestAddress {};
  uint64_t GuestDefaultAllocate {};
  uint64_t GuestDefaultFree {};
  uint64_t Token {};
  StreamSession* Next {};
  std::atomic<uint32_t> References {1};
  z_stream Stream {};
  DeflateHeaderReference DeflateHeader;
  InflateHeaderState InflateHeader;
  Bytef* BackWindow {};
  uint64_t GuestBackWindow {};
  uint32_t BackWindowSize {};
  std::atomic_flag BackBusy {};
  GuestZlibAllocator* Allocator {};
  std::mutex Mutex;
  InflateMessageSnapshot Message {};
  StreamFamily Family {StreamFamily::Inflate};
  bool InRegistry {};
  bool Initializing {};
  bool Active {};
  bool Initialized {};
  bool EndCalled {};
  bool Ended {};
  bool Poisoned {};
  bool ResetAdler {};
};

FEXWASM_LIBZ_REGISTRY_HIDDEN void CopyInflateHeader(StreamSession& Destination,
                                                  const StreamSession& Source) noexcept;
FEXWASM_LIBZ_REGISTRY_HIDDEN uint32_t CaptureInflateStreamMessage(StreamSession& Session) noexcept;

FEXWASM_LIBZ_REGISTRY_HIDDEN inline bool ConfigureGuestStreamAllocator(
  StreamSession& Session, uint64_t ActualAllocate, uint64_t ActualFree,
  uint64_t DefaultAllocate, uint64_t DefaultFree, uint64_t Opaque,
  uint64_t AllocateUnpacker, uint64_t FreeUnpacker) noexcept {
  Session.GuestDefaultAllocate = ActualAllocate;
  Session.GuestDefaultFree = ActualFree;
  if (ActualAllocate == DefaultAllocate && ActualFree == DefaultFree) {
    return true;
  }
#if defined(ARCHITECTURE_wasm64)
  if (!ActualAllocate || !ActualFree || !AllocateUnpacker || !FreeUnpacker) {
    return false;
  }
  Session.Allocator = GuestZlibAllocator::Create(
    ActualAllocate, ActualFree, Opaque, AllocateUnpacker, FreeUnpacker);
  if (!Session.Allocator) {
    return false;
  }
  Session.Allocator->Bind(Session.Stream);
  return true;
#else
  (void)Opaque;
  (void)AllocateUnpacker;
  (void)FreeUnpacker;
  return false;
#endif
}

FEXWASM_LIBZ_REGISTRY_HIDDEN inline std::mutex RegistryMutex;
FEXWASM_LIBZ_REGISTRY_HIDDEN inline StreamSession* RegistryHead {};
FEXWASM_LIBZ_REGISTRY_HIDDEN inline uint64_t NextToken {1};

FEXWASM_LIBZ_REGISTRY_HIDDEN inline void ReleaseSession(StreamSession* Session) noexcept {
  if (Session == nullptr) {
    return;
  }
  if (Session->References.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    Session->~StreamSession();
    std::free(Session);
  }
}

class FEXWASM_LIBZ_REGISTRY_HIDDEN SessionReference final {
public:
  SessionReference() noexcept = default;
  explicit SessionReference(StreamSession* Value) noexcept
    : Value {Value} {}
  ~SessionReference() {
    if (Value) {
      ReleaseSession(Value);
    }
  }
  SessionReference(const SessionReference&) = delete;
  SessionReference& operator=(const SessionReference&) = delete;
  SessionReference(SessionReference&& Other) noexcept
    : Value {std::exchange(Other.Value, nullptr)} {}
  SessionReference& operator=(SessionReference&&) = delete;

  StreamSession* get() const noexcept { return Value; }
  StreamSession* operator->() const noexcept { return Value; }
  StreamSession& operator*() const noexcept { return *Value; }
  explicit operator bool() const noexcept { return Value != nullptr; }

private:
  StreamSession* Value {};
};

FEXWASM_LIBZ_REGISTRY_HIDDEN inline StreamSession* AllocateSession(
  uint64_t GuestAddress, StreamFamily Family) noexcept {
  void* Memory = std::malloc(sizeof(StreamSession));
  if (!Memory) {
    return nullptr;
  }
  return new (Memory) StreamSession {GuestAddress, Family};
}

FEXWASM_LIBZ_REGISTRY_HIDDEN inline SessionReference AcquireSession(
  uint64_t GuestAddress, uint64_t Token, StreamFamily Family) noexcept {
  if (GuestAddress == 0 || Token == 0) {
    return {};
  }
  std::lock_guard Lock {RegistryMutex};
  for (StreamSession* Session = RegistryHead; Session; Session = Session->Next) {
    if (!Session->Initializing && Session->Family == Family && Session->Token == Token &&
        Session->GuestAddress == GuestAddress) {
#if defined(ARCHITECTURE_wasm64)
      if (Session->Allocator && Session->Allocator->InCallbackOnThisThread()) {
        return {};
      }
#endif
      Session->References.fetch_add(1, std::memory_order_relaxed);
      return SessionReference {Session};
    }
  }
  return {};
}

FEXWASM_LIBZ_REGISTRY_HIDDEN inline bool InsertInitializingSession(StreamSession* Session) noexcept {
  if (Session == nullptr || Session->GuestAddress == 0) {
    return false;
  }
  std::lock_guard Lock {RegistryMutex};
  for (StreamSession* Existing = RegistryHead; Existing; Existing = Existing->Next) {
    if (Existing->GuestAddress == Session->GuestAddress) {
      return false;
    }
  }
  Session->Initializing = true;
  Session->InRegistry = true;
  Session->References.fetch_add(1, std::memory_order_relaxed); // Registry reference.
  Session->Next = RegistryHead;
  RegistryHead = Session;
  return true;
}

FEXWASM_LIBZ_REGISTRY_HIDDEN inline void UnregisterSession(StreamSession* Session) noexcept {
  if (Session == nullptr) {
    return;
  }
  bool Removed {};
  {
    std::lock_guard Lock {RegistryMutex};
    StreamSession** Link = &RegistryHead;
    while (*Link) {
      if (*Link == Session) {
        *Link = Session->Next;
        Session->Next = nullptr;
        Session->InRegistry = false;
        Session->Initializing = false;
        Removed = true;
        break;
      }
      Link = &(*Link)->Next;
    }
  }
  if (Removed) {
    ReleaseSession(Session); // Drop the registry reference outside the lock.
  }
}

FEXWASM_LIBZ_REGISTRY_HIDDEN inline bool AssignSessionToken(StreamSession* Session) noexcept {
  if (Session == nullptr) {
    return false;
  }
  std::lock_guard Lock {RegistryMutex};
  if (!Session->InRegistry || !Session->Initializing || NextToken == 0) {
    return false;
  }
  Session->Token = NextToken;
  NextToken = NextToken == std::numeric_limits<uint64_t>::max() ? 0 : NextToken + 1;
  return true;
}

FEXWASM_LIBZ_REGISTRY_HIDDEN inline bool ActivateSession(StreamSession* Session) noexcept {
  if (Session == nullptr) {
    return false;
  }
  std::lock_guard Lock {RegistryMutex};
  if (!Session->InRegistry || !Session->Initializing || Session->Token == 0) {
    return false;
  }
  Session->Initializing = false;
  Session->Active = true;
  return true;
}

#undef FEXWASM_LIBZ_REGISTRY_HIDDEN
} // namespace FEXWasm::LibZInternal
