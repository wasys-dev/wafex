// SPDX-License-Identifier: MIT
#include "SDL2BridgeRuntime.h"
#include "../../include/FEXWasm/AudioBridgeABI.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#if defined(__wasm__)
#include <dlfcn.h>
#endif

namespace {

std::mutex g_sdl2_mutex;
std::string g_last_error;
bool g_initialized = false;
uint32_t g_init_flags = 0;
uint32_t g_next_window_id = 1;
int32_t g_active_surface_handle = 0;
std::chrono::steady_clock::time_point g_start_time = std::chrono::steady_clock::now();
std::deque<SDL_Event> g_event_queue;
uint8_t g_keyboard_state[512] = {};
int g_mouse_x = 0;
int g_mouse_y = 0;
uint32_t g_mouse_buttons = 0;
int g_cursor_visible = 1;
int g_relative_mouse_mode = 0;
bool g_text_input_active = false;
std::unordered_map<std::string, std::string> g_hints;

struct AudioDeviceState {
  int32_t stream_handle = 0;
  int freq = 44100;
  uint16_t format = 0x8010;
  uint8_t channels = 2;
  uint16_t samples = 1024;
  int paused = 1;
  uint32_t queued_bytes = 0;
  std::unique_ptr<uint8_t[]> ring_storage;
  uint32_t ring_capacity = 65536u;
};
std::unordered_map<SDL_AudioDeviceID, AudioDeviceState> g_audio_devices;
SDL_AudioDeviceID g_next_audio_id = 2;

void SetErrorMessage(const char* msg) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  g_last_error = msg ? msg : "";
}

uint32_t PackARGB8888(uint8_t r, uint8_t g, uint8_t b, uint8_t a) noexcept {
  return (static_cast<uint32_t>(a) << 24) |
         (static_cast<uint32_t>(r) << 16) |
         (static_cast<uint32_t>(g) << 8) |
         static_cast<uint32_t>(b);
}

uint32_t ConvertPixelToARGB8888(uint32_t src_format, const uint8_t* p) noexcept {
  switch (src_format) {
    case SDL_PIXELFORMAT_ARGB8888: {
      uint32_t v = 0;
      std::memcpy(&v, p, sizeof(v));
      return v;
    }
    case SDL_PIXELFORMAT_RGBA8888: {
      // In-memory bytes for RGBA8888 on little-endian: A, B, G, R or packed R<<24|G<<16|B<<8|A.
      uint32_t v = 0;
      std::memcpy(&v, p, sizeof(v));
      const uint8_t r = static_cast<uint8_t>((v >> 24) & 0xFFu);
      const uint8_t g = static_cast<uint8_t>((v >> 16) & 0xFFu);
      const uint8_t b = static_cast<uint8_t>((v >> 8) & 0xFFu);
      const uint8_t a = static_cast<uint8_t>(v & 0xFFu);
      return PackARGB8888(r, g, b, a);
    }
    case SDL_PIXELFORMAT_ABGR8888: {
      uint32_t v = 0;
      std::memcpy(&v, p, sizeof(v));
      const uint8_t a = static_cast<uint8_t>((v >> 24) & 0xFFu);
      const uint8_t b = static_cast<uint8_t>((v >> 16) & 0xFFu);
      const uint8_t g = static_cast<uint8_t>((v >> 8) & 0xFFu);
      const uint8_t r = static_cast<uint8_t>(v & 0xFFu);
      return PackARGB8888(r, g, b, a);
    }
    case SDL_PIXELFORMAT_BGRA8888: {
      uint32_t v = 0;
      std::memcpy(&v, p, sizeof(v));
      const uint8_t b = static_cast<uint8_t>((v >> 24) & 0xFFu);
      const uint8_t g = static_cast<uint8_t>((v >> 16) & 0xFFu);
      const uint8_t r = static_cast<uint8_t>((v >> 8) & 0xFFu);
      const uint8_t a = static_cast<uint8_t>(v & 0xFFu);
      return PackARGB8888(r, g, b, a);
    }
    case SDL_PIXELFORMAT_RGB888: {
      uint32_t v = 0;
      std::memcpy(&v, p, sizeof(v));
      return 0xFF000000u | (v & 0x00FFFFFFu);
    }
    default: {
      uint32_t v = 0;
      std::memcpy(&v, p, sizeof(v));
      return v;
    }
  }
}

SDL_Event TranslateDispEvent(const FexDispEvent& ev, uint32_t window_id) noexcept {
  SDL_Event out{};
  switch (ev.type) {
    case FEX_DISP_EVENT_QUIT:
      out.type = SDL_QUIT;
      out.quit.type = SDL_QUIT;
      out.quit.timestamp = ev.timestamp_ms;
      break;
    case FEX_DISP_EVENT_KEY_DOWN:
    case FEX_DISP_EVENT_KEY_UP:
      out.type = (ev.type == FEX_DISP_EVENT_KEY_DOWN) ? SDL_KEYDOWN : SDL_KEYUP;
      out.key.type = out.type;
      out.key.timestamp = ev.timestamp_ms;
      out.key.windowID = window_id;
      out.key.state = (ev.type == FEX_DISP_EVENT_KEY_DOWN) ? SDL_PRESSED : SDL_RELEASED;
      out.key.repeat = 0;
      out.key.keysym.scancode = ev.key_or_button;
      out.key.keysym.sym = ev.key_or_button;
      out.key.keysym.mod = static_cast<uint16_t>(ev.modifiers & 0xFFFFu);
      break;
    case FEX_DISP_EVENT_MOUSE_MOTION:
      out.type = SDL_MOUSEMOTION;
      out.motion.type = SDL_MOUSEMOTION;
      out.motion.timestamp = ev.timestamp_ms;
      out.motion.windowID = window_id;
      out.motion.state = ev.modifiers;
      out.motion.x = ev.x;
      out.motion.y = ev.y;
      out.motion.xrel = ev.dx;
      out.motion.yrel = ev.dy;
      break;
    case FEX_DISP_EVENT_MOUSE_BUTTON_DOWN:
    case FEX_DISP_EVENT_MOUSE_BUTTON_UP:
      out.type = (ev.type == FEX_DISP_EVENT_MOUSE_BUTTON_DOWN)
                     ? SDL_MOUSEBUTTONDOWN
                     : SDL_MOUSEBUTTONUP;
      out.button.type = out.type;
      out.button.timestamp = ev.timestamp_ms;
      out.button.windowID = window_id;
      out.button.button = static_cast<uint8_t>(ev.key_or_button & 0xFF);
      out.button.state = (ev.type == FEX_DISP_EVENT_MOUSE_BUTTON_DOWN)
                             ? SDL_PRESSED
                             : SDL_RELEASED;
      out.button.clicks = 1;
      out.button.x = ev.x;
      out.button.y = ev.y;
      break;
    case FEX_DISP_EVENT_MOUSE_WHEEL:
      out.type = SDL_MOUSEWHEEL;
      out.wheel.type = SDL_MOUSEWHEEL;
      out.wheel.timestamp = ev.timestamp_ms;
      out.wheel.windowID = window_id;
      out.wheel.x = ev.dx;
      out.wheel.y = ev.dy;
      out.wheel.preciseX = static_cast<float>(ev.dx);
      out.wheel.preciseY = static_cast<float>(ev.dy);
      out.wheel.mouseX = ev.x;
      out.wheel.mouseY = ev.y;
      break;
    case FEX_DISP_EVENT_WINDOW_RESIZE:
      out.type = SDL_WINDOWEVENT;
      out.window.type = SDL_WINDOWEVENT;
      out.window.timestamp = ev.timestamp_ms;
      out.window.windowID = window_id;
      out.window.event = 5; // SDL_WINDOWEVENT_RESIZED
      out.window.data1 = ev.x;
      out.window.data2 = ev.y;
      break;
    default:
      out.type = SDL_FIRSTEVENT;
      break;
  }
  return out;
}

#if !defined(__wasm__)
FexDispHostDispatch g_host_dispatch{};
FexAudioHostDispatch g_audio_host_dispatch{};
#endif

} // namespace

#if !defined(__wasm__)
extern "C" {

void fex_disp_set_host_dispatch(const FexDispHostDispatch* dispatch) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  if (dispatch) {
    g_host_dispatch = *dispatch;
  } else {
    g_host_dispatch = FexDispHostDispatch{};
  }
}

