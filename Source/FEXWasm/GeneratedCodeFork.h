// SPDX-License-Identifier: MIT
#pragma once

namespace FEXCore::Core {
struct InternalThreadState;
}

namespace FEXCore::CPU {
[[nodiscard]] bool ResetWasmGeneratedCodeAfterFork(FEXCore::Core::InternalThreadState* Thread);
} // namespace FEXCore::CPU
