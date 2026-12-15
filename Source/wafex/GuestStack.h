// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace FEXCore::Core {
struct InternalThreadState;
struct CpuStateFrame;
} // namespace FEXCore::Core

namespace FEX::HLE {
class SyscallMmapInterface;
class SyscallHandler;

#ifndef WASM64_GUEST_STACK_STRUCTS_INCLUDED
#define WASM64_GUEST_STACK_STRUCTS_INCLUDED

struct WasmGuestStack {
  uintptr_t Base {};
  size_t Size {};
};

struct WasmGuestAuxiliaryEntry {
  std::uint64_t Type;
  std::uint64_t Value;
};

struct WasmGuestInitialStackState {
  std::uint64_t StackPointer;
  std::uint64_t AuxvAddress;
  std::uint64_t AuxvSize;
};

#endif // WASM64_GUEST_STACK_STRUCTS_INCLUDED

[[nodiscard]] std::optional<WasmGuestStack>
AllocateWasmGuestStack(FEXCore::Core::InternalThreadState* Thread, SyscallMmapInterface* Handler, size_t Size, bool Executable);

// Builds the x86 initial stack in a host buffer, then copies the complete image
// through the guest address-space translation path. Guest pointer values in
// argv/envp/auxv remain guest virtual addresses.
[[nodiscard]] int BuildWasmGuestInitialStack(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestStackBase, std::uint64_t GuestStackSize, bool GuestIs64Bit,
  std::span<const std::string_view> Arguments, std::span<const std::string_view> Environment, std::string_view ExecuteFilename,
  std::span<const WasmGuestAuxiliaryEntry> AuxiliaryEntries, std::string_view PlatformName, WasmGuestInitialStackState& Result) noexcept;

// Initializes the 32-bit x86 AT_SYSINFO stub through guest-address translation.
[[nodiscard]] int InitializeWasmGuestVSyscall(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler,
                                              FEXCore::Core::InternalThreadState* Thread, std::uint64_t GuestAddress) noexcept;
} // namespace FEX::HLE
