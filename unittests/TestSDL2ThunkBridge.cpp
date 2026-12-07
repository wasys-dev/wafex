// SPDX-License-Identifier: MIT
#include "include/FEXWasm/AudioBridgeABI.h"
#include "ThunkLibs/libSDL2/DisplayBridgeHooks.h"
#include "ThunkLibs/libSDL2/SDL2BridgeRuntime.h"
#include "ThunkLibs/libSDL2/SDL2ThinABI.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

namespace {

struct PresentRecord {
  int32_t handle = 0;
  uint32_t x = 0;
  uint32_t y = 0;
  uint32_t w = 0;
  uint32_t h = 0;
  uint32_t flags = 0;
  uint64_t checksum = 0;
};

struct MockDisplayState {
  int32_t next_handle = 10;
  int create_calls = 0;
  int destroy_calls = 0;
  int32_t last_destroyed_handle = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t format = 0;
  uint32_t stride_bytes = 0;
  const uint32_t* shm_pixels = nullptr;
  std::vector<PresentRecord> presents;
  std::vector<FexDispEvent> pending_events;
};

uint64_t ComputeBufferChecksum(const uint32_t* pixels, uint32_t width, uint32_t height) {
  uint64_t hash = 14695981039346656037ull;
  const size_t count = static_cast<size_t>(width) * static_cast<size_t>(height);
  for (size_t i = 0; i < count; ++i) {
    hash ^= static_cast<uint64_t>(pixels[i]);
    hash *= 1099511628211ull;
  }
  return hash;
}

int32_t MockCreate(uint32_t width, uint32_t height, uint32_t format,
                   uint64_t shm_guest_ptr, uint32_t stride_bytes, void* userdata) {
  auto* st = static_cast<MockDisplayState*>(userdata);
  ++st->create_calls;
  st->width = width;
  st->height = height;
  st->format = format;
  st->stride_bytes = stride_bytes;
  st->shm_pixels = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(shm_guest_ptr));
  return st->next_handle++;
}

int32_t MockDestroy(int32_t handle, void* userdata) {
  auto* st = static_cast<MockDisplayState*>(userdata);
  ++st->destroy_calls;
  st->last_destroyed_handle = handle;
  return 0;
}

int32_t MockPresent(int32_t handle, uint32_t x, uint32_t y,
                    uint32_t w, uint32_t h, uint32_t flags, void* userdata) {
  auto* st = static_cast<MockDisplayState*>(userdata);
  PresentRecord rec{};
  rec.handle = handle;
  rec.x = x;
  rec.y = y;
  rec.w = w;
  rec.h = h;
  rec.flags = flags;
  rec.checksum = st->shm_pixels ? ComputeBufferChecksum(st->shm_pixels, st->width, st->height) : 0;
  st->presents.push_back(rec);
  return 0;
}

int32_t MockPollEvents(int32_t handle, uint64_t ring_ptr, uint32_t max_events, void* userdata) {
  (void)handle;
  auto* st = static_cast<MockDisplayState*>(userdata);
  auto* ring = reinterpret_cast<FexDispEventRing*>(static_cast<uintptr_t>(ring_ptr));
  if (!ring || st->pending_events.empty()) {
    return 0;
  }
  const uint32_t count = static_cast<uint32_t>(
      std::min<size_t>({st->pending_events.size(), max_events, FEX_DISP_EVENT_RING_CAPACITY}));
  ring->head = 0;
  ring->tail = count;
  ring->capacity = FEX_DISP_EVENT_RING_CAPACITY;
  for (uint32_t i = 0; i < count; ++i) {
    ring->events[i] = st->pending_events[i];
  }
  st->pending_events.erase(st->pending_events.begin(), st->pending_events.begin() + count);
  return static_cast<int32_t>(count);
}