__attribute__((weak))
int32_t fex_disp_surface_create(uint32_t width, uint32_t height, uint32_t format,
                                uint64_t shm_guest_ptr, uint32_t stride_bytes) {
  FexDispHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    dispatch = g_host_dispatch;
  }
  if (dispatch.surface_create) {
    return dispatch.surface_create(width, height, format, shm_guest_ptr, stride_bytes,
                                   dispatch.userdata);
  }
  static std::atomic<int32_t> next_fallback_handle{1};
  return next_fallback_handle.fetch_add(1, std::memory_order_relaxed);
}

__attribute__((weak))
int32_t fex_disp_surface_destroy(int32_t handle) {
  FexDispHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    dispatch = g_host_dispatch;
  }
  if (dispatch.surface_destroy) {
    return dispatch.surface_destroy(handle, dispatch.userdata);
  }
  return 0;
}

__attribute__((weak))
int32_t fex_disp_surface_present(int32_t handle, uint32_t x, uint32_t y,
                                 uint32_t w, uint32_t h, uint32_t flags) {
  FexDispHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    dispatch = g_host_dispatch;
  }
  if (dispatch.surface_present) {
    return dispatch.surface_present(handle, x, y, w, h, flags, dispatch.userdata);
  }
  return 0;
}

__attribute__((weak))
int32_t fex_disp_poll_events(int32_t handle, uint64_t ring_ptr, uint32_t max_events) {
  FexDispHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    dispatch = g_host_dispatch;
  }
  if (dispatch.poll_events) {
    return dispatch.poll_events(handle, ring_ptr, max_events, dispatch.userdata);
  }
  return 0;
}

__attribute__((weak))
int32_t fex_disp_clipboard_set(uint64_t utf8_ptr, uint32_t utf8_len) {
  FexDispHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    dispatch = g_host_dispatch;
  }
  if (dispatch.clipboard_set) {
    return dispatch.clipboard_set(utf8_ptr, utf8_len, dispatch.userdata);
  }
  return 0;
}

__attribute__((weak))
int32_t fex_disp_clipboard_get(uint64_t out_ptr, uint32_t out_cap) {
  FexDispHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    dispatch = g_host_dispatch;
  }
  if (dispatch.clipboard_get) {
    return dispatch.clipboard_get(out_ptr, out_cap, dispatch.userdata);
  }
  return 0;
}

void fex_audio_set_host_dispatch(const FexAudioHostDispatch* dispatch) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  if (dispatch) {
    g_audio_host_dispatch = *dispatch;
  } else {
    g_audio_host_dispatch = FexAudioHostDispatch{};
  }
}

__attribute__((weak))
int32_t fex_audio_stream_open(uint32_t sample_rate, uint32_t channels, uint32_t format,
                              uint64_t ring_guest_ptr, uint32_t capacity_bytes) {
  FexAudioHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    dispatch = g_audio_host_dispatch;
  }
  if (dispatch.stream_open) {
    return dispatch.stream_open(sample_rate, channels, format, ring_guest_ptr, capacity_bytes,
                                dispatch.userdata);
  }
  static std::atomic<int32_t> next_audio_handle{1};
  return next_audio_handle.fetch_add(1, std::memory_order_relaxed);
}

__attribute__((weak))
int32_t fex_audio_stream_write_notify(int32_t handle, uint32_t bytes_written) {
  FexAudioHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    dispatch = g_audio_host_dispatch;
  }
  if (dispatch.stream_write_notify) {
    return dispatch.stream_write_notify(handle, bytes_written, dispatch.userdata);
  }
  return 0;
}

__attribute__((weak))
int32_t fex_audio_stream_pause(int32_t handle, uint32_t paused) {
  FexAudioHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    dispatch = g_audio_host_dispatch;
  }
  if (dispatch.stream_pause) {
    return dispatch.stream_pause(handle, paused, dispatch.userdata);
  }
  return 0;
}

__attribute__((weak))
int32_t fex_audio_stream_close(int32_t handle) {
  FexAudioHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    dispatch = g_audio_host_dispatch;
  }
  if (dispatch.stream_close) {
    return dispatch.stream_close(handle, dispatch.userdata);
  }
  return 0;
}

} // extern "C"
#endif

struct SDL_Window {
  uint32_t id = 0;
  std::string title;
  int w = 0;
  int h = 0;
  uint32_t flags = 0;
  int32_t disp_handle = 0;
  SDL_PixelFormat pixel_format{};
  SDL_Surface surface{};
  std::vector<uint32_t> pixels;
};

struct SDL_Renderer {
  SDL_Window* window = nullptr;
  uint32_t flags = 0;
  int blend_mode = SDL_BLENDMODE_NONE;
  int logical_w = 0;
  int logical_h = 0;
  uint8_t draw_r = 0;
  uint8_t draw_g = 0;
  uint8_t draw_b = 0;
  uint8_t draw_a = 255;
  bool has_dirty = false;
  SDL_Rect dirty_rect{};
};

struct SDL_Texture {
  SDL_Renderer* renderer = nullptr;
  uint32_t format = SDL_PIXELFORMAT_ARGB8888;
  int access = SDL_TEXTUREACCESS_STREAMING;
  int w = 0;
  int h = 0;
  int pitch = 0;
  int blend_mode = SDL_BLENDMODE_NONE;
  uint8_t alpha_mod = 255;
  uint8_t color_r = 255;
  uint8_t color_g = 255;
  uint8_t color_b = 255;
  std::vector<uint32_t> pixels;
};

namespace fex::sdl2 {

void ResetBridgeStateForTesting() noexcept {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  g_last_error.clear();
  g_initialized = false;
  g_init_flags = 0;
  g_next_window_id = 1;
  g_active_surface_handle = 0;
  g_start_time = std::chrono::steady_clock::now();
  g_event_queue.clear();
  std::memset(g_keyboard_state, 0, sizeof(g_keyboard_state));
  g_mouse_x = 0;
  g_mouse_y = 0;
  g_mouse_buttons = 0;
  g_cursor_visible = 1;
  g_relative_mouse_mode = 0;
  g_text_input_active = false;
  g_hints.clear();
  g_audio_devices.clear();
  g_next_audio_id = 2;
#if !defined(__wasm__)
  g_host_dispatch = FexDispHostDispatch{};
  g_audio_host_dispatch = FexAudioHostDispatch{};
#endif
}

int32_t GetWindowSurfaceHandle(const SDL_Window* window) noexcept {
  return window ? window->disp_handle : 0;
}

bool GetWindowDimensions(const SDL_Window* window, int* w, int* h) noexcept {
  if (!window) {
    return false;
  }
  if (w) {
    *w = window->w;
  }
  if (h) {
    *h = window->h;
  }
  return true;
}

uint32_t* GetWindowPixels(SDL_Window* window, int* w, int* h, int* pitch) noexcept {
  if (!window) {
    return nullptr;
  }
  if (w) {
    *w = window->w;
  }
  if (h) {
    *h = window->h;
  }
  if (pitch) {
    *pitch = window->surface.pitch;
  }
  return window->pixels.data();
}

int GetTextureHeight(const SDL_Texture* texture) noexcept {
  return texture ? texture->h : 0;
}

bool CopyKeyboardState(uint8_t* out_state, size_t capacity, int* out_numkeys) noexcept {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  if (out_numkeys) {
    *out_numkeys = static_cast<int>(sizeof(g_keyboard_state));
  }
  if (!out_state || capacity == 0) {
    return false;
  }
  const size_t n = std::min(capacity, sizeof(g_keyboard_state));
  std::memcpy(out_state, g_keyboard_state, n);
  return true;
}

} // namespace fex::sdl2

extern "C" {

int SDL_Init(uint32_t flags) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  if (!g_initialized) {
    g_start_time = std::chrono::steady_clock::now();
    g_initialized = true;
  }
  g_init_flags |= flags;
  g_last_error.clear();
  return 0;
}

void SDL_Quit(void) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  g_initialized = false;
  g_init_flags = 0;
  g_active_surface_handle = 0;
  g_event_queue.clear();
}

const char* SDL_GetError(void) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  return g_last_error.c_str();
}

