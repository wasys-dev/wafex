// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|SDL2
$end_info$
*/

#include "SDL2ThinABI.h"
#include "SDL2BridgeRuntime.h"
#include "common/Guest.h"

#include <cstdlib>
#include <cstring>
#include <pthread.h>

#include "thunkgen_guest_libSDL2.inl"

LOAD_LIB(libSDL2)

namespace {

struct GuestWindowSurface {
  SDL_Window* window = nullptr;
  SDL_PixelFormat format{};
  SDL_Surface surface{};
  uint32_t* pixels = nullptr;
  int w = 0;
  int h = 0;
};

pthread_mutex_t g_guest_surfaces_mutex = PTHREAD_MUTEX_INITIALIZER;
GuestWindowSurface** g_guest_surfaces = nullptr;
size_t g_guest_surface_count = 0;

struct MutexGuard {
  explicit MutexGuard(pthread_mutex_t* m) noexcept : mu(m) { pthread_mutex_lock(mu); }
  ~MutexGuard() { pthread_mutex_unlock(mu); }
  pthread_mutex_t* mu;
};

GuestWindowSurface* FindSurfaceLocked(SDL_Window* win) noexcept {
  for (size_t i = 0; i < g_guest_surface_count; ++i) {
    if (g_guest_surfaces[i] && g_guest_surfaces[i]->window == win) {
      return g_guest_surfaces[i];
    }
  }
  return nullptr;
}

void FreeGuestWindowSurface(GuestWindowSurface* entry) noexcept {
  if (!entry) {
    return;
  }
  std::free(entry->pixels);
  std::free(entry);
}

void RemoveSurfaceLocked(SDL_Window* win) noexcept {
  for (size_t i = 0; i < g_guest_surface_count; ++i) {
    if (g_guest_surfaces[i] && g_guest_surfaces[i]->window == win) {
      FreeGuestWindowSurface(g_guest_surfaces[i]);
      g_guest_surfaces[i] = g_guest_surfaces[g_guest_surface_count - 1];
      --g_guest_surface_count;
      return;
    }
  }
}

bool AddSurfaceLocked(GuestWindowSurface* entry) noexcept {
  auto* grown = static_cast<GuestWindowSurface**>(
      std::realloc(g_guest_surfaces, (g_guest_surface_count + 1) * sizeof(GuestWindowSurface*)));
  if (!grown) {
    return false;
  }
  g_guest_surfaces = grown;
  g_guest_surfaces[g_guest_surface_count++] = entry;
  return true;
}

bool SyncGuestSurface(SDL_Window* win) {
  if (!win) {
    return false;
  }
  uint64_t src_addr = 0;
  int pitch = 0;
  int w = 0;
  int h = 0;
  {
    MutexGuard lock(&g_guest_surfaces_mutex);
    GuestWindowSurface* entry = FindSurfaceLocked(win);
    if (!entry || !entry->pixels) {
      return false;
    }
    src_addr = reinterpret_cast<uint64_t>(entry->pixels);
    pitch = entry->surface.pitch;
    w = entry->w;
    h = entry->h;
  }
  return fexfn_pack_FEXWasmSDL2UploadWindowPixels(win, src_addr, pitch, w, h) == 0;
}

} // namespace

