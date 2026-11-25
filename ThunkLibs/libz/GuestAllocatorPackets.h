// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXWasm::LibZInternal {
struct GuestAllocatePacket {
  uint64_t Opaque;
  uint32_t Items;
  uint32_t Size;
  uint64_t Result;
};

struct GuestFreePacket {
  uint64_t Opaque;
  uint64_t Address;
};

static_assert(sizeof(GuestAllocatePacket) == 24);
static_assert(sizeof(GuestFreePacket) == 16);
} // namespace FEXWasm::LibZInternal