SDL_Window* SDL_CreateWindow(const char* title, int x, int y, int w, int h, uint32_t flags) {
  (void)x;
  (void)y;
  if (w <= 0 || h <= 0) {
    SetErrorMessage("SDL_CreateWindow: invalid non-positive dimensions");
    return nullptr;
  }

  auto* win = new SDL_Window();
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    win->id = g_next_window_id++;
  }
  win->title = title ? title : "";
  win->w = w;
  win->h = h;
  win->flags = flags;
  win->pixels.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0xFF000000u);

  win->pixel_format.format = SDL_PIXELFORMAT_ARGB8888;
  win->pixel_format.BitsPerPixel = 32;
  win->pixel_format.BytesPerPixel = 4;
  win->pixel_format.Rmask = 0x00FF0000u;
  win->pixel_format.Gmask = 0x0000FF00u;
  win->pixel_format.Bmask = 0x000000FFu;
  win->pixel_format.Amask = 0xFF000000u;

  win->surface.flags = 0;
  win->surface.format = &win->pixel_format;
  win->surface.w = w;
  win->surface.h = h;
  win->surface.pitch = w * 4;
  win->surface.pixels = win->pixels.data();
  win->surface.clip_rect = SDL_Rect{0, 0, w, h};
  win->surface.refcount = 1;

  const int32_t handle = fex_disp_surface_create(
      static_cast<uint32_t>(w),
      static_cast<uint32_t>(h),
      FEX_DISP_FORMAT_ARGB8888,
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(win->pixels.data())),
      static_cast<uint32_t>(win->surface.pitch));
  if (handle <= 0) {
    SetErrorMessage("SDL_CreateWindow: fex_disp_surface_create failed");
    delete win;
    return nullptr;
  }

  win->disp_handle = handle;
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    g_active_surface_handle = handle;
  }
  return win;
}

void SDL_DestroyWindow(SDL_Window* window) {
  if (!window) {
    return;
  }
  if (window->disp_handle > 0) {
    fex_disp_surface_destroy(window->disp_handle);
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    if (g_active_surface_handle == window->disp_handle) {
      g_active_surface_handle = 0;
    }
  }
  delete window;
}

SDL_Surface* SDL_GetWindowSurface(SDL_Window* window) {
  if (!window) {
    SetErrorMessage("SDL_GetWindowSurface: null window");
    return nullptr;
  }
  return &window->surface;
}

int SDL_UpdateWindowSurface(SDL_Window* window) {
  if (!window || window->disp_handle <= 0) {
    SetErrorMessage("SDL_UpdateWindowSurface: invalid window");
    return -1;
  }
  return fex_disp_surface_present(window->disp_handle, 0, 0,
                                  static_cast<uint32_t>(window->w),
                                  static_cast<uint32_t>(window->h), 0) < 0
             ? -1
             : 0;
}

int SDL_UpdateWindowSurfaceRects(SDL_Window* window, const SDL_Rect* rects, int numrects) {
  if (!window || window->disp_handle <= 0) {
    SetErrorMessage("SDL_UpdateWindowSurfaceRects: invalid window");
    return -1;
  }
  if (!rects || numrects <= 0) {
    return 0;
  }
  for (int i = 0; i < numrects; ++i) {
    const int rx = std::max(0, rects[i].x);
    const int ry = std::max(0, rects[i].y);
    const int rw = std::min(window->w - rx, rects[i].w - (rx - rects[i].x));
    const int rh = std::min(window->h - ry, rects[i].h - (ry - rects[i].y));
    if (rw <= 0 || rh <= 0) {
      continue;
    }
    if (fex_disp_surface_present(window->disp_handle,
                                 static_cast<uint32_t>(rx),
                                 static_cast<uint32_t>(ry),
                                 static_cast<uint32_t>(rw),
                                 static_cast<uint32_t>(rh), 0) < 0) {
      SetErrorMessage("SDL_UpdateWindowSurfaceRects: fex_disp_surface_present failed");
      return -1;
    }
  }
  return 0;
}

SDL_Renderer* SDL_CreateRenderer(SDL_Window* window, int index, uint32_t flags) {
  (void)index;
  if (!window) {
    SetErrorMessage("SDL_CreateRenderer: null window");
    return nullptr;
  }
  auto* renderer = new SDL_Renderer();
  renderer->window = window;
  renderer->flags = flags;
  return renderer;
}

void SDL_DestroyRenderer(SDL_Renderer* renderer) {
  delete renderer;
}

int SDL_SetRenderDrawColor(SDL_Renderer* renderer, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  if (!renderer) {
    SetErrorMessage("SDL_SetRenderDrawColor: null renderer");
    return -1;
  }
  renderer->draw_r = r;
  renderer->draw_g = g;
  renderer->draw_b = b;
  renderer->draw_a = a;
  return 0;
}

SDL_Texture* SDL_CreateTexture(SDL_Renderer* renderer, uint32_t format, int access, int w, int h) {
  if (!renderer || w <= 0 || h <= 0 || w > std::numeric_limits<int>::max() / 4) {
    SetErrorMessage("SDL_CreateTexture: invalid renderer or dimensions");
    return nullptr;
  }
  auto* tex = new SDL_Texture();
  tex->renderer = renderer;
  tex->format = (format == SDL_PIXELFORMAT_UNKNOWN) ? SDL_PIXELFORMAT_ARGB8888 : format;
  tex->access = access;
  tex->w = w;
  tex->h = h;
  tex->pitch = w * 4;
  tex->pixels.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0u);
  return tex;
}

void SDL_DestroyTexture(SDL_Texture* texture) {
  delete texture;
}

int SDL_UpdateTexture(SDL_Texture* texture, const SDL_Rect* rect, const void* pixels, int pitch) {
  if (!texture || !pixels || pitch <= 0) {
    SetErrorMessage("SDL_UpdateTexture: invalid arguments");
    return -1;
  }
  SDL_Rect target{0, 0, texture->w, texture->h};
  if (rect) {
    if (rect->x < 0 || rect->y < 0 || rect->w <= 0 || rect->h <= 0 ||
        rect->x > texture->w || rect->y > texture->h ||
        rect->w > texture->w - rect->x || rect->h > texture->h - rect->y) {
      SetErrorMessage("SDL_UpdateTexture: rect out of bounds");
      return -1;
    }
    target = *rect;
  }

  const auto* src_bytes = static_cast<const uint8_t*>(pixels);
  const size_t row_bytes = static_cast<size_t>(target.w) * 4u;
  if (static_cast<size_t>(pitch) < row_bytes) {
    SetErrorMessage("SDL_UpdateTexture: pitch smaller than row bytes");
    return -1;
  }
  const int src_bpp = 4;
  if (texture->format == SDL_PIXELFORMAT_ARGB8888 && target.x == 0 && target.w == texture->w &&
      static_cast<size_t>(pitch) == row_bytes) {
    uint32_t* dst = texture->pixels.data() + static_cast<size_t>(target.y) * static_cast<size_t>(texture->w);
    std::memcpy(dst, src_bytes, static_cast<size_t>(target.h) * row_bytes);
    return 0;
  }
  for (int row = 0; row < target.h; ++row) {
    uint32_t* dst_row = texture->pixels.data() +
                        static_cast<size_t>(target.y + row) * static_cast<size_t>(texture->w) +
                        static_cast<size_t>(target.x);
    const uint8_t* src_row = src_bytes + static_cast<size_t>(row) * static_cast<size_t>(pitch);
    if (texture->format == SDL_PIXELFORMAT_ARGB8888) {
      std::memcpy(dst_row, src_row, row_bytes);
    } else {
      for (int col = 0; col < target.w; ++col) {
        dst_row[col] = ConvertPixelToARGB8888(texture->format, src_row + col * src_bpp);
      }
    }
  }
  return 0;
}

int SDL_RenderClear(SDL_Renderer* renderer) {
  if (!renderer || !renderer->window) {
    SetErrorMessage("SDL_RenderClear: invalid renderer");
    return -1;
  }
  const uint32_t clear_px = PackARGB8888(renderer->draw_r, renderer->draw_g,
                                         renderer->draw_b, renderer->draw_a);
  std::fill(renderer->window->pixels.begin(), renderer->window->pixels.end(), clear_px);
  renderer->has_dirty = true;
  renderer->dirty_rect = SDL_Rect{0, 0, renderer->window->w, renderer->window->h};
  return 0;
}

