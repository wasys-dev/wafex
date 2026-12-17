// SPDX-License-Identifier: MIT

#include "Interface/Thunk/CallbackRegistry.h"

#include "Interface/Thunk/CallbackTrampoline.h"

#include <limits>
#include <new>
#include <utility>

namespace FEXCore::CPU {

struct WasmCallbackRegistry::Record {
  CallbackInstanceInfo Info {};
  uintptr_t CanonicalSlot = 0;
  uint32_t Generation = std::numeric_limits<uint32_t>::max();
  bool Resident = false;
  std::unique_ptr<Record> RetiredNext;
};

struct WasmCallbackRegistry::RetiredInfoStore {
  std::mutex Mutex;
  std::unique_ptr<Record> Head;

  ~RetiredInfoStore() {
    // Break the owning chain iteratively so process shutdown does not recurse
    // once per retired callback.
    while (Head) {
      auto Next = std::move(Head->RetiredNext);
      Head = std::move(Next);
    }
  }
};

WasmCallbackRegistry::RetiredInfoStore& WasmCallbackRegistry::GetRetiredInfoStore() {
  static RetiredInfoStore Store;
  return Store;
}

namespace {
  constexpr size_t MaxCallbackParameters = 256;

  bool IsValidParameterType(CallbackValueType Type) {
    switch (Type) {
    case CallbackValueType::I32:
    case CallbackValueType::I64:
    case CallbackValueType::F32:
    case CallbackValueType::F64: return true;
    case CallbackValueType::Void: return false;
    }
    return false;
  }

  bool IsValidSignature(const CallbackSignature& Signature) {
    if (Signature.Packer == 0 || Signature.Parameters.size() > MaxCallbackParameters) {
      return false;
    }
    for (CallbackValueType Type : Signature.Parameters) {
      if (!IsValidParameterType(Type)) {
        return false;
      }
    }
    switch (Signature.Result) {
    case CallbackValueType::Void:
    case CallbackValueType::I32:
    case CallbackValueType::I64:
    case CallbackValueType::F32:
    case CallbackValueType::F64: return true;
    }
    return false;
  }

