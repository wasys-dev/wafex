// SPDX-License-Identifier: MIT
#include "FEXWasm/AuxiliaryFileMappingScope.h"

#include <unistd.h>

namespace FEX::HLE {
namespace {
  thread_local const WasmAuxiliaryFileMappingScope* ActiveScope {};
}

WasmAuxiliaryFileMappingScope::WasmAuxiliaryFileMappingScope(const WasmAuxiliaryFileMappingSession& Session_) noexcept
  : Session {Session_}
  , Previous {ActiveScope}
  , OwnerPID {::getpid()} {
  ActiveScope = this;
}

WasmAuxiliaryFileMappingScope::~WasmAuxiliaryFileMappingScope() {
  ActiveScope = Previous;
}

const WasmAuxiliaryFileMappingSession* WasmAuxiliaryFileMappingScope::Current() noexcept {
  if (ActiveScope == nullptr || ActiveScope->OwnerPID != ::getpid()) {
    return nullptr;
  }
  return &ActiveScope->Session;
}
} // namespace FEX::HLE