int SDL_RenderCopy(SDL_Renderer* renderer, SDL_Texture* texture,
                   const SDL_Rect* srcrect, const SDL_Rect* dstrect) {
  if (!renderer || !renderer->window || !texture) {
    SetErrorMessage("SDL_RenderCopy: invalid renderer or texture");
    return -1;
  }

  const SDL_Rect src = srcrect ? *srcrect : SDL_Rect{0, 0, texture->w, texture->h};
  const SDL_Rect dst = dstrect ? *dstrect
                               : SDL_Rect{0, 0, renderer->window->w, renderer->window->h};
  if (src.w <= 0 || src.h <= 0 || dst.w <= 0 || dst.h <= 0) {
    return 0;
  }
  if (src.x < 0 || src.y < 0 ||
      static_cast<int64_t>(src.x) + static_cast<int64_t>(src.w) > texture->w ||
      static_cast<int64_t>(src.y) + static_cast<int64_t>(src.h) > texture->h) {
    SetErrorMessage("SDL_RenderCopy: srcrect out of bounds");
    return -1;
  }

  const int clip_x0 = std::max(0, dst.x);
  const int clip_y0 = std::max(0, dst.y);
  const int clip_x1 = static_cast<int>(std::min<int64_t>(renderer->window->w, static_cast<int64_t>(dst.x) + static_cast<int64_t>(dst.w)));
  const int clip_y1 = static_cast<int>(std::min<int64_t>(renderer->window->h, static_cast<int64_t>(dst.y) + static_cast<int64_t>(dst.h)));
  if (clip_x0 >= clip_x1 || clip_y0 >= clip_y1) {
    return 0;
  }

  if (src.w == dst.w && src.h == dst.h) {
    const int copy_w = clip_x1 - clip_x0;
    const int src_x0 = src.x + (clip_x0 - dst.x);
    for (int dy = clip_y0; dy < clip_y1; ++dy) {
      const int sy = src.y + (dy - dst.y);
      const uint32_t* srow = texture->pixels.data() +
                             static_cast<size_t>(sy) * static_cast<size_t>(texture->w) +
                             static_cast<size_t>(src_x0);
      uint32_t* drow = renderer->window->pixels.data() +
                       static_cast<size_t>(dy) * static_cast<size_t>(renderer->window->w) +
                       static_cast<size_t>(clip_x0);
      std::memcpy(drow, srow, static_cast<size_t>(copy_w) * 4u);
    }
  } else {
    for (int dy = clip_y0; dy < clip_y1; ++dy) {
      const int sy = src.y + static_cast<int>((static_cast<int64_t>(dy - dst.y) * src.h) / dst.h);
      const uint32_t* srow = texture->pixels.data() +
                             static_cast<size_t>(sy) * static_cast<size_t>(texture->w);
      uint32_t* drow = renderer->window->pixels.data() +
                       static_cast<size_t>(dy) * static_cast<size_t>(renderer->window->w);
      for (int dx = clip_x0; dx < clip_x1; ++dx) {
        const int sx = src.x + static_cast<int>((static_cast<int64_t>(dx - dst.x) * src.w) / dst.w);
        drow[dx] = srow[sx];
      }
    }
  }

  const SDL_Rect this_dirty{clip_x0, clip_y0, clip_x1 - clip_x0, clip_y1 - clip_y0};
  if (!renderer->has_dirty) {
    renderer->has_dirty = true;
    renderer->dirty_rect = this_dirty;
  } else {
    const int ux0 = std::min(renderer->dirty_rect.x, this_dirty.x);
    const int uy0 = std::min(renderer->dirty_rect.y, this_dirty.y);
    const int ux1 = std::max(renderer->dirty_rect.x + renderer->dirty_rect.w,
                             this_dirty.x + this_dirty.w);
    const int uy1 = std::max(renderer->dirty_rect.y + renderer->dirty_rect.h,
                             this_dirty.y + this_dirty.h);
    renderer->dirty_rect = SDL_Rect{ux0, uy0, ux1 - ux0, uy1 - uy0};
  }
  return 0;
}

void SDL_RenderPresent(SDL_Renderer* renderer) {
  if (!renderer || !renderer->window || renderer->window->disp_handle <= 0) {
    return;
  }
  const SDL_Rect rect = renderer->has_dirty
                            ? renderer->dirty_rect
                            : SDL_Rect{0, 0, renderer->window->w, renderer->window->h};
  const uint32_t flags = (renderer->flags & SDL_RENDERER_PRESENTVSYNC) ? 1u : 0u;
  fex_disp_surface_present(renderer->window->disp_handle,
                           static_cast<uint32_t>(rect.x),
                           static_cast<uint32_t>(rect.y),
                           static_cast<uint32_t>(rect.w),
                           static_cast<uint32_t>(rect.h),
                           flags);
  renderer->has_dirty = false;
  renderer->dirty_rect = SDL_Rect{0, 0, 0, 0};
}

int SDL_PollEvent(SDL_Event* event) {
  int32_t handle = 0;
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    if (!g_event_queue.empty()) {
      if (event) {
        *event = g_event_queue.front();
      }
      g_event_queue.pop_front();
      return 1;
    }
    handle = g_active_surface_handle;
  }

  FexDispEventRing ring{};
  ring.capacity = FEX_DISP_EVENT_RING_CAPACITY;
  const int32_t count = fex_disp_poll_events(
      handle,
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&ring)),
      FEX_DISP_EVENT_RING_CAPACITY);
  if (count <= 0) {
    return 0;
  }

  const uint32_t clamped = std::min<uint32_t>(
      static_cast<uint32_t>(count),
      std::min<uint32_t>(ring.capacity, FEX_DISP_EVENT_RING_CAPACITY));

  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  for (uint32_t i = 0; i < clamped; ++i) {
    const uint32_t idx = (ring.head + i) % FEX_DISP_EVENT_RING_CAPACITY;
    const FexDispEvent& raw_ev = ring.events[idx];
    if (raw_ev.type == FEX_DISP_EVENT_KEY_DOWN || raw_ev.type == FEX_DISP_EVENT_KEY_UP) {
      const uint32_t sc = static_cast<uint32_t>(raw_ev.key_or_button) & 0x1FFu;
      g_keyboard_state[sc] = (raw_ev.type == FEX_DISP_EVENT_KEY_DOWN) ? 1u : 0u;
    } else if (raw_ev.type == FEX_DISP_EVENT_MOUSE_MOTION) {
      g_mouse_x = raw_ev.x;
      g_mouse_y = raw_ev.y;
    } else if (raw_ev.type == FEX_DISP_EVENT_MOUSE_BUTTON_DOWN) {
      g_mouse_x = raw_ev.x;
      g_mouse_y = raw_ev.y;
      if (raw_ev.key_or_button >= 1 && raw_ev.key_or_button <= 31) {
        g_mouse_buttons |= (1u << (raw_ev.key_or_button - 1));
      }
    } else if (raw_ev.type == FEX_DISP_EVENT_MOUSE_BUTTON_UP) {
      g_mouse_x = raw_ev.x;
      g_mouse_y = raw_ev.y;
      if (raw_ev.key_or_button >= 1 && raw_ev.key_or_button <= 31) {
        g_mouse_buttons &= ~(1u << (raw_ev.key_or_button - 1));
      }
    }
    const SDL_Event translated = TranslateDispEvent(raw_ev, 1);
    if (translated.type != SDL_FIRSTEVENT) {
      g_event_queue.push_back(translated);
    }
  }
  if (g_event_queue.empty()) {
    return 0;
  }
  if (event) {
    *event = g_event_queue.front();
  }
  g_event_queue.pop_front();
  return 1;
}

uint64_t SDL_GetTicks64(void) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  const auto elapsed = std::chrono::steady_clock::now() - g_start_time;
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
}

uint32_t SDL_GetTicks(void) {
  return static_cast<uint32_t>(SDL_GetTicks64() & 0xFFFFFFFFull);
}

void SDL_Delay(uint32_t ms) {
  if (ms > 0) {
    const uint32_t bounded_ms = std::min<uint32_t>(ms, 1000u);
    struct timespec ts{
        static_cast<time_t>(bounded_ms / 1000u),
        static_cast<long>((bounded_ms % 1000u) * 1000000ull),
    };
    nanosleep(&ts, nullptr);
  }
}

namespace {

#if defined(__wasm__)
struct SharedGLBridge {
  void* (*create_context)(int32_t) = nullptr;
  void (*destroy_context)(void*) = nullptr;
  void (*make_current)(void*) = nullptr;
  void* (*get_current)() = nullptr;
  void (*set_swap_interval)(void*, uint32_t) = nullptr;
  void (*swap_window)() = nullptr;
  bool resolved = false;
  bool available = false;
  std::mutex mutex;

