// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|SDL2
$end_info$
*/

#include "SDL2BridgeRuntime.h"
#include "common/Host.h"
#include "FEXWasm/ThunkArguments.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "thunkgen_host_libSDL2.inl"

namespace {
struct FreeDeleter {
  void operator()(void* p) const noexcept { std::free(p); }
};
template <typename T>
using HostBuf = std::unique_ptr<T[], FreeDeleter>;

template <typename T>
HostBuf<T> AllocHostBuf(size_t count) noexcept {
  if (count == 0) {
    return {};
  }
  return HostBuf<T>{static_cast<T*>(std::calloc(count, sizeof(T)))};
}
} // namespace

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
  char title_buf[512] = {};
  const char* host_title = nullptr;
  if (title) {
    size_t len = 0;
    const auto res =
        FEXWasmReadThunkString(title_buf, reinterpret_cast<uint64_t>(title), sizeof(title_buf), &len);
    if (res == FEXWasmThunkStringReadResult::GuestFault) {
      return nullptr;
    }
    host_title = (res == FEXWasmThunkStringReadResult::Success) ? title_buf : "";
  }
  return ::SDL_CreateWindow(host_title, x, y, w, h, flags);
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
  if (!rects || numrects <= 0) {
    return ::SDL_UpdateWindowSurfaceRects(window, nullptr, numrects);
  }
  auto local_rects = AllocHostBuf<SDL_Rect>(static_cast<size_t>(numrects));
  if (!local_rects ||
      !FEXWasmReadThunkArguments(local_rects.get(), reinterpret_cast<uint64_t>(rects),
                                 static_cast<size_t>(numrects) * sizeof(SDL_Rect))) {
    return -1;
  }
  return ::SDL_UpdateWindowSurfaceRects(window, local_rects.get(), numrects);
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
  SDL_Rect local_rect{};
  const SDL_Rect* host_rect = nullptr;
  if (rect) {
    if (!FEXWasmReadThunkArguments(&local_rect, reinterpret_cast<uint64_t>(rect),
                                   sizeof(local_rect))) {
      return -1;
    }
    host_rect = &local_rect;
  }
  const int rows = host_rect ? host_rect->h : fex::sdl2::GetTextureHeight(texture);
  if (!pixels || rows <= 0 || pitch <= 0) {
    return ::SDL_UpdateTexture(texture, host_rect, nullptr, pitch);
  }
  const size_t total_bytes = static_cast<size_t>(rows) * static_cast<size_t>(pitch);
  auto local_pixels = AllocHostBuf<uint8_t>(total_bytes);
  if (!local_pixels ||
      !FEXWasmReadThunkArguments(local_pixels.get(), reinterpret_cast<uint64_t>(pixels),
                                 total_bytes)) {
    return -1;
  }
  return ::SDL_UpdateTexture(texture, host_rect, local_pixels.get(), pitch);
}

static int fexfn_impl_libSDL2_SDL_RenderClear(SDL_Renderer* renderer) {
  return ::SDL_RenderClear(renderer);
}

static int fexfn_impl_libSDL2_SDL_RenderCopy(SDL_Renderer* renderer,
                                             SDL_Texture* texture,
                                             const SDL_Rect* srcrect,
                                             const SDL_Rect* dstrect) {
  SDL_Rect local_src{};
  SDL_Rect local_dst{};
  const SDL_Rect* host_src = nullptr;
  const SDL_Rect* host_dst = nullptr;
  if (srcrect) {
    if (!FEXWasmReadThunkArguments(&local_src, reinterpret_cast<uint64_t>(srcrect),
                                   sizeof(local_src))) {
      return -1;
    }
    host_src = &local_src;
  }
  if (dstrect) {
    if (!FEXWasmReadThunkArguments(&local_dst, reinterpret_cast<uint64_t>(dstrect),
                                   sizeof(local_dst))) {
      return -1;
    }
    host_dst = &local_dst;
  }
  return ::SDL_RenderCopy(renderer, texture, host_src, host_dst);
}

static void fexfn_impl_libSDL2_SDL_RenderPresent(SDL_Renderer* renderer) {
  ::SDL_RenderPresent(renderer);
}

static int fexfn_impl_libSDL2_SDL_PollEvent(SDL_Event* event) {
  SDL_Event local_ev{};
  const int rc = ::SDL_PollEvent(&local_ev);
  if (rc == 1 && event &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(event), &local_ev, sizeof(local_ev))) {
    return 0;
  }
  return rc;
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

