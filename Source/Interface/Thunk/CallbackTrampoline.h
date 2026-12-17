// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Thunk/CallbackABI.h"

#include <FEXCore/fextl/vector.h>

#include <cstdint>
#include <optional>

namespace FEXCore::CPU {
// Builds a typed guest callback export that tail-calls the supplied helper slot.
// The generated module imports the host memory64 and table64 runtime objects.
std::optional<fextl::vector<uint8_t>> BuildCallbackTrampoline(const CallbackSignature& Signature, uintptr_t Context,
                                                              uint64_t MaximumMemoryPages);
} // namespace FEXCore::CPU