  bool EnsureResolved() noexcept {
    std::lock_guard<std::mutex> lock(mutex);
    if (resolved) {
      return available;
    }
    resolved = true;

    auto try_open = [&](const char* candidate) -> void* {
      if (!candidate || candidate[0] == '\0') {
        return nullptr;
      }
      return ::dlopen(candidate, RTLD_LOCAL | RTLD_NOW);
    };

    void* handle = nullptr;
    if (const char* env_dir = std::getenv("FEX_THUNKHOSTLIBS")) {
      size_t len = std::strlen(env_dir);
      while (len > 0 && env_dir[len - 1] == '/') {
        --len;
      }
      if (len > 0 && len + 16 < 512) {
        char path[512];
        std::snprintf(path, sizeof(path), "%.*s/libGL-host.so", static_cast<int>(len), env_dir);
        handle = try_open(path);
      }
    }
    if (!handle) {
      handle = try_open("/usr/local/lib/fex-emu/HostThunks/libGL-host.so");
    }
    if (!handle) {
      handle = try_open("/usr/lib/fex-emu/HostThunks/libGL-host.so");
    }
    if (!handle) {
      handle = try_open("libGL-host.so");
    }
    if (!handle) {
      return false;
    }

    create_context = reinterpret_cast<void* (*)(int32_t)>(::dlsym(handle, "fex_gl_shared_create_context"));
    destroy_context = reinterpret_cast<void (*)(void*)>(::dlsym(handle, "fex_gl_shared_destroy_context"));
    make_current = reinterpret_cast<void (*)(void*)>(::dlsym(handle, "fex_gl_shared_make_current"));
    get_current = reinterpret_cast<void* (*)()>(::dlsym(handle, "fex_gl_shared_get_current"));
    set_swap_interval = reinterpret_cast<void (*)(void*, uint32_t)>(::dlsym(handle, "fex_gl_shared_set_swap_interval"));
    swap_window = reinterpret_cast<void (*)()>(::dlsym(handle, "fex_gl_shared_swap_window"));
    available = create_context && destroy_context && make_current && get_current && set_swap_interval && swap_window;
    return available;
  }
};

SharedGLBridge g_sdl_shared_gl;
#else
struct NativeSdlGlContext {
  int32_t disp_handle = 1;
  uint32_t swap_interval = 1;
};
NativeSdlGlContext* g_native_gl_current = nullptr;

__attribute__((weak)) void* fex_gl_shared_create_context(int32_t disp_handle) {
  return new NativeSdlGlContext{disp_handle, 1};
}
__attribute__((weak)) void fex_gl_shared_destroy_context(void* ctx) {
  auto* c = static_cast<NativeSdlGlContext*>(ctx);
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    if (g_native_gl_current == c) {
      g_native_gl_current = nullptr;
    }
  }
  delete c;
}
__attribute__((weak)) void fex_gl_shared_make_current(void* ctx) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  g_native_gl_current = static_cast<NativeSdlGlContext*>(ctx);
}
__attribute__((weak)) void* fex_gl_shared_get_current() {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  return g_native_gl_current;
}
__attribute__((weak)) void fex_gl_shared_set_swap_interval(void* ctx, uint32_t interval) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  if (auto* c = static_cast<NativeSdlGlContext*>(ctx)) {
    c->swap_interval = interval;
  }
}
__attribute__((weak)) void fex_gl_shared_swap_window() {
  int32_t disp_handle = 0;
  uint32_t swap_interval = 1;
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    if (!g_native_gl_current) {
      return;
    }
    disp_handle = g_native_gl_current->disp_handle;
    swap_interval = g_native_gl_current->swap_interval;
  }
  fex_disp_surface_present(disp_handle, 0, 0, 0, 0, swap_interval ? 1u : 0u);
}
#endif

int g_sdl_gl_attrs[32] = {};
uint32_t g_sdl_gl_swap_interval = 1;

} // namespace

SDL_GLContext SDL_GL_CreateContext(SDL_Window* window) {
  if (!window || window->disp_handle <= 0) {
    SetErrorMessage("SDL_GL_CreateContext: invalid window");
    return nullptr;
  }
  uint32_t swap_interval = 1;
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    swap_interval = g_sdl_gl_swap_interval;
  }
#if defined(__wasm__)
  if (!g_sdl_shared_gl.EnsureResolved()) {
    SetErrorMessage("SDL_GL_CreateContext: failed to resolve libGL-host.so");
    return nullptr;
  }
  void* ctx = g_sdl_shared_gl.create_context(window->disp_handle);
  if (ctx) {
    g_sdl_shared_gl.set_swap_interval(ctx, swap_interval);
    g_sdl_shared_gl.make_current(ctx);
  }
  return ctx;
#else
  void* ctx = fex_gl_shared_create_context(window->disp_handle);
  if (ctx) {
    fex_gl_shared_set_swap_interval(ctx, swap_interval);
    fex_gl_shared_make_current(ctx);
  }
  return ctx;
#endif
}

void SDL_GL_DeleteContext(SDL_GLContext context) {
  if (!context) {
    return;
  }
#if defined(__wasm__)
  if (g_sdl_shared_gl.EnsureResolved()) {
    g_sdl_shared_gl.destroy_context(context);
  }
#else
  fex_gl_shared_destroy_context(context);
#endif
}

int SDL_GL_MakeCurrent(SDL_Window* window, SDL_GLContext context) {
  (void)window;
#if defined(__wasm__)
  if (!g_sdl_shared_gl.EnsureResolved()) {
    return -1;
  }
  g_sdl_shared_gl.make_current(context);
  return 0;
#else
  fex_gl_shared_make_current(context);
  return 0;
#endif
}

void SDL_GL_SwapWindow(SDL_Window* window) {
  (void)window;
#if defined(__wasm__)
  if (g_sdl_shared_gl.EnsureResolved()) {
    g_sdl_shared_gl.swap_window();
  }
#else
  fex_gl_shared_swap_window();
#endif
}

int SDL_GL_SetAttribute(int attr, int value) {
  if (attr < 0 || attr >= 32) {
    return -1;
  }
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  g_sdl_gl_attrs[attr] = value;
  return 0;
}

int SDL_GL_SetSwapInterval(int interval) {
  const uint32_t norm = (interval > 0) ? 1u : 0u;
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    g_sdl_gl_swap_interval = norm;
  }
#if defined(__wasm__)
  if (g_sdl_shared_gl.EnsureResolved()) {
    if (void* cur = g_sdl_shared_gl.get_current()) {
      g_sdl_shared_gl.set_swap_interval(cur, norm);
    }
  }
#else
  if (void* cur = fex_gl_shared_get_current()) {
    fex_gl_shared_set_swap_interval(cur, norm);
  }
#endif
  return 0;
}

void SDL_GetWindowSize(SDL_Window* window, int* w, int* h) {
  int lw = 0;
  int lh = 0;
  if (fex::sdl2::GetWindowDimensions(window, &lw, &lh)) {
    if (w) *w = lw;
    if (h) *h = lh;
  } else {
    if (w) *w = 0;
    if (h) *h = 0;
  }
}

void SDL_SetWindowTitle(SDL_Window* window, const char* title) {
  if (window) {
    window->title = title ? title : "";
  }
}

int SDL_SetRenderDrawBlendMode(SDL_Renderer* renderer, SDL_BlendMode blendMode) {
  if (!renderer) {
    SetErrorMessage("SDL_SetRenderDrawBlendMode: null renderer");
    return -1;
  }
  renderer->blend_mode = static_cast<int>(blendMode);
  return 0;
}