void TestPixelBufferAndRenderPipeline() {
  fex::sdl2::ResetBridgeStateForTesting();
  MockDisplayState mock{};
  FexDispHostDispatch dispatch{
      .surface_create = &MockCreate,
      .surface_destroy = &MockDestroy,
      .surface_present = &MockPresent,
      .poll_events = &MockPollEvents,
      .userdata = &mock,
  };
  fex_disp_set_host_dispatch(&dispatch);

  assert(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER | SDL_INIT_EVENTS) == 0);
  assert(SDL_CreateWindow("bad", 0, 0, 0, 10, 0) == nullptr);
  assert(std::strlen(SDL_GetError()) > 0);

  SDL_Window* win = SDL_CreateWindow("demo", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                     16, 12, SDL_WINDOW_SHOWN);
  assert(win != nullptr);
  assert(mock.create_calls == 1);
  assert(mock.width == 16 && mock.height == 12);
  assert(mock.format == FEX_DISP_FORMAT_ARGB8888);
  assert(mock.stride_bytes == 64);

  SDL_Surface* surf = SDL_GetWindowSurface(win);
  assert(surf != nullptr && surf->w == 16 && surf->h == 12 && surf->pitch == 64 && surf->pixels);
  static_cast<uint32_t*>(surf->pixels)[0] = 0xFF112233u;
  assert(SDL_UpdateWindowSurface(win) == 0);
  assert(mock.presents.size() == 1);
  assert(mock.presents[0].w == 16 && mock.presents[0].h == 12);

  const SDL_Rect rects[2] = {{-2, -1, 6, 4}, {10, 8, 10, 10}};
  assert(SDL_UpdateWindowSurfaceRects(win, rects, 2) == 0);
  assert(mock.presents.size() == 3);
  assert(mock.presents[1].x == 0 && mock.presents[1].y == 0 &&
         mock.presents[1].w == 4 && mock.presents[1].h == 3);
  assert(mock.presents[2].x == 10 && mock.presents[2].y == 8 &&
         mock.presents[2].w == 6 && mock.presents[2].h == 4);

  SDL_Renderer* ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
  assert(ren != nullptr);
  assert(SDL_SetRenderDrawColor(ren, 0x10, 0x20, 0x30, 0xFF) == 0);
  assert(SDL_RenderClear(ren) == 0);

  SDL_Texture* tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, 4, 4);
  assert(tex != nullptr);
  uint32_t tex_pixels[16];
  for (uint32_t i = 0; i < 16; ++i) {
    tex_pixels[i] = 0xFF000000u | ((i * 17u) << 16) | ((i * 9u) << 8) | (i * 5u);
  }
  assert(SDL_UpdateTexture(tex, nullptr, tex_pixels, 16) == 0);

  const SDL_Rect dst{4, 3, 4, 4};
  assert(SDL_RenderCopy(ren, tex, nullptr, &dst) == 0);
  SDL_RenderPresent(ren);

  assert(mock.presents.size() == 4);
  assert(mock.presents[3].flags == 1u);
  assert(mock.presents[3].x == 0 && mock.presents[3].y == 0 &&
         mock.presents[3].w == 16 && mock.presents[3].h == 12);

  std::vector<uint32_t> expected(16 * 12, 0xFF102030u);
  for (int y = 0; y < 4; ++y) {
    for (int x = 0; x < 4; ++x) {
      expected[static_cast<size_t>(3 + y) * 16 + static_cast<size_t>(4 + x)] =
          tex_pixels[y * 4 + x];
    }
  }
  const uint64_t expected_hash = ComputeBufferChecksum(expected.data(), 16, 12);
  assert(mock.presents[3].checksum == expected_hash);

  // Verify partial dirty rect on subsequent RenderCopy without RenderClear.
  uint32_t patch[4] = {0xFFAABBCCu, 0xFFDDEEFFu, 0xFF010203u, 0xFF040506u};
  const SDL_Rect tex_sub{1, 1, 2, 2};
  assert(SDL_UpdateTexture(tex, &tex_sub, patch, 8) == 0);
  const SDL_Rect dst_sub{2, 2, 2, 2};
  assert(SDL_RenderCopy(ren, tex, &tex_sub, &dst_sub) == 0);
  SDL_RenderPresent(ren);
  assert(mock.presents.size() == 5);
  assert(mock.presents[4].x == 2 && mock.presents[4].y == 2 &&
         mock.presents[4].w == 2 && mock.presents[4].h == 2);

  SDL_DestroyTexture(tex);
  SDL_DestroyRenderer(ren);
  const int32_t win_handle = fex::sdl2::GetWindowSurfaceHandle(win);
  SDL_DestroyWindow(win);
  assert(mock.destroy_calls == 1);
  assert(mock.last_destroyed_handle == win_handle);
  SDL_Quit();
}

