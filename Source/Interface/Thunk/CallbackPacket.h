// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU {
struct CallbackInstanceInfo;
}

#ifndef WASM64_CALLBACK_PACKET_ABI_DECLARED
#define WASM64_CALLBACK_PACKET_ABI_DECLARED

// A guest-memory fault while transferring a callback packet must unwind the
// host thunk back to WafexThunk, where the materialized guest fault is
// handed back to the JIT. This type is private to the FEX runtime/thunk ABI.
struct FEX_DEFAULT_VISIBILITY Wasm64CallbackPacketFault final {};

extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] bool Wasm64InvokeGuestCallbackPacket(
  const FEXCore::CPU::CallbackInstanceInfo* GuestCall, void* HostPacket, std::size_t Size, std::size_t Alignment);

// Invoke an x86-64 unpacker synchronously from the current thunk frame. The
// caller supplies both guest code addresses and owns the host packet. Invalid
// inputs and guest faults return false; guest faults remain materialized.
extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] bool Wasm64InvokeGuestCallbackPacket64(
  uint64_t Unpacker, uint64_t Target, void* HostPacket, std::size_t Size, std::size_t Alignment);

#endif // WASM64_CALLBACK_PACKET_ABI_DECLARED