int SDL_RenderCopyEx(SDL_Renderer* renderer, SDL_Texture* texture, const SDL_Rect* srcrect,
                     const SDL_Rect* dstrect, double angle, const SDL_Point* center,
                     SDL_RendererFlip flip) {
  (void)angle;
  (void)center;
  if (!renderer || !renderer->window || !texture) {
    SetErrorMessage("SDL_RenderCopyEx: invalid arguments");
    return -1;
  }
  if (flip == SDL_FLIP_NONE) {
    return SDL_RenderCopy(renderer, texture, srcrect, dstrect);
  }
  const SDL_Rect src = srcrect ? *srcrect : SDL_Rect{0, 0, texture->w, texture->h};
  const SDL_Rect dst = dstrect ? *dstrect : SDL_Rect{0, 0, renderer->window->w, renderer->window->h};
  if (src.w <= 0 || src.h <= 0 || dst.w <= 0 || dst.h <= 0) {
    return 0;
  }
  if (src.x < 0 || src.y < 0 ||
      static_cast<int64_t>(src.x) + static_cast<int64_t>(src.w) > texture->w ||
      static_cast<int64_t>(src.y) + static_cast<int64_t>(src.h) > texture->h) {
    SetErrorMessage("SDL_RenderCopyEx: srcrect out of bounds");
    return -1;
  }
  const int clip_x0 = std::max(0, dst.x);
  const int clip_y0 = std::max(0, dst.y);
  const int clip_x1 = static_cast<int>(std::min<int64_t>(renderer->window->w, static_cast<int64_t>(dst.x) + static_cast<int64_t>(dst.w)));
  const int clip_y1 = static_cast<int>(std::min<int64_t>(renderer->window->h, static_cast<int64_t>(dst.y) + static_cast<int64_t>(dst.h)));
  if (clip_x0 >= clip_x1 || clip_y0 >= clip_y1) {
    return 0;
  }
  const bool flip_h = (flip & SDL_FLIP_HORIZONTAL) != 0;
  const bool flip_v = (flip & SDL_FLIP_VERTICAL) != 0;
  for (int dy = clip_y0; dy < clip_y1; ++dy) {
    int sy_rel = ((dy - dst.y) * src.h) / dst.h;
    if (flip_v) sy_rel = (src.h - 1) - sy_rel;
    const uint32_t* srow = texture->pixels.data() +
                           static_cast<size_t>(src.y + sy_rel) * static_cast<size_t>(texture->w);
    uint32_t* drow = renderer->window->pixels.data() +
                     static_cast<size_t>(dy) * static_cast<size_t>(renderer->window->w);
    for (int dx = clip_x0; dx < clip_x1; ++dx) {
      int sx_rel = ((dx - dst.x) * src.w) / dst.w;
      if (flip_h) sx_rel = (src.w - 1) - sx_rel;
      drow[dx] = srow[src.x + sx_rel];
    }
  }
  const SDL_Rect this_dirty{clip_x0, clip_y0, clip_x1 - clip_x0, clip_y1 - clip_y0};
  if (!renderer->has_dirty) {
    renderer->has_dirty = true;
    renderer->dirty_rect = this_dirty;
  } else {
    const int ux0 = std::min(renderer->dirty_rect.x, this_dirty.x);
    const int uy0 = std::min(renderer->dirty_rect.y, this_dirty.y);
    const int ux1 = std::max(renderer->dirty_rect.x + renderer->dirty_rect.w,
                             this_dirty.x + this_dirty.w);
    const int uy1 = std::max(renderer->dirty_rect.y + renderer->dirty_rect.h,
                             this_dirty.y + this_dirty.h);
    renderer->dirty_rect = SDL_Rect{ux0, uy0, ux1 - ux0, uy1 - uy0};
  }
  return 0;
}

const uint8_t* SDL_GetKeyboardState(int* numkeys) {
  if (numkeys) {
    *numkeys = static_cast<int>(sizeof(g_keyboard_state));
  }
  return g_keyboard_state;
}

int SDL_Vulkan_LoadLibrary(const char* path) {
  (void)path;
  return 0;
}

int SDL_Vulkan_GetInstanceExtensions(SDL_Window* window, unsigned int* pCount,
                                     const char** pNames) {
  (void)window;
  static const char* const kExts[2] = {"VK_KHR_surface", "VK_KHR_xlib_surface"};
  if (!pCount) {
    return 0;
  }
  if (!pNames) {
    *pCount = 2;
    return 1;
  }
  const unsigned int n = std::min(*pCount, 2u);
  for (unsigned int i = 0; i < n; ++i) {
    pNames[i] = kExts[i];
  }
  *pCount = n;
  return 1;
}

int SDL_Vulkan_CreateSurface(SDL_Window* window, void* instance, uint64_t* surface) {
  (void)instance;
  if (!window || !surface) {
    return 0;
  }
  *surface = static_cast<uint64_t>(window->disp_handle > 0 ? window->disp_handle : 1);
  return 1;
}

void SDL_Vulkan_GetDrawableSize(SDL_Window* window, int* w, int* h) {
  SDL_GetWindowSize(window, w, h);
}

void SDL_ClearError(void) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  g_last_error.clear();
}

int SDL_SetHint(const char* name, const char* value) {
  if (!name || !value) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  g_hints[name] = value;
  return 1;
}

const char* SDL_GetHint(const char* name) {
  if (!name) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  auto it = g_hints.find(name);
  if (it == g_hints.end()) {
    return nullptr;
  }
  static thread_local std::string tls_hint;
  tls_hint = it->second;
  return tls_hint.c_str();
}

void SDL_SetWindowSize(SDL_Window* window, int w, int h) {
  if (!window || w <= 0 || h <= 0) {
    return;
  }
  if (window->w == w && window->h == h) {
    return;
  }
  if (window->disp_handle > 0) {
    fex_disp_surface_destroy(window->disp_handle);
    window->disp_handle = 0;
  }
  window->w = w;
  window->h = h;
  window->pixels.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0xFF000000u);
  window->surface.w = w;
  window->surface.h = h;
  window->surface.pitch = w * 4;
  window->surface.pixels = window->pixels.data();
  window->surface.clip_rect = SDL_Rect{0, 0, w, h};
  window->disp_handle = fex_disp_surface_create(
      static_cast<uint32_t>(w), static_cast<uint32_t>(h), FEX_DISP_FORMAT_ARGB8888,
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(window->pixels.data())),
      static_cast<uint32_t>(window->surface.pitch));
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  g_active_surface_handle = window->disp_handle;
}

SDL_Surface* SDL_CreateRGBSurface(uint32_t flags, int width, int height, int depth,
                                  uint32_t Rmask, uint32_t Gmask, uint32_t Bmask,
                                  uint32_t Amask) {
  (void)flags;
  if (width <= 0 || height <= 0) {
    return nullptr;
  }
  const int bpp = depth > 0 ? depth : 32;
  const int bytes_pp = std::max(1, (bpp + 7) / 8);
  if (width > std::numeric_limits<int>::max() / bytes_pp) {
    return nullptr;
  }
  const int pitch = width * bytes_pp;
  if (static_cast<size_t>(height) > std::numeric_limits<size_t>::max() / static_cast<size_t>(pitch)) {
    return nullptr;
  }
  auto* surf = static_cast<SDL_Surface*>(std::calloc(1, sizeof(SDL_Surface)));
  auto* fmt = static_cast<SDL_PixelFormat*>(std::calloc(1, sizeof(SDL_PixelFormat)));
  void* pixels = (surf && fmt) ? std::calloc(static_cast<size_t>(height) * static_cast<size_t>(pitch), 1) : nullptr;
  if (!surf || !fmt || !pixels) {
    std::free(pixels);
    std::free(surf);
    std::free(fmt);
    return nullptr;
  }
  fmt->format = SDL_PIXELFORMAT_ARGB8888;
  fmt->BitsPerPixel = static_cast<uint8_t>(bpp);
  fmt->BytesPerPixel = static_cast<uint8_t>(bytes_pp);
  fmt->Rmask = Rmask ? Rmask : 0x00FF0000u;
  fmt->Gmask = Gmask ? Gmask : 0x0000FF00u;
  fmt->Bmask = Bmask ? Bmask : 0x000000FFu;
  fmt->Amask = Amask ? Amask : 0xFF000000u;
  surf->format = fmt;
  surf->w = width;
  surf->h = height;
  surf->pitch = pitch;
  surf->pixels = pixels;
  surf->clip_rect = SDL_Rect{0, 0, width, height};
  surf->refcount = 1;
  return surf;
}

void SDL_FreeSurface(SDL_Surface* surface) {
  if (!surface) {
    return;
  }
  std::free(surface->pixels);
  std::free(surface->format);
  std::free(surface);
}

SDL_Texture* SDL_CreateTextureFromSurface(SDL_Renderer* renderer, SDL_Surface* surface) {
  if (!renderer || !surface || surface->w <= 0 || surface->h <= 0) {
    return nullptr;
  }
  const uint32_t fmt = surface->format ? surface->format->format : SDL_PIXELFORMAT_ARGB8888;
  SDL_Texture* tex = SDL_CreateTexture(renderer, fmt, SDL_TEXTUREACCESS_STATIC, surface->w, surface->h);
  if (!tex) {
    return nullptr;
  }
  if (surface->pixels && surface->pitch > 0) {
    (void)SDL_UpdateTexture(tex, nullptr, surface->pixels, surface->pitch);
  }
  return tex;
}

