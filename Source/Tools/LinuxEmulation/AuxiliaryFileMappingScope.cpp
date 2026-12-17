// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/AuxiliaryFileMappingScope.h"

#include <cerrno>
#include <sys/stat.h>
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

bool WasmAuxiliaryFileMappingScope::IsCurrentWritableFile(int FD) noexcept {
  const int SavedErrno = errno;
  const auto* Scope = Current();
  struct stat Status {};
  const bool Matches = FD >= 0 && Scope != nullptr && Scope->Writable && Scope->Memory && Scope->Client && Scope->ManagedFileIdentity &&
                       ::fstat(FD, &Status) == 0 && S_ISREG(Status.st_mode) &&
                       Scope->ManagedFileIdentity->first == static_cast<std::uint64_t>(Status.st_dev) &&
                       Scope->ManagedFileIdentity->second == static_cast<std::uint64_t>(Status.st_ino);
  errno = SavedErrno;
  return Matches;
}
} // namespace FEX::HLE
