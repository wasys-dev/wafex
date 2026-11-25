// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXWasm::LibZInternal {

struct BackInputPacket {
  uint64_t Opaque;
  uint64_t Address;
  uint32_t Length;
  uint32_t Reserved;
};

struct BackOutputPacket {
  uint64_t Opaque;
  uint64_t Address;
  uint32_t Length;
  int32_t Result;
};

static_assert(sizeof(BackInputPacket) == 24);
static_assert(sizeof(BackOutputPacket) == 24);

} // namespace FEXWasm::LibZInternal