void TestEventQueueAndTimers() {
  fex::sdl2::ResetBridgeStateForTesting();
  MockDisplayState mock{};
  FexDispHostDispatch dispatch{
      .surface_create = &MockCreate,
      .surface_destroy = &MockDestroy,
      .surface_present = &MockPresent,
      .poll_events = &MockPollEvents,
      .userdata = &mock,
  };
  fex_disp_set_host_dispatch(&dispatch);

  assert(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_TIMER) == 0);
  SDL_Window* win = SDL_CreateWindow("events", 0, 0, 8, 8, SDL_WINDOW_SHOWN);
  assert(win != nullptr);

  mock.pending_events = {
      {FEX_DISP_EVENT_KEY_DOWN, 100, 'a', 0x01, 0, 0, 0, 0},
      {FEX_DISP_EVENT_MOUSE_MOTION, 101, 0, 1, 50, 60, 5, -3},
      {FEX_DISP_EVENT_MOUSE_BUTTON_DOWN, 102, 1, 0, 50, 60, 0, 0},
      {FEX_DISP_EVENT_MOUSE_WHEEL, 103, 0, 0, 50, 60, 0, 2},
      {FEX_DISP_EVENT_QUIT, 104, 0, 0, 0, 0, 0, 0},
  };

  SDL_Event ev{};
  assert(SDL_PollEvent(&ev) == 1 && ev.type == SDL_KEYDOWN && ev.key.keysym.sym == 'a');
  assert(SDL_PollEvent(&ev) == 1 && ev.type == SDL_MOUSEMOTION && ev.motion.x == 50 &&
         ev.motion.y == 60 && ev.motion.xrel == 5 && ev.motion.yrel == -3);
  assert(SDL_PollEvent(&ev) == 1 && ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == 1 &&
         ev.button.state == SDL_PRESSED);
  assert(SDL_PollEvent(&ev) == 1 && ev.type == SDL_MOUSEWHEEL && ev.wheel.y == 2);
  assert(SDL_PollEvent(&ev) == 1 && ev.type == SDL_QUIT);
  assert(SDL_PollEvent(&ev) == 0);

  const uint64_t t0 = SDL_GetTicks64();
  const uint32_t t32 = SDL_GetTicks();
  assert(t32 >= static_cast<uint32_t>(t0 & 0xFFFFFFFFull));
  SDL_Delay(5);
  const uint64_t t1 = SDL_GetTicks64();
  assert(t1 >= t0 + 1);

  SDL_DestroyWindow(win);
  SDL_Quit();
}

void TestSDLGLContextLifecycle() {
  fex::sdl2::ResetBridgeStateForTesting();
  MockDisplayState mock{};
  FexDispHostDispatch dispatch{
      .surface_create = &MockCreate,
      .surface_destroy = &MockDestroy,
      .surface_present = &MockPresent,
      .poll_events = &MockPollEvents,
      .userdata = &mock,
  };
  fex_disp_set_host_dispatch(&dispatch);

  assert(SDL_Init(SDL_INIT_VIDEO) == 0);
  assert(SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3) == 0);
  assert(SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0) == 0);
  assert(SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1) == 0);

  SDL_Window* win = SDL_CreateWindow("gl-win", 0, 0, 32, 24, SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN);
  assert(win != nullptr);

  SDL_GLContext ctx = SDL_GL_CreateContext(win);
  assert(ctx != nullptr);
  assert(SDL_GL_MakeCurrent(win, ctx) == 0);
  assert(SDL_GL_SetSwapInterval(1) == 0);
  SDL_GL_SwapWindow(win);
  assert(SDL_GL_MakeCurrent(win, nullptr) == 0);
  SDL_GL_DeleteContext(ctx);

  SDL_DestroyWindow(win);
  SDL_Quit();
}

void TestSharedInputRingClickAndKeyTranslation() {
  fex::sdl2::ResetBridgeStateForTesting();
  MockDisplayState mock{};
  FexDispHostDispatch dispatch{
      .surface_create = &MockCreate,
      .surface_destroy = &MockDestroy,
      .surface_present = &MockPresent,
      .poll_events = &MockPollEvents,
      .userdata = &mock,
  };
  fex_disp_set_host_dispatch(&dispatch);

  assert(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_TIMER) == 0);
  SDL_Window* win = SDL_CreateWindow("input-test", 0, 0, 128, 128, SDL_WINDOW_SHOWN);
  assert(win != nullptr);

  mock.pending_events = {
      {FEX_DISP_EVENT_MOUSE_BUTTON_DOWN, 200, 1, 0, 48, 64, 0, 0},
      {FEX_DISP_EVENT_KEY_DOWN, 210, 'K', 0x02, 0, 0, 0, 0},
  };

  SDL_Event ev{};
  assert(SDL_PollEvent(&ev) == 1);
  assert(ev.type == 0x401u && ev.type == SDL_MOUSEBUTTONDOWN);
  assert(ev.button.button == 1 && ev.button.x == 48 && ev.button.y == 64);

  assert(SDL_PollEvent(&ev) == 1);
  assert(ev.type == 0x300u && ev.type == SDL_KEYDOWN);
  assert(ev.key.keysym.scancode == 'K' && ev.key.keysym.sym == 'K');
  assert(SDL_PollEvent(&ev) == 0);

  SDL_Delay(5);
  SDL_DestroyWindow(win);
  SDL_Quit();
}