int SDL_RenderSetLogicalSize(SDL_Renderer* renderer, int w, int h) {
  if (!renderer) {
    return -1;
  }
  renderer->logical_w = w;
  renderer->logical_h = h;
  return 0;
}

static void ExpandDirtyRect(SDL_Renderer* renderer, int x, int y, int w, int h) noexcept {
  if (w <= 0 || h <= 0) return;
  if (!renderer->has_dirty) {
    renderer->has_dirty = true;
    renderer->dirty_rect = SDL_Rect{x, y, w, h};
  } else {
    const int ux0 = std::min(renderer->dirty_rect.x, x);
    const int uy0 = std::min(renderer->dirty_rect.y, y);
    const int ux1 = std::max(renderer->dirty_rect.x + renderer->dirty_rect.w, x + w);
    const int uy1 = std::max(renderer->dirty_rect.y + renderer->dirty_rect.h, y + h);
    renderer->dirty_rect = SDL_Rect{ux0, uy0, ux1 - ux0, uy1 - uy0};
  }
}

int SDL_RenderDrawPoint(SDL_Renderer* renderer, int x, int y) {
  if (!renderer || !renderer->window) {
    return -1;
  }
  SDL_Window* win = renderer->window;
  if (x < 0 || y < 0 || x >= win->w || y >= win->h) {
    return 0;
  }
  win->pixels[static_cast<size_t>(y) * static_cast<size_t>(win->w) + static_cast<size_t>(x)] =
      PackARGB8888(renderer->draw_r, renderer->draw_g, renderer->draw_b, renderer->draw_a);
  ExpandDirtyRect(renderer, x, y, 1, 1);
  return 0;
}

int SDL_RenderDrawLine(SDL_Renderer* renderer, int x1, int y1, int x2, int y2) {
  if (!renderer || !renderer->window) {
    return -1;
  }
  int dx = std::abs(x2 - x1);
  int sx = x1 < x2 ? 1 : -1;
  int dy = -std::abs(y2 - y1);
  int sy = y1 < y2 ? 1 : -1;
  int err = dx + dy;
  int cx = x1;
  int cy = y1;
  for (;;) {
    (void)SDL_RenderDrawPoint(renderer, cx, cy);
    if (cx == x2 && cy == y2) break;
    int e2 = 2 * err;
    if (e2 >= dy) {
      err += dy;
      cx += sx;
    }
    if (e2 <= dx) {
      err += dx;
      cy += sy;
    }
  }
  return 0;
}

int SDL_RenderDrawRect(SDL_Renderer* renderer, const SDL_Rect* rect) {
  if (!renderer || !renderer->window) {
    return -1;
  }
  const SDL_Rect r = rect ? *rect : SDL_Rect{0, 0, renderer->window->w, renderer->window->h};
  if (r.w <= 0 || r.h <= 0) {
    return 0;
  }
  const int x1 = r.x;
  const int y1 = r.y;
  const int x2 = r.x + r.w - 1;
  const int y2 = r.y + r.h - 1;
  (void)SDL_RenderDrawLine(renderer, x1, y1, x2, y1);
  (void)SDL_RenderDrawLine(renderer, x2, y1, x2, y2);
  (void)SDL_RenderDrawLine(renderer, x2, y2, x1, y2);
  (void)SDL_RenderDrawLine(renderer, x1, y2, x1, y1);
  return 0;
}

int SDL_SetTextureBlendMode(SDL_Texture* texture, SDL_BlendMode blendMode) {
  if (!texture) return -1;
  texture->blend_mode = static_cast<int>(blendMode);
  return 0;
}

int SDL_SetTextureAlphaMod(SDL_Texture* texture, uint8_t alpha) {
  if (!texture) return -1;
  texture->alpha_mod = alpha;
  return 0;
}

int SDL_SetTextureColorMod(SDL_Texture* texture, uint8_t r, uint8_t g, uint8_t b) {
  if (!texture) return -1;
  texture->color_r = r;
  texture->color_g = g;
  texture->color_b = b;
  return 0;
}

int SDL_QueryTexture(SDL_Texture* texture, uint32_t* format, int* access, int* w, int* h) {
  if (!texture) return -1;
  if (format) *format = texture->format;
  if (access) *access = texture->access;
  if (w) *w = texture->w;
  if (h) *h = texture->h;
  return 0;
}

int SDL_LockTexture(SDL_Texture* texture, const SDL_Rect* rect, void** pixels, int* pitch) {
  if (!texture || !pixels || !pitch) return -1;
  const int rx = rect ? std::max(0, rect->x) : 0;
  const int ry = rect ? std::max(0, rect->y) : 0;
  if (rx >= texture->w || ry >= texture->h) return -1;
  *pixels = texture->pixels.data() + static_cast<size_t>(ry) * static_cast<size_t>(texture->w) +
            static_cast<size_t>(rx);
  *pitch = texture->pitch;
  return 0;
}

void SDL_UnlockTexture(SDL_Texture* texture) {
  (void)texture;
}

uint32_t SDL_GetMouseState(int* x, int* y) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  if (x) *x = g_mouse_x;
  if (y) *y = g_mouse_y;
  return g_mouse_buttons;
}

int SDL_ShowCursor(int toggle) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  if (toggle == 0 || toggle == 1) {
    g_cursor_visible = toggle;
  }
  return g_cursor_visible;
}

int SDL_SetRelativeMouseMode(int enabled) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  g_relative_mouse_mode = enabled ? 1 : 0;
  return 0;
}

void SDL_StartTextInput(void) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  g_text_input_active = true;
}

void SDL_StopTextInput(void) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  g_text_input_active = false;
}

uint64_t SDL_GetPerformanceCounter(void) {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

uint64_t SDL_GetPerformanceFrequency(void) {
  return 1000000000ull;
}

SDL_AudioDeviceID SDL_OpenAudioDevice(const char* device, int iscapture,
                                      const SDL_AudioSpec* desired, SDL_AudioSpec* obtained,
                                      int allowed_changes) {
  (void)device;
  (void)iscapture;
  (void)allowed_changes;
  AudioDeviceState st{};
  if (desired) {
    st.freq = desired->freq > 0 ? desired->freq : 44100;
    st.format = desired->format ? desired->format : 0x8010u;
    st.channels = desired->channels > 0 ? desired->channels : 2;
    st.samples = desired->samples > 0 ? desired->samples : 1024;
  }
  uint32_t fex_fmt = FEX_AUDIO_FORMAT_S16LE;
  uint32_t sample_bytes = 2u;
  if (st.format == 0x8120u) {
    fex_fmt = FEX_AUDIO_FORMAT_F32LE;
    sample_bytes = 4u;
  } else if (st.format == 0x8020u) {
    fex_fmt = FEX_AUDIO_FORMAT_S32LE;
    sample_bytes = 4u;
  }
  if (obtained) {
    *obtained = desired ? *desired : SDL_AudioSpec{};
    obtained->freq = st.freq;
    obtained->format = st.format;
    obtained->channels = st.channels;
    obtained->samples = st.samples;
    obtained->size = static_cast<uint32_t>(st.samples) * static_cast<uint32_t>(st.channels) * sample_bytes;
  }
  st.ring_capacity = 65536u;
  st.ring_storage = std::make_unique<uint8_t[]>(FEX_AUDIO_RING_HEADER_BYTES + st.ring_capacity);
  std::memset(st.ring_storage.get(), 0, FEX_AUDIO_RING_HEADER_BYTES + st.ring_capacity);
  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(st.ring_storage.get());
  hdr->write_pos = 0;
  hdr->read_pos = 0;
  hdr->capacity_bytes = st.ring_capacity;
  hdr->frame_bytes = static_cast<uint32_t>(st.channels) * sample_bytes;
  hdr->sample_rate = static_cast<uint32_t>(st.freq);
  hdr->channels = static_cast<uint32_t>(st.channels);
  hdr->format = fex_fmt;
  hdr->underrun_count = 0;

  st.stream_handle = fex_audio_stream_open(
      hdr->sample_rate, hdr->channels, hdr->format,
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(st.ring_storage.get())),
      st.ring_capacity);
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  const SDL_AudioDeviceID id = g_next_audio_id++;
  g_audio_devices.emplace(id, std::move(st));
  return id;
}

