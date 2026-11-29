// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <common/GeneratorInterface.h>

#include "SDL2ThinABI.h"
#include "SDL2BridgeRuntime.h"

template<auto>
struct fex_gen_config {};

template<typename>
struct fex_gen_type {};

template<auto, int, typename = void>
struct fex_gen_param {};

template<>
struct fex_gen_type<SDL_Window> : fexgen::opaque_type {};

template<>
struct fex_gen_type<SDL_Renderer> : fexgen::opaque_type {};

template<>
struct fex_gen_type<SDL_Texture> : fexgen::opaque_type {};

template<>
struct fex_gen_type<SDL_Point> : fexgen::opaque_type {};

template<>
struct fex_gen_type<SDL_AudioSpec> : fexgen::opaque_type {};

template<>
struct fex_gen_config<&::SDL_Init> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_Quit> : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::SDL_GetError> : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::SDL_CreateWindow> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_DestroyWindow> : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::SDL_GetWindowSurface> : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::SDL_UpdateWindowSurface> : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::SDL_UpdateWindowSurfaceRects> : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::SDL_CreateRenderer> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_DestroyRenderer> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_SetRenderDrawColor> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_CreateTexture> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_DestroyTexture> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_UpdateTexture> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_RenderClear> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_RenderCopy> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_RenderPresent> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_PollEvent> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_GetTicks> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_GetTicks64> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_Delay> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_GL_CreateContext> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_GL_DeleteContext> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_GL_MakeCurrent> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_GL_SwapWindow> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_GL_SetAttribute> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_GL_SetSwapInterval> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::FEXWasmSDL2CopyError>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::FEXWasmSDL2GetWindowSize>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::FEXWasmSDL2UploadWindowPixels>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::SDL_GetWindowSize> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_SetWindowTitle> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_SetRenderDrawBlendMode> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_RenderCopyEx> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_GetKeyboardState>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::SDL_Vulkan_LoadLibrary> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_Vulkan_GetInstanceExtensions>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::SDL_Vulkan_CreateSurface> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_Vulkan_GetDrawableSize> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::FEXWasmSDL2GetKeyboardState>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::SDL_ClearError> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_SetHint> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::FEXWasmSDL2CopyHint>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::SDL_SetWindowSize> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_RenderSetLogicalSize> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_RenderDrawPoint> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_RenderDrawLine> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_RenderDrawRect> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_SetTextureBlendMode> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_SetTextureAlphaMod> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_SetTextureColorMod> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_QueryTexture> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_GetMouseState> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_ShowCursor> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_SetRelativeMouseMode> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_StartTextInput> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_StopTextInput> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_GetPerformanceCounter> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_GetPerformanceFrequency> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_OpenAudioDevice>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::SDL_PauseAudioDevice>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::SDL_QueueAudio> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_GetQueuedAudioSize> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_ClearQueuedAudio> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_CloseAudioDevice>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::SDL_RenderFillRect> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_RenderFillRects> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_UpdateYUVTexture> : fexgen::custom_host_impl {};