void TestPhase1ExpandedAPIs() {
  fex::sdl2::ResetBridgeStateForTesting();
  MockDisplayState mock{};
  FexDispHostDispatch dispatch{
      .surface_create = &MockCreate,
      .surface_destroy = &MockDestroy,
      .surface_present = &MockPresent,
      .poll_events = &MockPollEvents,
      .userdata = &mock,
  };
  fex_disp_set_host_dispatch(&dispatch);

  assert(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) == 0);
  SDL_Window* win = SDL_CreateWindow("phase1", 0, 0, 16, 12, SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN);
  assert(win != nullptr);

  int w = 0, h = 0;
  SDL_GetWindowSize(win, &w, &h);
  assert(w == 16 && h == 12);
  SDL_SetWindowTitle(win, "phase1-renamed");

  SDL_Renderer* ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
  assert(ren != nullptr);
  assert(SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND) == 0);
  SDL_Texture* tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, 2, 2);
  assert(tex != nullptr);
  const uint32_t tex_px[4] = {0xFF112233u, 0xFF445566u, 0xFF778899u, 0xFFAABBCCu};
  assert(SDL_UpdateTexture(tex, nullptr, tex_px, 8) == 0);
  const SDL_Rect dst{0, 0, 4, 4};
  assert(SDL_RenderCopyEx(ren, tex, nullptr, &dst, 0.0, nullptr, SDL_FLIP_HORIZONTAL) == 0);
  SDL_RenderPresent(ren);

  mock.pending_events = {{FEX_DISP_EVENT_KEY_DOWN, 10, 42, 0, 0, 0, 0, 0}};
  SDL_Event ev{};
  assert(SDL_PollEvent(&ev) == 1);
  int numkeys = 0;
  const uint8_t* keys = SDL_GetKeyboardState(&numkeys);
  assert(keys != nullptr && numkeys == 512 && keys[42] == 1);

  assert(SDL_Vulkan_LoadLibrary(nullptr) == 0);
  unsigned int ext_count = 0;
  assert(SDL_Vulkan_GetInstanceExtensions(win, &ext_count, nullptr) == 1 && ext_count == 2);
  const char* exts[2] = {};
  assert(SDL_Vulkan_GetInstanceExtensions(win, &ext_count, exts) == 1 && ext_count == 2);
  assert(std::strcmp(exts[0], "VK_KHR_surface") == 0);
  uint64_t vk_surf = 0;
  assert(SDL_Vulkan_CreateSurface(win, nullptr, &vk_surf) == 1 && vk_surf != 0);
  int dw = 0, dh = 0;
  SDL_Vulkan_GetDrawableSize(win, &dw, &dh);
  assert(dw == 16 && dh == 12);

  SDL_DestroyTexture(tex);
  SDL_DestroyRenderer(ren);
  SDL_DestroyWindow(win);
  SDL_Quit();
}