static int fexfn_impl_libSDL2_FEXWasmSDL2CopyError(uint64_t dst_guest_addr, uint32_t capacity) {
  if (!dst_guest_addr || capacity == 0) {
    return -1;
  }
  const char* err = ::SDL_GetError();
  const size_t len = err ? std::strlen(err) : 0;
  const size_t copy_len = std::min<size_t>(len, static_cast<size_t>(capacity) - 1);
  auto buf = AllocHostBuf<char>(copy_len + 1);
  if (!buf) {
    return -1;
  }
  if (copy_len > 0) {
    std::memcpy(buf.get(), err, copy_len);
  }
  return FEXWasmWriteThunkResult(dst_guest_addr, buf.get(), copy_len + 1) ? 0 : -1;
}

static int fexfn_impl_libSDL2_FEXWasmSDL2GetWindowSize(SDL_Window* window, uint64_t out_w_guest_addr,
                                                       uint64_t out_h_guest_addr) {
  int w = 0;
  int h = 0;
  if (!fex::sdl2::GetWindowDimensions(window, &w, &h)) {
    return -1;
  }
  if (out_w_guest_addr && !FEXWasmWriteThunkResult(out_w_guest_addr, &w, sizeof(w))) {
    return -1;
  }
  if (out_h_guest_addr && !FEXWasmWriteThunkResult(out_h_guest_addr, &h, sizeof(h))) {
    return -1;
  }
  return 0;
}

static int fexfn_impl_libSDL2_FEXWasmSDL2UploadWindowPixels(SDL_Window* window,
                                                            uint64_t src_pixels_guest_addr,
                                                            int src_pitch, int w, int h) {
  int dst_w = 0;
  int dst_h = 0;
  int dst_pitch = 0;
  uint32_t* dst = fex::sdl2::GetWindowPixels(window, &dst_w, &dst_h, &dst_pitch);
  if (!dst || !src_pixels_guest_addr || src_pitch <= 0 || w <= 0 || h <= 0) {
    return -1;
  }
  const int copy_w = std::min(w, dst_w);
  const int copy_h = std::min(h, dst_h);
  const size_t row_bytes = static_cast<size_t>(copy_w) * sizeof(uint32_t);
  auto* dst_bytes = reinterpret_cast<uint8_t*>(dst);
  for (int row = 0; row < copy_h; ++row) {
    const uint64_t src_row = src_pixels_guest_addr + static_cast<uint64_t>(row) * static_cast<uint64_t>(src_pitch);
    if (!FEXWasmReadThunkArguments(dst_bytes + static_cast<size_t>(row) * static_cast<size_t>(dst_pitch),
                                   src_row, row_bytes)) {
      return -1;
    }
  }
  return 0;
}

static SDL_GLContext fexfn_impl_libSDL2_SDL_GL_CreateContext(SDL_Window* window) {
  return ::SDL_GL_CreateContext(window);
}

static void fexfn_impl_libSDL2_SDL_GL_DeleteContext(SDL_GLContext context) {
  ::SDL_GL_DeleteContext(context);
}

static int fexfn_impl_libSDL2_SDL_GL_MakeCurrent(SDL_Window* window, SDL_GLContext context) {
  return ::SDL_GL_MakeCurrent(window, context);
}

static void fexfn_impl_libSDL2_SDL_GL_SwapWindow(SDL_Window* window) {
  ::SDL_GL_SwapWindow(window);
}

static int fexfn_impl_libSDL2_SDL_GL_SetAttribute(int attr, int value) {
  return ::SDL_GL_SetAttribute(attr, value);
}

static int fexfn_impl_libSDL2_SDL_GL_SetSwapInterval(int interval) {
  return ::SDL_GL_SetSwapInterval(interval);
}

static void fexfn_impl_libSDL2_SDL_GetWindowSize(SDL_Window* window, int* w, int* h) {
  int lw = 0;
  int lh = 0;
  ::SDL_GetWindowSize(window, &lw, &lh);
  if (w) {
    (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(w), &lw, sizeof(lw));
  }
  if (h) {
    (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(h), &lh, sizeof(lh));
  }
}

static void fexfn_impl_libSDL2_SDL_SetWindowTitle(SDL_Window* window, const char* title) {
  char title_buf[512] = {};
  const char* host_title = nullptr;
  if (title) {
    size_t len = 0;
    const auto res =
        FEXWasmReadThunkString(title_buf, reinterpret_cast<uint64_t>(title), sizeof(title_buf), &len);
    if (res == FEXWasmThunkStringReadResult::GuestFault) {
      return;
    }
    host_title = (res == FEXWasmThunkStringReadResult::Success) ? title_buf : "";
  }
  ::SDL_SetWindowTitle(window, host_title);
}

