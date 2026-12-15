// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <string>
#include <string_view>

namespace FEX::HLE {

// Private one-shot handoff from a Wasm guest exec syscall to the FEX loader.
// This deliberately does not use FEX_'s configuration environment namespace.
inline constexpr char WasmGuestExecFilenameEnvironment[] = "__FEX_WASM_EXEC_FILENAME";

[[nodiscard]] bool IsWasmGuestExecFilenameEnvironment(std::string_view Entry) noexcept;
[[nodiscard]] bool HasWasmGuestExecFilenameEnvironment(char* const* Envp) noexcept;

// Construct Linux's bprm->exec spelling from the original execveat arguments.
// DirFD must be the caller's original value, before any CLOEXEC workaround dup.
[[nodiscard]] int BuildWasmGuestExecFilename(int DirFD, std::string_view Pathname, std::string& Result) noexcept;

// Pin a relative executable for ELF inspection and re-entry. A returned FD
// belongs to the caller and is close-on-exec. If the file can execute but
// cannot be read, FD remains -1 so the caller can defer to native execveat.
[[nodiscard]] int OpenWasmRelativeExecutable(int DirFD, const char* Pathname, int Flags, int& FD) noexcept;

// Open an independent readable, close-on-exec description of a held path FD.
[[nodiscard]] int ReopenWasmExecutablePathFD(int PathFD) noexcept;

// Encode an FD launch's logical name and its separate procfs executable link.
[[nodiscard]] int BuildWasmFDExecFilenameEnvironment(std::string_view Name, std::string_view ProcPath,
                                                    std::array<std::string, 2>& Result) noexcept;

[[nodiscard]] std::string_view WasmGuestProcExePath() noexcept;
void SetWasmGuestProcExePath(std::string_view Path) noexcept;

// Consume the private handoff in a newly executed FEX process. It is accepted
// only for an FEX FD/binfmt launch and removed from this process environment.
[[nodiscard]] int ConsumeWasmGuestExecFilename(char* const* Envp, bool IsFDLaunch, std::string& Result, bool& Present,
                                               int FEXFD = -1, int AuxExecFD = -1) noexcept;

} // namespace FEX::HLE