void TestPhase2RealAppAndAudioAPIs() {
  fex::sdl2::ResetBridgeStateForTesting();
  MockDisplayState mock{};
  FexDispHostDispatch dispatch{
      .surface_create = &MockCreate,
      .surface_destroy = &MockDestroy,
      .surface_present = &MockPresent,
      .poll_events = &MockPollEvents,
      .userdata = &mock,
  };
  fex_disp_set_host_dispatch(&dispatch);

  assert(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_TIMER | SDL_INIT_EVENTS) == 0);
  assert(SDL_CreateWindow("err", 0, 0, 0, 10, 0) == nullptr);
  assert(std::strlen(SDL_GetError()) > 0);
  SDL_ClearError();
  assert(std::strlen(SDL_GetError()) == 0);

  assert(SDL_SetHint("SDL_RENDER_SCALE_QUALITY", "linear") == 1);
  assert(std::strcmp(SDL_GetHint("SDL_RENDER_SCALE_QUALITY"), "linear") == 0);
  assert(SDL_GetHint("NON_EXISTENT_HINT") == nullptr);

  assert(SDL_GetPerformanceFrequency() == 1000000000ull);
  const uint64_t p0 = SDL_GetPerformanceCounter();
  assert(p0 > 0);

  SDL_Window* win = SDL_CreateWindow("phase2", 0, 0, 16, 16, SDL_WINDOW_SHOWN);
  assert(win != nullptr);
  SDL_SetWindowSize(win, 24, 20);
  int w = 0, h = 0;
  SDL_GetWindowSize(win, &w, &h);
  assert(w == 24 && h == 20);
  assert(mock.width == 24 && mock.height == 20);

  SDL_Renderer* ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
  assert(ren != nullptr);
  assert(SDL_RenderSetLogicalSize(ren, 24, 20) == 0);
  assert(SDL_SetRenderDrawColor(ren, 0xAA, 0xBB, 0xCC, 0xFF) == 0);
  assert(SDL_RenderClear(ren) == 0);
  assert(SDL_SetRenderDrawColor(ren, 0xFF, 0x00, 0x00, 0xFF) == 0);
  assert(SDL_RenderDrawPoint(ren, 2, 3) == 0);
  assert(SDL_RenderDrawLine(ren, 0, 0, 4, 4) == 0);
  const SDL_Rect r{6, 6, 4, 4};
  assert(SDL_RenderDrawRect(ren, &r) == 0);
  SDL_RenderPresent(ren);

  int pw = 0, ph = 0, pitch = 0;
  uint32_t* wpx = fex::sdl2::GetWindowPixels(win, &pw, &ph, &pitch);
  assert(wpx != nullptr && pw == 24 && ph == 20);
  assert(wpx[3 * 24 + 2] == 0xFFFF0000u);
  assert(wpx[4 * 24 + 4] == 0xFFFF0000u);
  assert(wpx[6 * 24 + 6] == 0xFFFF0000u);

  SDL_Surface* surf = SDL_CreateRGBSurface(0, 4, 4, 32, 0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0xFF000000u);
  assert(surf != nullptr && surf->w == 4 && surf->h == 4 && surf->pixels != nullptr);
  static_cast<uint32_t*>(surf->pixels)[0] = 0xFF123456u;
  SDL_Texture* tex = SDL_CreateTextureFromSurface(ren, surf);
  assert(tex != nullptr);
  SDL_FreeSurface(surf);

  uint32_t tfmt = 0;
  int tacc = -1, tw = 0, th = 0;
  assert(SDL_QueryTexture(tex, &tfmt, &tacc, &tw, &th) == 0);
  assert(tw == 4 && th == 4);
  assert(SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND) == 0);
  assert(SDL_SetTextureAlphaMod(tex, 128) == 0);
  assert(SDL_SetTextureColorMod(tex, 200, 210, 220) == 0);

  void* locked_px = nullptr;
  int locked_pitch = 0;
  assert(SDL_LockTexture(tex, nullptr, &locked_px, &locked_pitch) == 0);
  assert(locked_px != nullptr && locked_pitch == 16);
  SDL_UnlockTexture(tex);

  mock.pending_events = {
      {FEX_DISP_EVENT_MOUSE_BUTTON_DOWN, 300, 1, 0, 11, 13, 0, 0},
  };
  SDL_Event ev{};
  assert(SDL_PollEvent(&ev) == 1);
  int mx = 0, my = 0;
  const uint32_t buttons = SDL_GetMouseState(&mx, &my);
  assert((buttons & 1u) != 0 && mx == 11 && my == 13);

  assert(SDL_ShowCursor(0) == 0);
  assert(SDL_ShowCursor(-1) == 0);
  assert(SDL_ShowCursor(1) == 1);
  assert(SDL_SetRelativeMouseMode(1) == 0);
  SDL_StartTextInput();
  SDL_StopTextInput();

  SDL_AudioSpec desired{}, obtained{};
  desired.freq = 48000;
  desired.format = 0x8010;
  desired.channels = 2;
  desired.samples = 512;
  const SDL_AudioDeviceID adev = SDL_OpenAudioDevice(nullptr, 0, &desired, &obtained, 0);
  assert(adev >= 2 && obtained.freq == 48000 && obtained.channels == 2);
  SDL_PauseAudioDevice(adev, 0);
  uint8_t pcm[256] = {};
  assert(SDL_QueueAudio(adev, pcm, sizeof(pcm)) == 0);
  assert(SDL_GetQueuedAudioSize(adev) == 256);
  SDL_ClearQueuedAudio(adev);
  assert(SDL_GetQueuedAudioSize(adev) == 0);
  SDL_CloseAudioDevice(adev);

  SDL_DestroyTexture(tex);
  SDL_DestroyRenderer(ren);
  SDL_DestroyWindow(win);
  SDL_Quit();
}

struct MockAudioState {
  int32_t next_handle = 100;
  int open_calls = 0;
  int notify_calls = 0;
  int pause_calls = 0;
  int close_calls = 0;
  uint32_t last_bytes_written = 0;
  uint32_t last_paused = 0;
  uint64_t ring_ptr = 0;
  uint32_t capacity = 0;
};

int32_t MockAudioOpen(uint32_t sample_rate, uint32_t channels, uint32_t format,
                      uint64_t ring_guest_ptr, uint32_t capacity_bytes, void* userdata) {
  (void)sample_rate;
  (void)channels;
  (void)format;
  auto* st = static_cast<MockAudioState*>(userdata);
  ++st->open_calls;
  st->ring_ptr = ring_guest_ptr;
  st->capacity = capacity_bytes;
  return st->next_handle++;
}

