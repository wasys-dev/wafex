// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Thunk/CallbackABI.h"
#include "Interface/Utils/LinuxModuleTransport.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace FEXCore::CPU {

class WasmCallbackRegistry final {
public:
  explicit WasmCallbackRegistry(uint64_t MaximumMemoryPages);
  // The owner must ensure callbacks are quiescent before destroying the registry.
  ~WasmCallbackRegistry();

  WasmCallbackRegistry(const WasmCallbackRegistry&) = delete;
  WasmCallbackRegistry& operator=(const WasmCallbackRegistry&) = delete;
  WasmCallbackRegistry(WasmCallbackRegistry&&) = delete;
  WasmCallbackRegistry& operator=(WasmCallbackRegistry&&) = delete;

  // A typed Make finalizes immediately and returns its canonical table slot;
  // an untyped Make returns an opaque token for a later Finalize call.
  uintptr_t Make(const CallbackSignature* Signature, uintptr_t Target, uintptr_t Unpacker,
                 void (*CallCallback)(uintptr_t GuestUnpacker, uintptr_t GuestTarget, void* Arguments));
  uintptr_t Finalize(uintptr_t TokenOrSlot, const CallbackSignature& Signature);

private:
  struct Record;
  struct RetiredInfoStore;
  static RetiredInfoStore& GetRetiredInfoStore();

  Record* FindToken(uintptr_t Token) const;
  bool IsCanonicalSlot(uintptr_t Value) const;
  bool SlotConflicts(uint64_t Slot, const Record* Current) const;

  LinuxModuleTransport Transport;
  BatchModuleCodeManager::Config TransportConfig;
  uint64_t MaximumMemoryPages;
  std::vector<std::unique_ptr<Record>> Records;
  uint32_t NextGeneration = 0;
  bool GenerationExhausted = false;
  std::mutex Mutex;
};

} // namespace FEXCore::CPU
