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
#include <limits>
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

bool WriteGuestCString(uint64_t dst_guest_addr, uint32_t capacity, const char* str) {
  if (!dst_guest_addr || capacity == 0) {
    return false;
  }
  const size_t len = str ? std::strlen(str) : 0;
  const size_t copy_len = std::min<size_t>(len, static_cast<size_t>(capacity) - 1);
  char stack_buf[512];
  HostBuf<char> heap_buf;
  char* ptr = stack_buf;
  if (copy_len + 1 > sizeof(stack_buf)) {
    heap_buf = AllocHostBuf<char>(copy_len + 1);
    if (!heap_buf) {
      return false;
    }
    ptr = heap_buf.get();
  }
  if (copy_len > 0) {
    std::memcpy(ptr, str, copy_len);
  }
  ptr[copy_len] = '\0';
  return FEXWasmWriteThunkResult(dst_guest_addr, ptr, copy_len + 1);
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
  SDL_Rect stack_rects[16];
  HostBuf<SDL_Rect> heap_rects;
  SDL_Rect* ptr = stack_rects;
  if (numrects > 16) {
    heap_rects = AllocHostBuf<SDL_Rect>(static_cast<size_t>(numrects));
    if (!heap_rects) {
      return -1;
    }
    ptr = heap_rects.get();
  }
  if (!FEXWasmReadThunkArguments(ptr, reinterpret_cast<uint64_t>(rects),
                                 static_cast<size_t>(numrects) * sizeof(SDL_Rect))) {
    return -1;
  }
  return ::SDL_UpdateWindowSurfaceRects(window, ptr, numrects);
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
  if (static_cast<size_t>(rows) > std::numeric_limits<size_t>::max() / static_cast<size_t>(pitch)) {
    return -1;
  }
  const size_t total_bytes = static_cast<size_t>(rows) * static_cast<size_t>(pitch);
  uint8_t stack_pixels[4096];
  HostBuf<uint8_t> heap_pixels;
  uint8_t* ptr = stack_pixels;
  if (total_bytes > sizeof(stack_pixels)) {
    heap_pixels = AllocHostBuf<uint8_t>(total_bytes);
    if (!heap_pixels) {
      return -1;
    }
    ptr = heap_pixels.get();
  }
  if (!FEXWasmReadThunkArguments(ptr, reinterpret_cast<uint64_t>(pixels), total_bytes)) {
    return -1;
  }
  return ::SDL_UpdateTexture(texture, host_rect, ptr, pitch);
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
  return WriteGuestCString(dst_guest_addr, capacity, ::SDL_GetError()) ? 0 : -1;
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
  if (copy_w <= 0 || copy_h <= 0 || dst_pitch <= 0) {
    return -1;
  }
  const size_t row_bytes = static_cast<size_t>(copy_w) * sizeof(uint32_t);
  if (static_cast<size_t>(src_pitch) < row_bytes || static_cast<size_t>(dst_pitch) < row_bytes) {
    return -1;
  }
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

static void fexfn_impl_libSDL2_SDL_ClearError(void) {
  ::SDL_ClearError();
}

static int fexfn_impl_libSDL2_SDL_SetHint(const char* name, const char* value) {
  char name_buf[256] = {};
  char val_buf[512] = {};
  if (!name || !value) {
    return 0;
  }
  size_t len = 0;
  if (FEXWasmReadThunkString(name_buf, reinterpret_cast<uint64_t>(name), sizeof(name_buf), &len) !=
          FEXWasmThunkStringReadResult::Success ||
      FEXWasmReadThunkString(val_buf, reinterpret_cast<uint64_t>(value), sizeof(val_buf), &len) !=
          FEXWasmThunkStringReadResult::Success) {
    return 0;
  }
  return ::SDL_SetHint(name_buf, val_buf);
}

static int fexfn_impl_libSDL2_FEXWasmSDL2CopyHint(const char* name, uint64_t dst_guest_addr,
                                                  uint32_t capacity) {
  if (!name || !dst_guest_addr || capacity == 0) {
    return -1;
  }
  char name_buf[256] = {};
  size_t len = 0;
  if (FEXWasmReadThunkString(name_buf, reinterpret_cast<uint64_t>(name), sizeof(name_buf), &len) !=
      FEXWasmThunkStringReadResult::Success) {
    return -1;
  }
  const char* val = ::SDL_GetHint(name_buf);
  if (!val) {
    return -1;
  }
  return WriteGuestCString(dst_guest_addr, capacity, val) ? 0 : -1;
}

static void fexfn_impl_libSDL2_SDL_SetWindowSize(SDL_Window* window, int w, int h) {
  ::SDL_SetWindowSize(window, w, h);
}

static int fexfn_impl_libSDL2_SDL_RenderSetLogicalSize(SDL_Renderer* renderer, int w, int h) {
  return ::SDL_RenderSetLogicalSize(renderer, w, h);
}

static int fexfn_impl_libSDL2_SDL_RenderDrawPoint(SDL_Renderer* renderer, int x, int y) {
  return ::SDL_RenderDrawPoint(renderer, x, y);
}

static int fexfn_impl_libSDL2_SDL_RenderDrawLine(SDL_Renderer* renderer, int x1, int y1,
                                                 int x2, int y2) {
  return ::SDL_RenderDrawLine(renderer, x1, y1, x2, y2);
}

static int fexfn_impl_libSDL2_SDL_RenderDrawRect(SDL_Renderer* renderer, const SDL_Rect* rect) {
  SDL_Rect local_rect{};
  const SDL_Rect* host_rect = nullptr;
  if (rect) {
    if (!FEXWasmReadThunkArguments(&local_rect, reinterpret_cast<uint64_t>(rect),
                                   sizeof(local_rect))) {
      return -1;
    }
    host_rect = &local_rect;
  }
  return ::SDL_RenderDrawRect(renderer, host_rect);
}

static int fexfn_impl_libSDL2_SDL_SetTextureBlendMode(SDL_Texture* texture,
                                                      SDL_BlendMode blendMode) {
  return ::SDL_SetTextureBlendMode(texture, blendMode);
}

static int fexfn_impl_libSDL2_SDL_SetTextureAlphaMod(SDL_Texture* texture, uint8_t alpha) {
  return ::SDL_SetTextureAlphaMod(texture, alpha);
}

static int fexfn_impl_libSDL2_SDL_SetTextureColorMod(SDL_Texture* texture,
                                                     uint8_t r, uint8_t g, uint8_t b) {
  return ::SDL_SetTextureColorMod(texture, r, g, b);
}

static int fexfn_impl_libSDL2_SDL_QueryTexture(SDL_Texture* texture, uint32_t* format,
                                               int* access, int* w, int* h) {
  uint32_t lf = 0;
  int la = 0;
  int lw = 0;
  int lh = 0;
  const int rc = ::SDL_QueryTexture(texture, &lf, &la, &lw, &lh);
  if (rc != 0) {
    return rc;
  }
  if (format && !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(format), &lf, sizeof(lf))) {
    return -1;
  }
  if (access && !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(access), &la, sizeof(la))) {
    return -1;
  }
  if (w && !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(w), &lw, sizeof(lw))) {
    return -1;
  }
  if (h && !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(h), &lh, sizeof(lh))) {
    return -1;
  }
  return 0;
}

