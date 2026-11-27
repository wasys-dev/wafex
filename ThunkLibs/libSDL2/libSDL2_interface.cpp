// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <common/GeneratorInterface.h>

#include "SDL2ThinABI.h"

template<auto>
struct fex_gen_config {};

template<typename>
struct fex_gen_type {};

template<auto, int, typename = void>
struct fex_gen_param {};

template<>
struct fex_gen_config<&::SDL_Init> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_Quit> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_GetError> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_CreateWindow> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_DestroyWindow> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_GetWindowSurface> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_UpdateWindowSurface> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::SDL_UpdateWindowSurfaceRects> : fexgen::custom_host_impl {};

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