static int fexfn_impl_libSDL2_SDL_SetRenderDrawBlendMode(SDL_Renderer* renderer,
                                                         SDL_BlendMode blendMode) {
  return ::SDL_SetRenderDrawBlendMode(renderer, blendMode);
}

static int fexfn_impl_libSDL2_SDL_RenderCopyEx(SDL_Renderer* renderer, SDL_Texture* texture,
                                               const SDL_Rect* srcrect, const SDL_Rect* dstrect,
                                               double angle, const SDL_Point* center,
                                               SDL_RendererFlip flip) {
  SDL_Rect local_src{};
  SDL_Rect local_dst{};
  SDL_Point local_center{};
  const SDL_Rect* host_src = nullptr;
  const SDL_Rect* host_dst = nullptr;
  const SDL_Point* host_center = nullptr;
  if (srcrect) {
    if (!FEXWasmReadThunkArguments(&local_src, reinterpret_cast<uint64_t>(srcrect),
                                   sizeof(local_src))) {
      return -1;
    }
    host_src = &local_src;
  }
  if (dstrect) {
    if (!FEXWasmReadThunkArguments(&local_dst, reinterpret_cast<uint64_t>(dstrect),
                                   sizeof(local_dst))) {
      return -1;
    }
    host_dst = &local_dst;
  }
  if (center) {
    if (!FEXWasmReadThunkArguments(&local_center, reinterpret_cast<uint64_t>(center),
                                   sizeof(local_center))) {
      return -1;
    }
    host_center = &local_center;
  }
  return ::SDL_RenderCopyEx(renderer, texture, host_src, host_dst, angle, host_center, flip);
}

static const uint8_t* fexfn_impl_libSDL2_SDL_GetKeyboardState(int* numkeys) {
  (void)numkeys;
  return nullptr;
}

static int fexfn_impl_libSDL2_SDL_Vulkan_LoadLibrary(const char* path) {
  char path_buf[512] = {};
  const char* host_path = nullptr;
  if (path) {
    size_t len = 0;
    const auto res =
        FEXWasmReadThunkString(path_buf, reinterpret_cast<uint64_t>(path), sizeof(path_buf), &len);
    if (res == FEXWasmThunkStringReadResult::GuestFault) {
      return -1;
    }
    host_path = (res == FEXWasmThunkStringReadResult::Success) ? path_buf : "";
  }
  return ::SDL_Vulkan_LoadLibrary(host_path);
}

static int fexfn_impl_libSDL2_SDL_Vulkan_GetInstanceExtensions(SDL_Window* window,
                                                               unsigned int* pCount,
                                                               const char** pNames) {
  (void)window;
  (void)pCount;
  (void)pNames;
  return 1;
}

static int fexfn_impl_libSDL2_SDL_Vulkan_CreateSurface(SDL_Window* window, void* instance,
                                                       uint64_t* surface) {
  uint64_t local_surface = 0;
  const int rc = ::SDL_Vulkan_CreateSurface(window, instance, &local_surface);
  if (rc && surface &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(surface), &local_surface,
                               sizeof(local_surface))) {
    return 0;
  }
  return rc;
}

static void fexfn_impl_libSDL2_SDL_Vulkan_GetDrawableSize(SDL_Window* window, int* w, int* h) {
  fexfn_impl_libSDL2_SDL_GetWindowSize(window, w, h);
}

static int fexfn_impl_libSDL2_FEXWasmSDL2GetKeyboardState(uint64_t dst_guest_addr,
                                                          uint32_t capacity,
                                                          uint64_t out_numkeys_guest_addr) {
  uint8_t local_state[512] = {};
  int numkeys = static_cast<int>(sizeof(local_state));
  if (!fex::sdl2::CopyKeyboardState(local_state, sizeof(local_state), &numkeys)) {
    return -1;
  }
  if (out_numkeys_guest_addr &&
      !FEXWasmWriteThunkResult(out_numkeys_guest_addr, &numkeys, sizeof(numkeys))) {
    return -1;
  }
  if (dst_guest_addr && capacity > 0) {
    const size_t n = std::min<size_t>(capacity, sizeof(local_state));
    if (!FEXWasmWriteThunkResult(dst_guest_addr, local_state, n)) {
      return -1;
    }
  }
  return 0;
}

extern "C" __attribute__((visibility("default"))) ExportEntry* fexthunks_exports_libSDL2() {
  return exports;
}
