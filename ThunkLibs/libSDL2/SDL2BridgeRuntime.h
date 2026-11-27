// SPDX-License-Identifier: MIT
#pragma once

#include "DisplayBridgeHooks.h"
#include "SDL2ThinABI.h"

namespace fex::sdl2 {

void ResetBridgeStateForTesting() noexcept;
int32_t GetWindowSurfaceHandle(const SDL_Window* window) noexcept;

} // namespace fex::sdl2
