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
#include <errno.h>
#include <limits>
#include <pthread.h>
#include <time.h>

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
      w <= 0 || h <= 0 || w > std::numeric_limits<int>::max() / 4 ||
      static_cast<size_t>(w) > std::numeric_limits<size_t>::max() / static_cast<size_t>(h) / sizeof(uint32_t)) {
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
  const int bpp = (depth > 0 && depth <= 32) ? depth : 32;
  const int bytes_pp = (bpp + 7) / 8;
  const int effective_bpp = bytes_pp > 0 ? bytes_pp : 4;
  if (width > std::numeric_limits<int>::max() / effective_bpp) {
    std::free(entry);
    return nullptr;
  }
  const int pitch = width * effective_bpp;
  if (static_cast<size_t>(height) > std::numeric_limits<size_t>::max() / static_cast<size_t>(pitch)) {
    std::free(entry);
    return nullptr;
  }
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
  if (target.w <= 0 || target.h <= 0 || target.w > std::numeric_limits<int>::max() / 4) {
    return -1;
  }
  const int row_pitch = target.w * 4;
  if (static_cast<size_t>(target.h) > std::numeric_limits<size_t>::max() / static_cast<size_t>(row_pitch)) {
    return -1;
  }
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

struct SDL_Thread {
  pthread_t thread{};
  SDL_ThreadFunction fn = nullptr;
  void* data = nullptr;
  int result = 0;
};

struct SDL_mutex {
  pthread_mutex_t mutex{};
};

struct SDL_cond {
  pthread_cond_t cond{};
};

namespace {
void* GuestThreadEntry(void* arg) {
  auto* t = static_cast<SDL_Thread*>(arg);
  if (t && t->fn) {
    t->result = t->fn(t->data);
  }
  return nullptr;
}

struct GuestAudioPump {
  SDL_AudioDeviceID dev = 0;
  void (*callback)(void* userdata, uint8_t* stream, int len) = nullptr;
  void* userdata = nullptr;
  int buf_bytes = 0;
  int sleep_us = 10000;
  volatile int paused = 1;
  volatile int stop = 0;
  pthread_t thread{};
  bool has_thread = false;
};

pthread_mutex_t g_audio_pump_mutex = PTHREAD_MUTEX_INITIALIZER;
GuestAudioPump** g_audio_pumps = nullptr;
size_t g_audio_pump_count = 0;

void* GuestAudioPumpEntry(void* arg) {
  auto* pump = static_cast<GuestAudioPump*>(arg);
  auto* buf = static_cast<uint8_t*>(std::calloc(static_cast<size_t>(pump->buf_bytes), 1));
  if (!buf) {
    return nullptr;
  }
  while (!pump->stop) {
    if (!pump->paused && pump->callback) {
      std::memset(buf, 0, static_cast<size_t>(pump->buf_bytes));
      pump->callback(pump->userdata, buf, pump->buf_bytes);
      (void)fexfn_pack_SDL_QueueAudio(pump->dev, buf, static_cast<uint32_t>(pump->buf_bytes));
    }
    struct timespec ts{0, static_cast<long>(pump->sleep_us) * 1000L};
    nanosleep(&ts, nullptr);
  }
  std::free(buf);
  return nullptr;
}
} // namespace

SDL_Thread* SDL_CreateThread(SDL_ThreadFunction fn, const char* name, void* data) {
  (void)name;
  if (!fn) return nullptr;
  auto* t = static_cast<SDL_Thread*>(std::calloc(1, sizeof(SDL_Thread)));
  if (!t) return nullptr;
  t->fn = fn;
  t->data = data;
  if (pthread_create(&t->thread, nullptr, &GuestThreadEntry, t) != 0) {
    std::free(t);
    return nullptr;
  }
  return t;
}

void SDL_WaitThread(SDL_Thread* thread, int* status) {
  if (!thread) return;
  (void)pthread_join(thread->thread, nullptr);
  if (status) *status = thread->result;
  std::free(thread);
}

SDL_mutex* SDL_CreateMutex(void) {
  auto* m = static_cast<SDL_mutex*>(std::calloc(1, sizeof(SDL_mutex)));
  if (!m) return nullptr;
  pthread_mutexattr_t attr;
  pthread_mutexattr_init(&attr);
  pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(&m->mutex, &attr);
  pthread_mutexattr_destroy(&attr);
  return m;
}

void SDL_DestroyMutex(SDL_mutex* mutex) {
  if (!mutex) return;
  pthread_mutex_destroy(&mutex->mutex);
  std::free(mutex);
}

int SDL_LockMutex(SDL_mutex* mutex) {
  if (!mutex) return -1;
  return pthread_mutex_lock(&mutex->mutex) == 0 ? 0 : -1;
}

int SDL_UnlockMutex(SDL_mutex* mutex) {
  if (!mutex) return -1;
  return pthread_mutex_unlock(&mutex->mutex) == 0 ? 0 : -1;
}

SDL_cond* SDL_CreateCond(void) {
  auto* c = static_cast<SDL_cond*>(std::calloc(1, sizeof(SDL_cond)));
  if (!c) return nullptr;
  pthread_cond_init(&c->cond, nullptr);
  return c;
}

void SDL_DestroyCond(SDL_cond* cond) {
  if (!cond) return;
  pthread_cond_destroy(&cond->cond);
  std::free(cond);
}

int SDL_CondSignal(SDL_cond* cond) {
  if (!cond) return -1;
  return pthread_cond_signal(&cond->cond) == 0 ? 0 : -1;
}

int SDL_CondWait(SDL_cond* cond, SDL_mutex* mutex) {
  if (!cond || !mutex) return -1;
  return pthread_cond_wait(&cond->cond, &mutex->mutex) == 0 ? 0 : -1;
}

int SDL_CondWaitTimeout(SDL_cond* cond, SDL_mutex* mutex, uint32_t ms) {
  if (!cond || !mutex) return -1;
  struct timespec ts{};
  clock_gettime(CLOCK_REALTIME, &ts);
  ts.tv_sec += static_cast<time_t>(ms / 1000u);
  ts.tv_nsec += static_cast<long>((ms % 1000u) * 1000000ul);
  if (ts.tv_nsec >= 1000000000L) {
    ts.tv_sec += 1;
    ts.tv_nsec -= 1000000000L;
  }
  const int rc = pthread_cond_timedwait(&cond->cond, &mutex->mutex, &ts);
  if (rc == 0) return 0;
  if (rc == ETIMEDOUT) return 1; // SDL_MUTEX_TIMEDOUT
  return -1;
}

void SDL_MixAudioFormat(uint8_t* dst, const uint8_t* src, uint16_t format, uint32_t len, int volume) {
  if (!dst || !src || len == 0 || volume <= 0) return;
  const float scale = (volume >= 128) ? 1.0f : (static_cast<float>(volume) / 128.0f);
  if (format == 0x8120u) { // AUDIO_F32LSB
    const uint32_t count = len / 4u;
    for (uint32_t i = 0; i < count; ++i) {
      float d = 0.0f, s = 0.0f;
      std::memcpy(&d, dst + i * 4u, 4u);
      std::memcpy(&s, src + i * 4u, 4u);
      float out = d + s * scale;
      if (out > 1.0f) out = 1.0f;
      if (out < -1.0f) out = -1.0f;
      std::memcpy(dst + i * 4u, &out, 4u);
    }
  } else { // S16LE default (0x8010)
    const uint32_t count = len / 2u;
    for (uint32_t i = 0; i < count; ++i) {
      int16_t d = 0, s = 0;
      std::memcpy(&d, dst + i * 2u, 2u);
      std::memcpy(&s, src + i * 2u, 2u);
      int32_t mixed = static_cast<int32_t>(d) + static_cast<int32_t>(static_cast<float>(s) * scale);
      if (mixed > 32767) mixed = 32767;
      if (mixed < -32768) mixed = -32768;
      const int16_t out = static_cast<int16_t>(mixed);
      std::memcpy(dst + i * 2u, &out, 2u);
    }
  }
}

const char* SDL_getenv(const char* name) {
  return name ? std::getenv(name) : nullptr;
}

int SDL_setenv(const char* name, const char* value, int overwrite) {
  if (!name || !value) return -1;
  return ::setenv(name, value, overwrite);
}

SDL_AudioDeviceID SDL_OpenAudioDevice(const char* device, int iscapture,
                                      const SDL_AudioSpec* desired, SDL_AudioSpec* obtained,
                                      int allowed_changes) {
  SDL_AudioSpec forward_spec{};
  const SDL_AudioSpec* send_spec = desired;
  if (desired && desired->callback) {
    forward_spec = *desired;
    forward_spec.callback = nullptr;
    forward_spec.userdata = nullptr;
    send_spec = &forward_spec;
  }
  const SDL_AudioDeviceID id =
      fexfn_pack_SDL_OpenAudioDevice(device, iscapture, send_spec, obtained, allowed_changes);
  if (id != 0 && desired && desired->callback) {
    const int freq = (obtained && obtained->freq > 0) ? obtained->freq : (desired->freq > 0 ? desired->freq : 44100);
    const int ch = (obtained && obtained->channels > 0) ? obtained->channels : (desired->channels > 0 ? desired->channels : 2);
    const int samples = (obtained && obtained->samples > 0) ? obtained->samples : (desired->samples > 0 ? desired->samples : 1024);
    const int bps = (desired->format == 0x8120u || desired->format == 0x8020u) ? 4 : 2;
    auto* pump = static_cast<GuestAudioPump*>(std::calloc(1, sizeof(GuestAudioPump)));
    if (pump) {
      pump->dev = id;
      pump->callback = desired->callback;
      pump->userdata = desired->userdata;
      pump->buf_bytes = samples * ch * bps;
      pump->sleep_us = (samples * 1000000) / (freq > 0 ? freq : 44100);
      if (pump->sleep_us < 1000) pump->sleep_us = 1000;
      pump->paused = 1;
      pump->stop = 0;
      MutexGuard lock(&g_audio_pump_mutex);
      auto* grown = static_cast<GuestAudioPump**>(
          std::realloc(g_audio_pumps, (g_audio_pump_count + 1) * sizeof(GuestAudioPump*)));
      if (grown) {
        g_audio_pumps = grown;
        g_audio_pumps[g_audio_pump_count++] = pump;
        if (pthread_create(&pump->thread, nullptr, &GuestAudioPumpEntry, pump) == 0) {
          pump->has_thread = true;
        }
      } else {
        std::free(pump);
      }
    }
  }
  return id;
}

void SDL_PauseAudioDevice(SDL_AudioDeviceID dev, int pause_on) {
  {
    MutexGuard lock(&g_audio_pump_mutex);
    for (size_t i = 0; i < g_audio_pump_count; ++i) {
      if (g_audio_pumps[i] && g_audio_pumps[i]->dev == dev) {
        g_audio_pumps[i]->paused = pause_on ? 1 : 0;
        break;
      }
    }
  }
  fexfn_pack_SDL_PauseAudioDevice(dev, pause_on);
}

void SDL_CloseAudioDevice(SDL_AudioDeviceID dev) {
  GuestAudioPump* pump = nullptr;
  {
    MutexGuard lock(&g_audio_pump_mutex);
    for (size_t i = 0; i < g_audio_pump_count; ++i) {
      if (g_audio_pumps[i] && g_audio_pumps[i]->dev == dev) {
        pump = g_audio_pumps[i];
        pump->stop = 1;
        g_audio_pumps[i] = g_audio_pumps[g_audio_pump_count - 1];
        --g_audio_pump_count;
        break;
      }
    }
  }
  if (pump) {
    if (pump->has_thread) {
      (void)pthread_join(pump->thread, nullptr);
    }
    std::free(pump);
  }
  fexfn_pack_SDL_CloseAudioDevice(dev);
}

} // extern "C"
