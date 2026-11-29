// SPDX-License-Identifier: MIT
#pragma once

#include "DisplayBridgeHooks.h"
#include "SDL2ThinABI.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

int FEXWasmSDL2CopyError(uint64_t dst_guest_addr, uint32_t capacity);
int FEXWasmSDL2CopyHint(const char* name, uint64_t dst_guest_addr, uint32_t capacity);
int FEXWasmSDL2GetWindowSize(SDL_Window* window, uint64_t out_w_guest_addr, uint64_t out_h_guest_addr);
int FEXWasmSDL2UploadWindowPixels(SDL_Window* window, uint64_t src_pixels_guest_addr, int src_pitch,
                                 int w, int h);
int FEXWasmSDL2GetKeyboardState(uint64_t dst_guest_addr, uint32_t capacity,
                                uint64_t out_numkeys_guest_addr);

#ifdef __cplusplus
}
#endif

namespace fex::sdl2 {

void ResetBridgeStateForTesting() noexcept;
int32_t GetWindowSurfaceHandle(const SDL_Window* window) noexcept;
bool GetWindowDimensions(const SDL_Window* window, int* w, int* h) noexcept;
uint32_t* GetWindowPixels(SDL_Window* window, int* w, int* h, int* pitch) noexcept;
int GetTextureHeight(const SDL_Texture* texture) noexcept;
bool CopyKeyboardState(uint8_t* out_state, size_t capacity, int* out_numkeys) noexcept;

} // namespace fex::sdl2
