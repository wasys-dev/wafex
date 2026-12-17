// SPDX-License-Identifier: MIT
#pragma once

#include "Tools/LinuxEmulation/PrivateFileMapping.h"

#include <sys/types.h>

namespace FEX::HLE {
// Trusted launchers install this scope around execution on the calling
// thread. The launcher must protect its transport descriptor and keep the
// broker alive until the bound execution has stopped.
class WasmAuxiliaryFileMappingScope final {
public:
  explicit WasmAuxiliaryFileMappingScope(const WasmAuxiliaryFileMappingSession& Session) noexcept;
  ~WasmAuxiliaryFileMappingScope();
  WasmAuxiliaryFileMappingScope(const WasmAuxiliaryFileMappingScope&) = delete;
  WasmAuxiliaryFileMappingScope& operator=(const WasmAuxiliaryFileMappingScope&) = delete;

  // Borrowed for the lifetime of the current scope on its owner thread.
  [[nodiscard]] static const WasmAuxiliaryFileMappingSession* Current() noexcept;

  // Classify a borrowed descriptor without creating a local reference whose
  // eventual close would discard guest POSIX record locks on this inode.
  [[nodiscard]] static bool IsCurrentWritableFile(int FD) noexcept;

private:
  WasmAuxiliaryFileMappingSession Session;
  const WasmAuxiliaryFileMappingScope* Previous;
  pid_t OwnerPID;
};
} // namespace FEX::HLE
