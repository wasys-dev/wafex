// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Thunk/CallbackABI.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

#ifndef WASM64_CALLBACK_PACKER_DEFINED
#define WASM64_CALLBACK_PACKER_DEFINED

namespace FEXCore::CPU {
namespace CallbackPackerDetail {
template <typename> inline constexpr bool UnsupportedCallbackType = false;

template <typename T> consteval CallbackValueType ValueType() {
  using Value = std::remove_cv_t<T>;

  if constexpr (std::is_void_v<Value>) {
    return CallbackValueType::Void;
  } else if constexpr (std::is_pointer_v<Value>) {
    static_assert(sizeof(Value) == sizeof(uint64_t),
                  "Wasm callback pointers use the memory64 i64 ABI");
    return CallbackValueType::I64;
  } else if constexpr (std::is_enum_v<Value>) {
    return ValueType<std::underlying_type_t<Value>>();
  } else if constexpr (std::is_integral_v<Value>) {
    if constexpr (sizeof(Value) <= sizeof(uint32_t)) {
      return CallbackValueType::I32;
    } else if constexpr (sizeof(Value) == sizeof(uint64_t)) {
      return CallbackValueType::I64;
    } else {
      static_assert(UnsupportedCallbackType<Value>,
                    "Wasm callback integers must be at most 64 bits");
    }
  } else if constexpr (std::is_same_v<Value, float>) {
    return CallbackValueType::F32;
  } else if constexpr (std::is_same_v<Value, double>) {
    return CallbackValueType::F64;
  } else {
    static_assert(UnsupportedCallbackType<Value>,
                  "Wasm callback arguments and results must be void, <=64-bit "
                  "scalar integers/enums, pointers, float, or double");
  }
}

template <typename Signature> struct SignatureBuilder {
  template <auto Packer> static const CallbackSignature *Get() {
    static_assert(UnsupportedCallbackType<Signature>,
                  "Wasm callbacks must use a fixed-arity function signature");
    return nullptr;
  }
};

template <typename Result, typename... Args>
struct SignatureBuilder<Result(Args...)> {
  template <auto Packer> static const CallbackSignature *Get() {
    using ExpectedPacker = Result (*)(CallbackInstanceInfo *, Args...);
    static_assert(std::is_convertible_v<decltype(Packer), ExpectedPacker>,
                  "Wasm callback packers must take CallbackInstanceInfo* "
                  "followed by the callback arguments");

    static constexpr std::array<CallbackValueType, sizeof...(Args)> Parameters{
        ValueType<Args>()...};
    static const CallbackSignature Signature{
        std::span<const CallbackValueType>{Parameters},
        ValueType<Result>(),
        reinterpret_cast<uintptr_t>(Packer),
    };
    return &Signature;
  }
};
} // namespace CallbackPackerDetail

template <typename Signature, auto Packer>
const CallbackSignature *GetWasmCallbackSignature() {
  static_assert(sizeof(uintptr_t) == sizeof(uint64_t),
                "Wasm callback table slots require the memory64 ABI");
  return CallbackPackerDetail::SignatureBuilder<Signature>::template Get<
      Packer>();
}
} // namespace FEXCore::CPU

#endif // WASM64_CALLBACK_PACKER_DEFINED