extern "C" {

const char* SDL_GetError(void) {
  static __thread char err_buf[256] = {};
  err_buf[0] = '\0';
  (void)fexfn_pack_FEXWasmSDL2CopyError(reinterpret_cast<uint64_t>(err_buf), sizeof(err_buf));
  return err_buf;
}

SDL_Surface* SDL_GetWindowSurface(SDL_Window* window) {
  if (!window) {
    return nullptr;
  }
  int w = 0;
  int h = 0;
  if (fexfn_pack_FEXWasmSDL2GetWindowSize(window, reinterpret_cast<uint64_t>(&w),
                                          reinterpret_cast<uint64_t>(&h)) != 0 ||
      w <= 0 || h <= 0) {
    return nullptr;
  }
  MutexGuard lock(&g_guest_surfaces_mutex);
  if (GuestWindowSurface* existing = FindSurfaceLocked(window)) {
    if (existing->w == w && existing->h == h) {
      return &existing->surface;
    }
    RemoveSurfaceLocked(window);
  }
  auto* entry = static_cast<GuestWindowSurface*>(std::calloc(1, sizeof(GuestWindowSurface)));
  if (!entry) {
    return nullptr;
  }
  entry->pixels = static_cast<uint32_t*>(std::calloc(static_cast<size_t>(w) * static_cast<size_t>(h),
                                                     sizeof(uint32_t)));
  if (!entry->pixels || !AddSurfaceLocked(entry)) {
    FreeGuestWindowSurface(entry);
    return nullptr;
  }
  entry->window = window;
  entry->w = w;
  entry->h = h;
  entry->format.format = SDL_PIXELFORMAT_ARGB8888;
  entry->format.BitsPerPixel = 32;
  entry->format.BytesPerPixel = 4;
  entry->format.Rmask = 0x00FF0000u;
  entry->format.Gmask = 0x0000FF00u;
  entry->format.Bmask = 0x000000FFu;
  entry->format.Amask = 0xFF000000u;
  entry->surface.flags = 0;
  entry->surface.format = &entry->format;
  entry->surface.w = w;
  entry->surface.h = h;
  entry->surface.pitch = w * 4;
  entry->surface.pixels = entry->pixels;
  entry->surface.clip_rect = SDL_Rect{0, 0, w, h};
  entry->surface.refcount = 1;
  return &entry->surface;
}

int SDL_UpdateWindowSurface(SDL_Window* window) {
  (void)SyncGuestSurface(window);
  return fexfn_pack_SDL_UpdateWindowSurface(window);
}

int SDL_UpdateWindowSurfaceRects(SDL_Window* window, const SDL_Rect* rects, int numrects) {
  (void)SyncGuestSurface(window);
  return fexfn_pack_SDL_UpdateWindowSurfaceRects(window, rects, numrects);
}

void SDL_DestroyWindow(SDL_Window* window) {
  if (window) {
    MutexGuard lock(&g_guest_surfaces_mutex);
    RemoveSurfaceLocked(window);
  }
  fexfn_pack_SDL_DestroyWindow(window);
}

void SDL_Quit(void) {
  {
    MutexGuard lock(&g_guest_surfaces_mutex);
    for (size_t i = 0; i < g_guest_surface_count; ++i) {
      FreeGuestWindowSurface(g_guest_surfaces[i]);
    }
    std::free(g_guest_surfaces);
    g_guest_surfaces = nullptr;
    g_guest_surface_count = 0;
  }
  fexfn_pack_SDL_Quit();
}

const uint8_t* SDL_GetKeyboardState(int* numkeys) {
  static uint8_t guest_keystate[512] = {};
  int local_numkeys = 512;
  (void)fexfn_pack_FEXWasmSDL2GetKeyboardState(
      reinterpret_cast<uint64_t>(guest_keystate), sizeof(guest_keystate),
      reinterpret_cast<uint64_t>(&local_numkeys));
  if (numkeys) {
    *numkeys = local_numkeys;
  }
  return guest_keystate;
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
  const unsigned int n = (*pCount < 2u) ? *pCount : 2u;
  for (unsigned int i = 0; i < n; ++i) {
    pNames[i] = kExts[i];
  }
  *pCount = n;
  return 1;
}

const char* SDL_GetHint(const char* name) {
  static __thread char hint_buf[512] = {};
  if (!name) {
    return nullptr;
  }
  hint_buf[0] = '\0';
  if (fexfn_pack_FEXWasmSDL2CopyHint(name, reinterpret_cast<uint64_t>(hint_buf),
                                    sizeof(hint_buf)) != 0) {
    return nullptr;
  }
  return hint_buf;
}

SDL_Surface* SDL_CreateRGBSurface(uint32_t flags, int width, int height, int depth,
                                  uint32_t Rmask, uint32_t Gmask, uint32_t Bmask,
                                  uint32_t Amask) {
  (void)flags;
  if (width <= 0 || height <= 0) {
    return nullptr;
  }
  auto* entry = static_cast<GuestWindowSurface*>(std::calloc(1, sizeof(GuestWindowSurface)));
  if (!entry) {
    return nullptr;
  }
  const int bpp = (depth > 0) ? depth : 32;
  const int bytes_pp = (bpp + 7) / 8;
  const int pitch = width * (bytes_pp > 0 ? bytes_pp : 4);
  entry->pixels = static_cast<uint32_t*>(
      std::calloc(static_cast<size_t>(height) * static_cast<size_t>(pitch), 1));
  if (!entry->pixels) {
    std::free(entry);
    return nullptr;
  }
  entry->w = width;
  entry->h = height;
  entry->format.format = SDL_PIXELFORMAT_ARGB8888;
  entry->format.BitsPerPixel = static_cast<uint8_t>(bpp);
  entry->format.BytesPerPixel = static_cast<uint8_t>(bytes_pp);
  entry->format.Rmask = Rmask ? Rmask : 0x00FF0000u;
  entry->format.Gmask = Gmask ? Gmask : 0x0000FF00u;
  entry->format.Bmask = Bmask ? Bmask : 0x000000FFu;
  entry->format.Amask = Amask ? Amask : 0xFF000000u;
  entry->surface.flags = 0;
  entry->surface.format = &entry->format;
  entry->surface.w = width;
  entry->surface.h = height;
  entry->surface.pitch = pitch;
  entry->surface.pixels = entry->pixels;
  entry->surface.clip_rect = SDL_Rect{0, 0, width, height};
  entry->surface.refcount = 1;
  return &entry->surface;
}

void SDL_FreeSurface(SDL_Surface* surface) {
  if (!surface) {
    return;
  }
  // GuestWindowSurface::surface is embedded; check if window is null (standalone RGB surface).
  auto* entry = reinterpret_cast<GuestWindowSurface*>(
      reinterpret_cast<char*>(surface) - offsetof(GuestWindowSurface, surface));
  if (entry->window == nullptr) {
    FreeGuestWindowSurface(entry);
  }
}

SDL_Texture* SDL_CreateTextureFromSurface(SDL_Renderer* renderer, SDL_Surface* surface) {
  if (!renderer || !surface || surface->w <= 0 || surface->h <= 0) {
    return nullptr;
  }
  const uint32_t fmt = surface->format ? surface->format->format : SDL_PIXELFORMAT_ARGB8888;
  SDL_Texture* tex = fexfn_pack_SDL_CreateTexture(renderer, fmt, SDL_TEXTUREACCESS_STATIC,
                                                  surface->w, surface->h);
  if (!tex) {
    return nullptr;
  }
  if (surface->pixels && surface->pitch > 0) {
    (void)fexfn_pack_SDL_UpdateTexture(tex, nullptr, surface->pixels, surface->pitch);
  }
  return tex;
}

namespace {
struct GuestLockedTexture {
  SDL_Texture* tex = nullptr;
  SDL_Rect rect{};
  void* pixels = nullptr;
  int pitch = 0;
};
pthread_mutex_t g_locked_tex_mutex = PTHREAD_MUTEX_INITIALIZER;
GuestLockedTexture* g_locked_textures = nullptr;
size_t g_locked_texture_count = 0;
} // namespace

int SDL_LockTexture(SDL_Texture* texture, const SDL_Rect* rect, void** pixels, int* pitch) {
  if (!texture || !pixels || !pitch) {
    return -1;
  }
  int tw = 0;
  int th = 0;
  if (fexfn_pack_SDL_QueryTexture(texture, nullptr, nullptr, &tw, &th) != 0 || tw <= 0 || th <= 0) {
    return -1;
  }
  const SDL_Rect target = rect ? *rect : SDL_Rect{0, 0, tw, th};
  if (target.w <= 0 || target.h <= 0) {
    return -1;
  }
  const int row_pitch = target.w * 4;
  void* buf = std::calloc(static_cast<size_t>(target.h), static_cast<size_t>(row_pitch));
  if (!buf) {
    return -1;
  }
  MutexGuard lock(&g_locked_tex_mutex);
  auto* grown = static_cast<GuestLockedTexture*>(
      std::realloc(g_locked_textures, (g_locked_texture_count + 1) * sizeof(GuestLockedTexture)));
  if (!grown) {
    std::free(buf);
    return -1;
  }
  g_locked_textures = grown;
  g_locked_textures[g_locked_texture_count++] = GuestLockedTexture{texture, target, buf, row_pitch};
  *pixels = buf;
  *pitch = row_pitch;
  return 0;
}

void SDL_UnlockTexture(SDL_Texture* texture) {
  if (!texture) {
    return;
  }
  SDL_Rect rect{};
  void* buf = nullptr;
  int pitch = 0;
  {
    MutexGuard lock(&g_locked_tex_mutex);
    for (size_t i = 0; i < g_locked_texture_count; ++i) {
      if (g_locked_textures[i].tex == texture) {
        rect = g_locked_textures[i].rect;
        buf = g_locked_textures[i].pixels;
        pitch = g_locked_textures[i].pitch;
        g_locked_textures[i] = g_locked_textures[g_locked_texture_count - 1];
        --g_locked_texture_count;
        break;
      }
    }
  }
  if (buf) {
    (void)fexfn_pack_SDL_UpdateTexture(texture, &rect, buf, pitch);
    std::free(buf);
  }
}

} // extern "C"