  bool SignaturesMatch(const CallbackSignature& Left, const CallbackSignature& Right) {
    if (Left.Result != Right.Result || Left.Packer != Right.Packer ||
        Left.Parameters.size() != Right.Parameters.size()) {
      return false;
    }
    for (size_t I = 0; I < Left.Parameters.size(); ++I) {
      if (Left.Parameters[I] != Right.Parameters[I]) {
        return false;
      }
    }
    return true;
  }
} // namespace

WasmCallbackRegistry::WasmCallbackRegistry(uint64_t MaximumMemoryPages)
  : Transport{LinuxModuleTransport::Config{MaximumMemoryPages}}
  , TransportConfig{Transport.MakeCodeManagerConfig(1)}
  , MaximumMemoryPages{MaximumMemoryPages} {
  // Construct the process-lifetime retirement owner before this registry is
  // ever destroyed, so its static teardown follows every registry teardown.
  (void)GetRetiredInfoStore();
}

WasmCallbackRegistry::~WasmCallbackRegistry() {
  std::lock_guard RegistryLock{Mutex};
  RetiredInfoStore& Retired = GetRetiredInfoStore();
  std::lock_guard RetiredLock{Retired.Mutex};

  for (auto& Record : Records) {
    if (!Record || !Record->Resident) {
      continue;
    }

    // The transport may close the loader reference, but the SDK can keep the
    // Wasm module resident. Make any late call fail closed while retaining
    // the context address embedded in that module.
    Record->Info.CallCallback = nullptr;
    Record->RetiredNext = std::move(Retired.Head);
    Retired.Head = std::move(Record);
  }
}

WasmCallbackRegistry::Record* WasmCallbackRegistry::FindToken(uintptr_t Token) const {
  for (auto const& Record : Records) {
    if (Record && reinterpret_cast<uintptr_t>(&Record->Info) == Token) {
      return Record.get();
    }
  }
  return nullptr;
}

bool WasmCallbackRegistry::IsCanonicalSlot(uintptr_t Value) const {
  for (auto const& Record : Records) {
    if (Record && Record->Resident && Record->CanonicalSlot == Value) {
      return true;
    }
  }
  return false;
}

bool WasmCallbackRegistry::SlotConflicts(uint64_t Slot, const Record* Current) const {
  if (Slot == 0 || Slot > std::numeric_limits<uintptr_t>::max()) {
    return true;
  }

  for (auto const& Candidate : Records) {
    if (!Candidate) {
      continue;
    }
    const uintptr_t Token = reinterpret_cast<uintptr_t>(&Candidate->Info);
    if (Slot == Token) {
      return true;
    }
    if (Candidate.get() != Current && Candidate->Resident && Candidate->CanonicalSlot == Slot) {
      return true;
    }
  }
  return false;
}

uintptr_t WasmCallbackRegistry::Make(
  const CallbackSignature* Signature, uintptr_t Target, uintptr_t Unpacker,
  void (*CallCallback)(uintptr_t GuestUnpacker, uintptr_t GuestTarget, void* Arguments)) {
  if (CallCallback == nullptr || (Signature != nullptr && !IsValidSignature(*Signature))) {
    return 0;
  }

  uintptr_t Token {};
  try {
    {
      std::lock_guard RegistryLock{Mutex};
      auto NewRecord = std::make_unique<Record>();
      NewRecord->Info = CallbackInstanceInfo{Signature, CallCallback, Unpacker, Target};
      Token = reinterpret_cast<uintptr_t>(&NewRecord->Info);
      if (Token == 0 || IsCanonicalSlot(Token)) {
        return 0;
      }

      Records.reserve(Records.size() + 1);
      Records.push_back(std::move(NewRecord));
    }

    if (Signature == nullptr) {
      return Token;
    }

    // Typed host thunks require a usable table index immediately. Publish the
    // record first, then finalize without holding the registry lock so this
    // call follows the same transaction path as explicit Finalize callers.
    const uintptr_t Slot = Finalize(Token, *Signature);
    if (Slot != 0) {
      return Slot;
    }

    // A failed transport transaction leaves no module or table slot, so a
    // Make call that returns failure can discard its pending record. A module
    // admitted with an unusable/colliding slot remains resident and must keep
    // its context address alive.
    std::lock_guard RegistryLock{Mutex};
    for (auto It = Records.begin(); It != Records.end(); ++It) {
      if (*It && reinterpret_cast<uintptr_t>(&(*It)->Info) == Token) {
        if (!(*It)->Resident) {
          Records.erase(It);
        }
        break;
      }
    }
    return 0;
  } catch (...) {
    return 0;
  }
}

uintptr_t WasmCallbackRegistry::Finalize(uintptr_t TokenOrSlot, const CallbackSignature& Signature) {
  if (TokenOrSlot == 0 || !IsValidSignature(Signature)) {
    return 0;
  }

  try {
    std::lock_guard RegistryLock{Mutex};
    // Tokens are compared to known record addresses only; an unknown uintptr_t
    // is never dereferenced. A known canonical slot is also accepted as an
    // alias, unless its value collides with an opaque token or another slot.
    Record* Callback = FindToken(TokenOrSlot);
    Record* SlotRecord = nullptr;
    for (auto const& Candidate : Records) {
      if (Candidate && Candidate->Resident && Candidate->CanonicalSlot == TokenOrSlot) {
        if (SlotRecord != nullptr) {
          return 0;
        }
        SlotRecord = Candidate.get();
      }
    }
    if (Callback != nullptr && SlotRecord != nullptr) {
      return 0;
    }
    if (Callback == nullptr) {
      Callback = SlotRecord;
    }
    if (Callback == nullptr) {
      return 0;
    }
    if (Callback->Info.Signature != nullptr &&
        !SignaturesMatch(*Callback->Info.Signature, Signature)) {
      return 0;
    }
    if (Callback->Resident) {
      return SlotConflicts(Callback->CanonicalSlot, Callback) ? 0 : Callback->CanonicalSlot;
    }
    if (GenerationExhausted || TransportConfig.Commit == nullptr) {
      return 0;
    }

    // Signature descriptors and their parameter arrays are required to have
    // static lifetime by CallbackABI.h. Keep the pointer used by the emitted
    // context, and preserve it across failed commit attempts for retry.
    Callback->Info.Signature = &Signature;

    std::optional<fextl::vector<uint8_t>> Module;
    try {
      Module = BuildCallbackTrampoline(Signature, reinterpret_cast<uintptr_t>(&Callback->Info), MaximumMemoryPages);
    } catch (...) {
      return 0;
    }
    if (!Module || Module->empty()) {
      return 0;
    }

    const uint32_t Generation = NextGeneration;
    uint64_t Slot = 0;
    if (!TransportConfig.Commit(TransportConfig.UserData, Generation, Module->data(), Module->size(), &Slot, 1)) {
      return 0;
    }

    // From this point the module is resident. All remaining work is scalar
    // state assignment and collision checks; the record was allocated and
    // inserted by Make before the transport could publish the slot.
    Callback->Resident = true;
    Callback->CanonicalSlot = Slot <= std::numeric_limits<uintptr_t>::max() ? static_cast<uintptr_t>(Slot) : 0;
    Callback->Generation = Generation;
    if (Generation == std::numeric_limits<uint32_t>::max()) {
      GenerationExhausted = true;
    } else {
      NextGeneration = Generation + 1;
    }

    if (SlotConflicts(Slot, Callback)) {
      Callback->Info.CallCallback = nullptr;
      for (auto const& Candidate : Records) {
        if (Candidate && reinterpret_cast<uintptr_t>(&Candidate->Info) == Slot) {
          Candidate->Info.CallCallback = nullptr;
        }
      }
      return 0;
    }
    return static_cast<uintptr_t>(Slot);
  } catch (...) {
    // The commit callback is synchronous and transactional. Allocation failure
    // before publication leaves the record pending and safe to retry.
    return 0;
  }
}

} // namespace FEXCore::CPU
