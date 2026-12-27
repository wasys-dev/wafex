// SPDX-License-Identifier: MIT
#pragma once
#include "GuestMemory.h"
#include <limits>

// The provider owns translation, write permission and synchronization.
// Both providers use the same width, operation and returned-value rules.
namespace FEXCore::CPU::GuestAtomic {
inline uint64_t WidthMask(uint32_t Width) noexcept {
  switch (Width) {
  case 1: return 0xFFULL;
  case 2: return 0xFFFFULL;
  case 4: return 0xFFFFFFFFULL;
  case 8: return std::numeric_limits<uint64_t>::max();
  default: return 0;
  }
}

inline bool IsValidAtomicOperation(uint32_t Operation) noexcept {
  return Operation <= static_cast<uint32_t>(WasmGuestAtomicOperation::Negate);
}

inline uint64_t ApplyAtomicOperation(uint64_t Old, uint64_t Value, uint64_t Expected, uint32_t Width, uint32_t Operation) noexcept {
  const uint64_t Mask = WidthMask(Width);
  Old &= Mask;
  Value &= Mask;

  switch (static_cast<WasmGuestAtomicOperation>(Operation)) {
  case WasmGuestAtomicOperation::CompareExchange: return Old == (Expected & Mask) ? Value : Old;
  case WasmGuestAtomicOperation::Swap: return Value;
  case WasmGuestAtomicOperation::Add: return (Old + Value) & Mask;
  case WasmGuestAtomicOperation::Subtract: return (Old - Value) & Mask;
  case WasmGuestAtomicOperation::And: return Old & Value;
  case WasmGuestAtomicOperation::Clear: return Old & ~Value & Mask;
  case WasmGuestAtomicOperation::Or: return (Old | Value) & Mask;
  case WasmGuestAtomicOperation::Xor: return (Old ^ Value) & Mask;
  case WasmGuestAtomicOperation::Negate: return (uint64_t {0} - Old) & Mask;
  }
  __builtin_unreachable();
}

inline bool ShouldWriteAtomic(uint64_t Old, uint64_t Expected, uint32_t Width, uint32_t Operation) noexcept {
  const uint64_t Mask = WidthMask(Width);
  return Operation != static_cast<uint32_t>(WasmGuestAtomicOperation::CompareExchange) || (Old & Mask) == (Expected & Mask);
}

template<typename T>
inline uint64_t ExecuteFastPathAtomic(uint64_t HostAddress, uint64_t Value, uint64_t Expected, uint32_t Operation) noexcept {
  auto* Ptr = reinterpret_cast<T*>(static_cast<uintptr_t>(HostAddress));
  switch (static_cast<WasmGuestAtomicOperation>(Operation)) {
  case WasmGuestAtomicOperation::CompareExchange: {
    T ExpectedVal = static_cast<T>(Expected);
    __atomic_compare_exchange_n(Ptr, &ExpectedVal, static_cast<T>(Value), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return static_cast<uint64_t>(ExpectedVal);
  }
  case WasmGuestAtomicOperation::Swap:
    return static_cast<uint64_t>(__atomic_exchange_n(Ptr, static_cast<T>(Value), __ATOMIC_SEQ_CST));
  case WasmGuestAtomicOperation::Add:
    return static_cast<uint64_t>(__atomic_fetch_add(Ptr, static_cast<T>(Value), __ATOMIC_SEQ_CST));
  case WasmGuestAtomicOperation::Subtract:
    return static_cast<uint64_t>(__atomic_fetch_sub(Ptr, static_cast<T>(Value), __ATOMIC_SEQ_CST));
  case WasmGuestAtomicOperation::And:
    return static_cast<uint64_t>(__atomic_fetch_and(Ptr, static_cast<T>(Value), __ATOMIC_SEQ_CST));
  case WasmGuestAtomicOperation::Clear:
    return static_cast<uint64_t>(__atomic_fetch_and(Ptr, static_cast<T>(~static_cast<T>(Value)), __ATOMIC_SEQ_CST));
  case WasmGuestAtomicOperation::Or:
    return static_cast<uint64_t>(__atomic_fetch_or(Ptr, static_cast<T>(Value), __ATOMIC_SEQ_CST));
  case WasmGuestAtomicOperation::Xor:
    return static_cast<uint64_t>(__atomic_fetch_xor(Ptr, static_cast<T>(Value), __ATOMIC_SEQ_CST));
  case WasmGuestAtomicOperation::Negate: {
    T Old = __atomic_load_n(Ptr, __ATOMIC_RELAXED);
    for (;;) {
      const T New = static_cast<T>(T {0} - Old);
      if (__atomic_compare_exchange_n(Ptr, &Old, New, true, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        return static_cast<uint64_t>(Old);
      }
    }
  }
  }
  __builtin_unreachable();
}
} // namespace FEXCore::CPU::GuestAtomic