static uint32_t fexfn_impl_libSDL2_SDL_GetMouseState(int* x, int* y) {
  int lx = 0;
  int ly = 0;
  const uint32_t buttons = ::SDL_GetMouseState(&lx, &ly);
  if (x) {
    (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(x), &lx, sizeof(lx));
  }
  if (y) {
    (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(y), &ly, sizeof(ly));
  }
  return buttons;
}

static int fexfn_impl_libSDL2_SDL_ShowCursor(int toggle) {
  return ::SDL_ShowCursor(toggle);
}

static int fexfn_impl_libSDL2_SDL_SetRelativeMouseMode(int enabled) {
  return ::SDL_SetRelativeMouseMode(enabled);
}

static void fexfn_impl_libSDL2_SDL_StartTextInput(void) {
  ::SDL_StartTextInput();
}

static void fexfn_impl_libSDL2_SDL_StopTextInput(void) {
  ::SDL_StopTextInput();
}

static uint64_t fexfn_impl_libSDL2_SDL_GetPerformanceCounter(void) {
  return ::SDL_GetPerformanceCounter();
}

static uint64_t fexfn_impl_libSDL2_SDL_GetPerformanceFrequency(void) {
  return ::SDL_GetPerformanceFrequency();
}

static SDL_AudioDeviceID fexfn_impl_libSDL2_SDL_OpenAudioDevice(const char* device, int iscapture,
                                                                const SDL_AudioSpec* desired,
                                                                SDL_AudioSpec* obtained,
                                                                int allowed_changes) {
  char dev_buf[256] = {};
  const char* host_dev = nullptr;
  if (device) {
    size_t len = 0;
    if (FEXWasmReadThunkString(dev_buf, reinterpret_cast<uint64_t>(device), sizeof(dev_buf), &len) ==
        FEXWasmThunkStringReadResult::Success) {
      host_dev = dev_buf;
    }
  }
  SDL_AudioSpec local_desired{};
  SDL_AudioSpec local_obtained{};
  const SDL_AudioSpec* host_desired = nullptr;
  if (desired) {
    if (!FEXWasmReadThunkArguments(&local_desired, reinterpret_cast<uint64_t>(desired),
                                   sizeof(local_desired))) {
      return 0;
    }
    host_desired = &local_desired;
  }
  const SDL_AudioDeviceID id = ::SDL_OpenAudioDevice(
      host_dev, iscapture, host_desired, obtained ? &local_obtained : nullptr, allowed_changes);
  if (id != 0 && obtained) {
    (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(obtained), &local_obtained,
                                  sizeof(local_obtained));
  }
  return id;
}