int32_t MockAudioNotify(int32_t handle, uint32_t bytes_written, void* userdata) {
  (void)handle;
  auto* st = static_cast<MockAudioState*>(userdata);
  ++st->notify_calls;
  st->last_bytes_written = bytes_written;
  return 0;
}

int32_t MockAudioPause(int32_t handle, uint32_t paused, void* userdata) {
  (void)handle;
  auto* st = static_cast<MockAudioState*>(userdata);
  ++st->pause_calls;
  st->last_paused = paused;
  return 0;
}

int32_t MockAudioClose(int32_t handle, void* userdata) {
  (void)handle;
  auto* st = static_cast<MockAudioState*>(userdata);
  ++st->close_calls;
  return 0;
}

void TestPhase3AudioRingYUVFillAndMix() {
  fex::sdl2::ResetBridgeStateForTesting();
  MockDisplayState mock{};
  FexDispHostDispatch disp_dispatch{
      .surface_create = &MockCreate,
      .surface_destroy = &MockDestroy,
      .surface_present = &MockPresent,
      .poll_events = &MockPollEvents,
      .userdata = &mock,
  };
  fex_disp_set_host_dispatch(&disp_dispatch);

  MockAudioState audio_mock{};
  FexAudioHostDispatch audio_dispatch{
      .stream_open = &MockAudioOpen,
      .stream_write_notify = &MockAudioNotify,
      .stream_pause = &MockAudioPause,
      .stream_close = &MockAudioClose,
      .userdata = &audio_mock,
  };
  fex_audio_set_host_dispatch(&audio_dispatch);

  assert(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) == 0);
  SDL_Window* win = SDL_CreateWindow("phase3", 0, 0, 16, 16, SDL_WINDOW_SHOWN);
  assert(win != nullptr);
  SDL_Renderer* ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
  assert(ren != nullptr);

  assert(SDL_SetRenderDrawColor(ren, 0x11, 0x22, 0x33, 0xFF) == 0);
  const SDL_Rect fill_r{2, 2, 4, 4};
  assert(SDL_RenderFillRect(ren, &fill_r) == 0);
  const SDL_Rect fill_rs[2] = {{8, 8, 2, 2}, {10, 10, 2, 2}};
  assert(SDL_SetRenderDrawColor(ren, 0x44, 0x55, 0x66, 0xFF) == 0);
  assert(SDL_RenderFillRects(ren, fill_rs, 2) == 0);
  SDL_RenderPresent(ren);

  int pw = 0, ph = 0, pitch = 0;
  uint32_t* wpx = fex::sdl2::GetWindowPixels(win, &pw, &ph, &pitch);
  assert(wpx[3 * 16 + 3] == 0xFF112233u);
  assert(wpx[8 * 16 + 8] == 0xFF445566u);
  assert(wpx[11 * 16 + 11] == 0xFF445566u);

  SDL_Texture* yuv_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, 4, 4);
  assert(yuv_tex != nullptr);
  uint8_t y_plane[16];
  uint8_t u_plane[4];
  uint8_t v_plane[4];
  std::memset(y_plane, 235, sizeof(y_plane));
  std::memset(u_plane, 128, sizeof(u_plane));
  std::memset(v_plane, 128, sizeof(v_plane));
  assert(SDL_UpdateYUVTexture(yuv_tex, nullptr, y_plane, 4, u_plane, 2, v_plane, 2) == 0);
  void* yuv_px = nullptr;
  int yuv_pitch = 0;
  assert(SDL_LockTexture(yuv_tex, nullptr, &yuv_px, &yuv_pitch) == 0);
  assert(static_cast<const uint32_t*>(yuv_px)[0] == 0xFFFFFFFFu);
  SDL_UnlockTexture(yuv_tex);

  // Audio ring + wraparound
  SDL_AudioSpec desired{}, obtained{};
  desired.freq = 48000;
  desired.format = 0x8010;
  desired.channels = 2;
  desired.samples = 512;
  const SDL_AudioDeviceID adev = SDL_OpenAudioDevice(nullptr, 0, &desired, &obtained, 0);
  assert(adev >= 2 && audio_mock.open_calls == 1 && audio_mock.capacity == 65536u);
  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(audio_mock.ring_ptr));
  assert(hdr != nullptr && hdr->capacity_bytes == 65536u && hdr->frame_bytes == 4u);
  assert(hdr->sample_rate == 48000u && hdr->channels == 2u && hdr->format == FEX_AUDIO_FORMAT_S16LE);

  SDL_PauseAudioDevice(adev, 0);
  assert(audio_mock.pause_calls == 1 && audio_mock.last_paused == 0u);

  std::vector<uint8_t> chunk1(60000, 0x11);
  assert(SDL_QueueAudio(adev, chunk1.data(), static_cast<uint32_t>(chunk1.size())) == 0);
  assert(hdr->write_pos == 60000u && audio_mock.notify_calls == 1);
  hdr->read_pos = 60000u; // simulate host consumer draining chunk1

  std::vector<uint8_t> chunk2(8000, 0x22);
  assert(SDL_QueueAudio(adev, chunk2.data(), static_cast<uint32_t>(chunk2.size())) == 0);
  assert(hdr->write_pos == 68000u && audio_mock.notify_calls == 2);
  const uint8_t* ring_data = reinterpret_cast<const uint8_t*>(hdr) + FEX_AUDIO_RING_HEADER_BYTES;
  assert(ring_data[60000] == 0x22 && ring_data[65535] == 0x22 && ring_data[0] == 0x22 &&
         ring_data[2463] == 0x22);

  SDL_CloseAudioDevice(adev);
  assert(audio_mock.close_calls == 1);

  // MixAudioFormat S16LE & F32LE clamp
  int16_t s16_dst[2] = {30000, -30000};
  const int16_t s16_src[2] = {10000, -10000};
  SDL_MixAudioFormat(reinterpret_cast<uint8_t*>(s16_dst),
                     reinterpret_cast<const uint8_t*>(s16_src), 0x8010u, sizeof(s16_dst), 128);
  assert(s16_dst[0] == 32767 && s16_dst[1] == -32768);

  float f32_dst[2] = {0.8f, -0.8f};
  const float f32_src[2] = {0.5f, -0.5f};
  SDL_MixAudioFormat(reinterpret_cast<uint8_t*>(f32_dst),
                     reinterpret_cast<const uint8_t*>(f32_src), 0x8120u, sizeof(f32_dst), 128);
  assert(f32_dst[0] == 1.0f && f32_dst[1] == -1.0f);

  SDL_DestroyTexture(yuv_tex);
  SDL_DestroyRenderer(ren);
  SDL_DestroyWindow(win);
  SDL_Quit();
}

