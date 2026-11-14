// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/CPUBackend.h"

namespace FEXCore::Context {
class ContextImpl;
}

namespace FEXCore::Core {
struct InternalThreadState;
}

namespace FEXCore::CPU {
class CodeManager;

[[nodiscard]] fextl::unique_ptr<CPUBackend> CreateWasm64JITCore(FEXCore::Context::ContextImpl* Context,
                                                                 FEXCore::Core::InternalThreadState* Thread,
                                                                 CodeManager& CodeManager);
} // namespace FEXCore::CPU
