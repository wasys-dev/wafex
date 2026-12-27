// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Runtime/GuestAddressSpace.h"

#include <cstdint>

namespace FEXCore::CPU {

// Verify that a single uniform-protection span returned by TranslateLocked
// (contained within one mapping region) denies write access at its start.
inline bool IsGuestSpanReadOnly(const WasmGuestAddressSpace& AddressSpace, uint64_t SpanAddress, uint64_t SpanLength,
                                const WasmGuestMemoryReadGuard& Guard) noexcept {
  if (SpanLength == 0) {
    return true;
  }
  const auto WriteAccess = AddressSpace.CheckLocked(SpanAddress, SpanLength, WasmGuestAddressSpace::Write, Guard);
  return WriteAccess.Kind == WasmGuestAddressSpace::CheckKind::Protection && WriteAccess.Address == SpanAddress &&
         (WriteAccess.Protection & WasmGuestAddressSpace::Write) == 0;
}

// Verify that every mapped span across [GuestAddress, GuestAddress + Length)
// is readable and non-writable under the held memory read guard.
inline bool IsGuestRangeStrictlyReadOnly(const WasmGuestAddressSpace& AddressSpace, uint64_t GuestAddress, uint64_t Length,
                                         const WasmGuestMemoryReadGuard& Guard) noexcept {
  if (Length == 0) {
    return true;
  }
  const auto ReadAccess = AddressSpace.CheckLocked(GuestAddress, Length, WasmGuestAddressSpace::Read, Guard);
  if (ReadAccess.Kind != WasmGuestAddressSpace::CheckKind::None) {
    return false;
  }
  uint64_t Cursor = GuestAddress;
  uint64_t Remaining = Length;
  while (Remaining != 0) {
    const auto Span = AddressSpace.TranslateLocked(Cursor, Remaining, WasmGuestAddressSpace::Read, Guard);
    if (Span.Kind != WasmGuestAddressSpace::CheckKind::None || Span.Length == 0 || Span.Length > Remaining) {
      return false;
    }
    if (!IsGuestSpanReadOnly(AddressSpace, Cursor, Span.Length, Guard)) {
      return false;
    }
    Cursor += Span.Length;
    Remaining -= Span.Length;
  }
  return true;
}

} // namespace FEXCore::CPU