void TestBoundsOverflowAndNullGuards() {
  assert(SDL_Init(0x20u) == 0);
  SDL_Window* win = SDL_CreateWindow("bounds", 0, 0, 16, 16, 0);
  assert(win != nullptr);
  SDL_Renderer* ren = SDL_CreateRenderer(win, -1, 0);
  assert(ren != nullptr);

  assert(SDL_CreateTexture(nullptr, SDL_PIXELFORMAT_ARGB8888, 0, 16, 16) == nullptr);
  assert(SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, 0, 0, 16) == nullptr);
  assert(SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, 0, 16, 0) == nullptr);
  assert(SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, 0, 0x20000000, 1) == nullptr);

  SDL_Texture* tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, 0, 8, 8);
  assert(tex != nullptr);
  uint32_t px[8 * 8] {};
  assert(SDL_UpdateTexture(nullptr, nullptr, px, 32) == -1);
  assert(SDL_UpdateTexture(tex, nullptr, nullptr, 32) == -1);
  assert(SDL_UpdateTexture(tex, nullptr, px, 0) == -1);
  assert(SDL_UpdateTexture(tex, nullptr, px, 4) == -1); // undersized pitch (< 8 * 4)
  void* locked_px = nullptr;
  int locked_pitch = 0;
  SDL_Rect oob_lock_x{8, 0, 1, 1};
  SDL_Rect oob_lock_y{0, 8, 1, 1};
  assert(SDL_LockTexture(tex, &oob_lock_x, &locked_px, &locked_pitch) == -1);
  assert(SDL_LockTexture(tex, &oob_lock_y, &locked_px, &locked_pitch) == -1);
  SDL_Rect bad_rect{0x7FFFFFFE, 0, 4, 4};
  assert(SDL_UpdateTexture(tex, &bad_rect, px, 32) == -1);
  SDL_Rect oob_src{0x7FFFFFF0, 0, 32, 4};
  assert(SDL_RenderCopy(ren, tex, &oob_src, nullptr) == -1);
  SDL_DestroyTexture(tex);

  SDL_Texture* yuv_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, 0, 8, 8);
  assert(yuv_tex != nullptr);
  uint8_t y_plane[64]{}, u_plane[16]{}, v_plane[16]{};
  assert(SDL_UpdateYUVTexture(yuv_tex, &oob_src, y_plane, 8, u_plane, 4, v_plane, 4) == -1);
  assert(SDL_UpdateYUVTexture(yuv_tex, nullptr, y_plane, 4, u_plane, 4, v_plane, 4) == -1);
  SDL_DestroyTexture(yuv_tex);

  assert(SDL_CreateRGBSurface(0, 0, 8, 32, 0, 0, 0, 0) == nullptr);
  assert(SDL_CreateRGBSurface(0, 0x20000000, 1, 32, 0, 0, 0, 0) == nullptr);
  assert(SDL_CreateTextureFromSurface(ren, nullptr) == nullptr);
  assert(SDL_QueueAudio(0x9999u, px, 16) == -1);
  assert(SDL_QueueAudio(0x9999u, nullptr, 16) == 0);
  assert(SDL_QueueAudio(0x9999u, px, 0) == 0);

  SDL_DestroyRenderer(ren);
  SDL_DestroyWindow(win);
  SDL_Quit();
}