static void fexfn_impl_libSDL2_SDL_PauseAudioDevice(SDL_AudioDeviceID dev, int pause_on) {
  ::SDL_PauseAudioDevice(dev, pause_on);
}

static int fexfn_impl_libSDL2_SDL_QueueAudio(SDL_AudioDeviceID dev, const void* data,
                                             uint32_t len) {
  if (!data || len == 0) {
    return 0;
  }
  uint8_t stack_buf[4096];
  HostBuf<uint8_t> heap_buf;
  uint8_t* ptr = stack_buf;
  if (len > sizeof(stack_buf)) {
    heap_buf = AllocHostBuf<uint8_t>(len);
    if (!heap_buf) {
      return -1;
    }
    ptr = heap_buf.get();
  }
  if (!FEXWasmReadThunkArguments(ptr, reinterpret_cast<uint64_t>(data), len)) {
    return -1;
  }
  return ::SDL_QueueAudio(dev, ptr, len);
}

static uint32_t fexfn_impl_libSDL2_SDL_GetQueuedAudioSize(SDL_AudioDeviceID dev) {
  return ::SDL_GetQueuedAudioSize(dev);
}

static void fexfn_impl_libSDL2_SDL_ClearQueuedAudio(SDL_AudioDeviceID dev) {
  ::SDL_ClearQueuedAudio(dev);
}

static void fexfn_impl_libSDL2_SDL_CloseAudioDevice(SDL_AudioDeviceID dev) {
  ::SDL_CloseAudioDevice(dev);
}

static int fexfn_impl_libSDL2_SDL_RenderFillRect(SDL_Renderer* renderer, const SDL_Rect* rect) {
  SDL_Rect local_rect{};
  const SDL_Rect* host_rect = nullptr;
  if (rect) {
    if (!FEXWasmReadThunkArguments(&local_rect, reinterpret_cast<uint64_t>(rect),
                                   sizeof(local_rect))) {
      return -1;
    }
    host_rect = &local_rect;
  }
  return ::SDL_RenderFillRect(renderer, host_rect);
}

