// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#ifndef WASM64_CALLBACK_ABI_DEFINED
#define WASM64_CALLBACK_ABI_DEFINED

namespace FEXCore::CPU {
enum class CallbackValueType : uint8_t {
  Void = 0,
  I32 = 0x7f,
  I64 = 0x7e,
  F32 = 0x7d,
  F64 = 0x7c,
};

// The packer has the described callback signature with one leading i64
// context pointer. Both the descriptor and its parameter array are static.
struct CallbackSignature {
  std::span<const CallbackValueType> Parameters;
  CallbackValueType Result;
  uintptr_t Packer;
};

struct CallbackInstanceInfo {
  const CallbackSignature* Signature;
  void (*CallCallback)(uintptr_t GuestUnpacker, uintptr_t GuestTarget, void* Arguments);
  uintptr_t GuestUnpacker;
  uintptr_t GuestTarget;
};
} // namespace FEXCore::CPU

#endif // WASM64_CALLBACK_ABI_DEFINED
