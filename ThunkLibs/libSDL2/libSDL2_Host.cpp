// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|SDL2
$end_info$
*/

#include "SDL2BridgeRuntime.h"
#include "common/Host.h"

#include "thunkgen_host_libSDL2.inl"

static int fexfn_impl_libSDL2_SDL_Init(uint32_t flags) {
  return ::SDL_Init(flags);
}

static void fexfn_impl_libSDL2_SDL_Quit(void) {
  ::SDL_Quit();
}

static const char* fexfn_impl_libSDL2_SDL_GetError(void) {
  return ::SDL_GetError();
}

static SDL_Window* fexfn_impl_libSDL2_SDL_CreateWindow(const char* title, int x, int y,
                                                       int w, int h, uint32_t flags) {
  return ::SDL_CreateWindow(title, x, y, w, h, flags);
}

static void fexfn_impl_libSDL2_SDL_DestroyWindow(SDL_Window* window) {
  ::SDL_DestroyWindow(window);
}

static SDL_Surface* fexfn_impl_libSDL2_SDL_GetWindowSurface(SDL_Window* window) {
  return ::SDL_GetWindowSurface(window);
}

static int fexfn_impl_libSDL2_SDL_UpdateWindowSurface(SDL_Window* window) {
  return ::SDL_UpdateWindowSurface(window);
}

static int fexfn_impl_libSDL2_SDL_UpdateWindowSurfaceRects(SDL_Window* window,
                                                           const SDL_Rect* rects,
                                                           int numrects) {
  return ::SDL_UpdateWindowSurfaceRects(window, rects, numrects);
}

static SDL_Renderer* fexfn_impl_libSDL2_SDL_CreateRenderer(SDL_Window* window,
                                                           int index, uint32_t flags) {
  return ::SDL_CreateRenderer(window, index, flags);
}

static void fexfn_impl_libSDL2_SDL_DestroyRenderer(SDL_Renderer* renderer) {
  ::SDL_DestroyRenderer(renderer);
}

static int fexfn_impl_libSDL2_SDL_SetRenderDrawColor(SDL_Renderer* renderer,
                                                     uint8_t r, uint8_t g,
                                                     uint8_t b, uint8_t a) {
  return ::SDL_SetRenderDrawColor(renderer, r, g, b, a);
}

static SDL_Texture* fexfn_impl_libSDL2_SDL_CreateTexture(SDL_Renderer* renderer,
                                                         uint32_t format, int access,
                                                         int w, int h) {
  return ::SDL_CreateTexture(renderer, format, access, w, h);
}

static void fexfn_impl_libSDL2_SDL_DestroyTexture(SDL_Texture* texture) {
  ::SDL_DestroyTexture(texture);
}

static int fexfn_impl_libSDL2_SDL_UpdateTexture(SDL_Texture* texture,
                                                const SDL_Rect* rect,
                                                const void* pixels, int pitch) {
  return ::SDL_UpdateTexture(texture, rect, pixels, pitch);
}

static int fexfn_impl_libSDL2_SDL_RenderClear(SDL_Renderer* renderer) {
  return ::SDL_RenderClear(renderer);
}

static int fexfn_impl_libSDL2_SDL_RenderCopy(SDL_Renderer* renderer,
                                             SDL_Texture* texture,
                                             const SDL_Rect* srcrect,
                                             const SDL_Rect* dstrect) {
  return ::SDL_RenderCopy(renderer, texture, srcrect, dstrect);
}

static void fexfn_impl_libSDL2_SDL_RenderPresent(SDL_Renderer* renderer) {
  ::SDL_RenderPresent(renderer);
}

static int fexfn_impl_libSDL2_SDL_PollEvent(SDL_Event* event) {
  return ::SDL_PollEvent(event);
}

static uint32_t fexfn_impl_libSDL2_SDL_GetTicks(void) {
  return ::SDL_GetTicks();
}

static uint64_t fexfn_impl_libSDL2_SDL_GetTicks64(void) {
  return ::SDL_GetTicks64();
}

static void fexfn_impl_libSDL2_SDL_Delay(uint32_t ms) {
  ::SDL_Delay(ms);
}

EXPORTS(libSDL2)