static int fexfn_impl_libSDL2_SDL_RenderFillRects(SDL_Renderer* renderer, const SDL_Rect* rects,
                                                  int count) {
  if (!rects || count <= 0) {
    return ::SDL_RenderFillRects(renderer, nullptr, count);
  }
  SDL_Rect stack_rects[16];
  HostBuf<SDL_Rect> heap_rects;
  SDL_Rect* ptr = stack_rects;
  if (count > 16) {
    heap_rects = AllocHostBuf<SDL_Rect>(static_cast<size_t>(count));
    if (!heap_rects) {
      return -1;
    }
    ptr = heap_rects.get();
  }
  if (!FEXWasmReadThunkArguments(ptr, reinterpret_cast<uint64_t>(rects),
                                 static_cast<size_t>(count) * sizeof(SDL_Rect))) {
    return -1;
  }
  return ::SDL_RenderFillRects(renderer, ptr, count);
}

static int fexfn_impl_libSDL2_SDL_UpdateYUVTexture(SDL_Texture* texture, const SDL_Rect* rect,
                                                   const uint8_t* Yplane, int Ypitch,
                                                   const uint8_t* Uplane, int Upitch,
                                                   const uint8_t* Vplane, int Vpitch) {
  if (!texture || !Yplane || !Uplane || !Vplane || Ypitch <= 0 || Upitch <= 0 || Vpitch <= 0) {
    return -1;
  }
  SDL_Rect local_rect{};
  const SDL_Rect* host_rect = nullptr;
  int h = fex::sdl2::GetTextureHeight(texture);
  if (rect) {
    if (!FEXWasmReadThunkArguments(&local_rect, reinterpret_cast<uint64_t>(rect),
                                   sizeof(local_rect))) {
      return -1;
    }
    host_rect = &local_rect;
    h = local_rect.h;
  }
  if (h <= 0) {
    return -1;
  }
  const size_t uv_h = static_cast<size_t>(h) / 2u + static_cast<size_t>(h & 1);
  if (static_cast<size_t>(h) > std::numeric_limits<size_t>::max() / static_cast<size_t>(Ypitch) ||
      uv_h > std::numeric_limits<size_t>::max() / static_cast<size_t>(Upitch) ||
      uv_h > std::numeric_limits<size_t>::max() / static_cast<size_t>(Vpitch)) {
    return -1;
  }
  const size_t y_bytes = static_cast<size_t>(h) * static_cast<size_t>(Ypitch);
  const size_t u_bytes = uv_h * static_cast<size_t>(Upitch);
  const size_t v_bytes = uv_h * static_cast<size_t>(Vpitch);
  auto y_buf = AllocHostBuf<uint8_t>(y_bytes);
  auto u_buf = AllocHostBuf<uint8_t>(u_bytes);
  auto v_buf = AllocHostBuf<uint8_t>(v_bytes);
  if (!y_buf || !u_buf || !v_buf ||
      !FEXWasmReadThunkArguments(y_buf.get(), reinterpret_cast<uint64_t>(Yplane), y_bytes) ||
      !FEXWasmReadThunkArguments(u_buf.get(), reinterpret_cast<uint64_t>(Uplane), u_bytes) ||
      !FEXWasmReadThunkArguments(v_buf.get(), reinterpret_cast<uint64_t>(Vplane), v_bytes)) {
    return -1;
  }
  return ::SDL_UpdateYUVTexture(texture, host_rect, y_buf.get(), Ypitch, u_buf.get(), Upitch,
                                v_buf.get(), Vpitch);
}

extern "C" __attribute__((visibility("default"))) ExportEntry* fexthunks_exports_libSDL2() {
  return exports;
}