void SDL_PauseAudioDevice(SDL_AudioDeviceID dev, int pause_on) {
  int32_t handle = 0;
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    auto it = g_audio_devices.find(dev);
    if (it == g_audio_devices.end()) return;
    it->second.paused = pause_on ? 1 : 0;
    handle = it->second.stream_handle;
  }
  (void)fex_audio_stream_pause(handle, pause_on ? 1u : 0u);
}

int SDL_QueueAudio(SDL_AudioDeviceID dev, const void* data, uint32_t len) {
  if (!data || len == 0) {
    return 0;
  }
  int32_t handle = 0;
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    auto it = g_audio_devices.find(dev);
    if (it == g_audio_devices.end() || !it->second.ring_storage) return -1;
    AudioDeviceState& st = it->second;
    auto* hdr = reinterpret_cast<FexAudioRingHeader*>(st.ring_storage.get());
    uint8_t* ring_data = st.ring_storage.get() + FEX_AUDIO_RING_HEADER_BYTES;
    const uint32_t cap = st.ring_capacity;
    const auto* src = static_cast<const uint8_t*>(data);
    uint32_t remaining = len;
    uint32_t src_off = 0;
    uint32_t cur_w = hdr->write_pos;
    while (remaining > 0) {
      const uint32_t idx = cur_w % cap;
      const uint32_t chunk = std::min(remaining, cap - idx);
      std::memcpy(ring_data + idx, src + src_off, chunk);
      cur_w += chunk;
      src_off += chunk;
      remaining -= chunk;
    }
    hdr->write_pos += len;
    st.queued_bytes += len;
    handle = st.stream_handle;
  }
  return fex_audio_stream_write_notify(handle, len) < 0 ? -1 : 0;
}

uint32_t SDL_GetQueuedAudioSize(SDL_AudioDeviceID dev) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  auto it = g_audio_devices.find(dev);
  if (it == g_audio_devices.end() || !it->second.ring_storage) return 0u;
  const auto* hdr = reinterpret_cast<const FexAudioRingHeader*>(it->second.ring_storage.get());
  return hdr->write_pos - hdr->read_pos;
}

void SDL_ClearQueuedAudio(SDL_AudioDeviceID dev) {
  std::lock_guard<std::mutex> lock(g_sdl2_mutex);
  auto it = g_audio_devices.find(dev);
  if (it == g_audio_devices.end() || !it->second.ring_storage) return;
  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(it->second.ring_storage.get());
  hdr->read_pos = hdr->write_pos;
  it->second.queued_bytes = 0;
}

void SDL_CloseAudioDevice(SDL_AudioDeviceID dev) {
  int32_t handle = 0;
  AudioDeviceState removed{};
  {
    std::lock_guard<std::mutex> lock(g_sdl2_mutex);
    auto it = g_audio_devices.find(dev);
    if (it == g_audio_devices.end()) return;
    handle = it->second.stream_handle;
    removed = std::move(it->second);
    g_audio_devices.erase(it);
  }
  (void)fex_audio_stream_close(handle);
}

int SDL_RenderFillRect(SDL_Renderer* renderer, const SDL_Rect* rect) {
  if (!renderer || !renderer->window) {
    return -1;
  }
  SDL_Window* win = renderer->window;
  const SDL_Rect r = rect ? *rect : SDL_Rect{0, 0, win->w, win->h};
  if (r.w <= 0 || r.h <= 0) {
    return 0;
  }
  const int x0 = std::max(0, r.x);
  const int y0 = std::max(0, r.y);
  const int x1 = static_cast<int>(std::min<int64_t>(win->w, static_cast<int64_t>(r.x) + static_cast<int64_t>(r.w)));
  const int y1 = static_cast<int>(std::min<int64_t>(win->h, static_cast<int64_t>(r.y) + static_cast<int64_t>(r.h)));
  if (x0 >= x1 || y0 >= y1) {
    return 0;
  }
  const uint32_t color = PackARGB8888(renderer->draw_r, renderer->draw_g, renderer->draw_b, renderer->draw_a);
  for (int y = y0; y < y1; ++y) {
    uint32_t* row = win->pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(win->w);
    std::fill(row + x0, row + x1, color);
  }
  ExpandDirtyRect(renderer, x0, y0, x1 - x0, y1 - y0);
  return 0;
}

int SDL_RenderFillRects(SDL_Renderer* renderer, const SDL_Rect* rects, int count) {
  if (!renderer || !renderer->window) {
    return -1;
  }
  if (!rects || count <= 0) {
    return 0;
  }
  for (int i = 0; i < count; ++i) {
    if (SDL_RenderFillRect(renderer, &rects[i]) != 0) {
      return -1;
    }
  }
  return 0;
}

int SDL_UpdateYUVTexture(SDL_Texture* texture, const SDL_Rect* rect,
                         const uint8_t* Yplane, int Ypitch,
                         const uint8_t* Uplane, int Upitch,
                         const uint8_t* Vplane, int Vpitch) {
  if (!texture || !Yplane || !Uplane || !Vplane || Ypitch <= 0 || Upitch <= 0 || Vpitch <= 0) {
    return -1;
  }
  SDL_Rect target{0, 0, texture->w, texture->h};
  if (rect) {
    if (rect->x < 0 || rect->y < 0 || rect->w <= 0 || rect->h <= 0 ||
        rect->x > texture->w || rect->y > texture->h ||
        rect->w > texture->w - rect->x || rect->h > texture->h - rect->y) {
      return -1;
    }
    target = *rect;
  }
  const int uv_w = (target.w + 1) / 2;
  if (Ypitch < target.w || Upitch < uv_w || Vpitch < uv_w) {
    return -1;
  }
  auto clamp_u8 = [](int v) noexcept -> uint8_t {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
  };
  for (int row = 0; row < target.h; ++row) {
    uint32_t* dst_row = texture->pixels.data() +
                        static_cast<size_t>(target.y + row) * static_cast<size_t>(texture->w) +
                        static_cast<size_t>(target.x);
    const uint8_t* y_row = Yplane + static_cast<size_t>(row) * static_cast<size_t>(Ypitch);
    const uint8_t* u_row = Uplane + static_cast<size_t>(row >> 1) * static_cast<size_t>(Upitch);
    const uint8_t* v_row = Vplane + static_cast<size_t>(row >> 1) * static_cast<size_t>(Vpitch);
    for (int col = 0; col < target.w; ++col) {
      const int c = static_cast<int>(y_row[col]) - 16;
      const int d = static_cast<int>(u_row[col >> 1]) - 128;
      const int e = static_cast<int>(v_row[col >> 1]) - 128;
      const uint8_t r = clamp_u8((298 * c + 409 * e + 128) >> 8);
      const uint8_t g = clamp_u8((298 * c - 100 * d - 208 * e + 128) >> 8);
      const uint8_t b = clamp_u8((298 * c + 516 * d + 128) >> 8);
      dst_row[col] = PackARGB8888(r, g, b, 255);
    }
  }
  return 0;
}

void SDL_MixAudioFormat(uint8_t* dst, const uint8_t* src, uint16_t format, uint32_t len, int volume) {
  if (!dst || !src || len == 0 || volume <= 0) return;
  const float scale = (volume >= 128) ? 1.0f : (static_cast<float>(volume) / 128.0f);
  if (format == 0x8120u) {
    const uint32_t count = len / 4u;
    for (uint32_t i = 0; i < count; ++i) {
      float d = 0.0f, s = 0.0f;
      std::memcpy(&d, dst + i * 4u, 4u);
      std::memcpy(&s, src + i * 4u, 4u);
      float out = std::clamp(d + s * scale, -1.0f, 1.0f);
      std::memcpy(dst + i * 4u, &out, 4u);
    }
  } else {
    const uint32_t count = len / 2u;
    for (uint32_t i = 0; i < count; ++i) {
      int16_t d = 0, s = 0;
      std::memcpy(&d, dst + i * 2u, 2u);
      std::memcpy(&s, src + i * 2u, 2u);
      int32_t mixed = static_cast<int32_t>(d) + static_cast<int32_t>(static_cast<float>(s) * scale);
      const int16_t out = static_cast<int16_t>(std::clamp(mixed, -32768, 32767));
      std::memcpy(dst + i * 2u, &out, 2u);
    }
  }
}

} // extern "C"