void TestConcurrentAudioAndGLStateSafety() {
  fex_audio_set_host_dispatch(nullptr);
  assert(SDL_Init(0x20u) == 0);

  // Concurrent audio device open / queue / close across 4 threads.
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([t]() {
      SDL_AudioSpec desired{};
      desired.freq = 44100;
      desired.format = 0x8010u;
      desired.channels = 2;
      desired.samples = 256;
      SDL_AudioSpec obtained{};
      const SDL_AudioDeviceID dev = SDL_OpenAudioDevice(nullptr, 0, &desired, &obtained, 0);
      assert(dev != 0);
      uint8_t pcm[64]{};
      std::memset(pcm, t + 1, sizeof(pcm));
      assert(SDL_QueueAudio(dev, pcm, sizeof(pcm)) == 0);
      assert(SDL_GetQueuedAudioSize(dev) == sizeof(pcm));
      SDL_ClearQueuedAudio(dev);
      assert(SDL_GetQueuedAudioSize(dev) == 0);
      SDL_CloseAudioDevice(dev);
    });
  }
  for (auto& th : threads) {
    th.join();
  }

  // Concurrent SDL_GL_SetAttribute / SDL_GL_SetSwapInterval.
  std::vector<std::thread> gl_threads;
  for (int t = 0; t < 4; ++t) {
    gl_threads.emplace_back([t]() {
      for (int i = 0; i < 50; ++i) {
        assert(SDL_GL_SetAttribute(i % 16, t + i) == 0);
        assert(SDL_GL_SetSwapInterval((t + i) & 1) == 0);
      }
    });
  }
  for (auto& th : gl_threads) {
    th.join();
  }

  SDL_Quit();
}

void TestSurfaceOverflowAndRenderFillRectClip() {
  fex::sdl2::ResetBridgeStateForTesting();
  MockDisplayState mock{};
  FexDispHostDispatch dispatch{
      .surface_create = &MockCreate,
      .surface_destroy = &MockDestroy,
      .surface_present = &MockPresent,
      .poll_events = &MockPollEvents,
      .userdata = &mock,
  };
  fex_disp_set_host_dispatch(&dispatch);

  assert(SDL_CreateRGBSurface(0, 0x40000001, 2, 32, 0, 0, 0, 0) == nullptr);
  assert(SDL_CreateRGBSurface(0, 0, 4, 32, 0, 0, 0, 0) == nullptr);

  assert(SDL_Init(SDL_INIT_VIDEO) == 0);
  SDL_Window* win = SDL_CreateWindow("fill-clip", 0, 0, 8, 6, SDL_WINDOW_SHOWN);
  assert(win != nullptr);
  SDL_Renderer* ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
  assert(ren != nullptr);

  assert(SDL_SetRenderDrawColor(ren, 0x12, 0x34, 0x56, 0xFF) == 0);
  const SDL_Rect partial{-2, -1, 5, 4};
  assert(SDL_RenderFillRect(ren, &partial) == 0);
  SDL_RenderPresent(ren);
  assert(mock.presents.size() == 1u);
  assert(mock.shm_pixels != nullptr);
  assert(mock.shm_pixels[0] == 0xFF123456u);
  assert(mock.shm_pixels[2] == 0xFF123456u);
  assert(mock.shm_pixels[3] == 0xFF000000u);

  SDL_DestroyRenderer(ren);
  SDL_DestroyWindow(win);
  SDL_Quit();
}

} // namespace

int main() {
  TestPixelBufferAndRenderPipeline();
  TestEventQueueAndTimers();
  TestSDLGLContextLifecycle();
  TestSharedInputRingClickAndKeyTranslation();
  TestPhase1ExpandedAPIs();
  TestPhase2RealAppAndAudioAPIs();
  TestPhase3AudioRingYUVFillAndMix();
  TestBoundsOverflowAndNullGuards();
  TestConcurrentAudioAndGLStateSafety();
  TestSurfaceOverflowAndRenderFillRectClip();
  return 0;
}
