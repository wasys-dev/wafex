// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SDL_INIT_TIMER 0x00000001u
#define SDL_INIT_AUDIO 0x00000010u
#define SDL_INIT_VIDEO 0x00000020u
#define SDL_INIT_JOYSTICK 0x00000200u
#define SDL_INIT_HAPTIC 0x00001000u
#define SDL_INIT_GAMECONTROLLER 0x00002000u
#define SDL_INIT_EVENTS 0x00004000u
#define SDL_INIT_EVERYTHING 0x0000F231u

#define SDL_WINDOWPOS_UNDEFINED_MASK 0x1FFF0000u
#define SDL_WINDOWPOS_UNDEFINED (0x1FFF0000u | 0u)
#define SDL_WINDOWPOS_CENTERED_MASK 0x2FFF0000u
#define SDL_WINDOWPOS_CENTERED (0x2FFF0000u | 0u)

#define SDL_WINDOW_FULLSCREEN 0x00000001u
#define SDL_WINDOW_OPENGL 0x00000002u
#define SDL_WINDOW_SHOWN 0x00000004u
#define SDL_WINDOW_HIDDEN 0x00000008u
#define SDL_WINDOW_BORDERLESS 0x00000010u
#define SDL_WINDOW_RESIZABLE 0x00000020u
#define SDL_WINDOW_MINIMIZED 0x00000040u
#define SDL_WINDOW_MAXIMIZED 0x00000080u
#define SDL_WINDOW_VULKAN 0x10000000u

#define SDL_RENDERER_SOFTWARE 0x00000001u
#define SDL_RENDERER_ACCELERATED 0x00000002u
#define SDL_RENDERER_PRESENTVSYNC 0x00000004u
#define SDL_RENDERER_TARGETTEXTURE 0x00000008u

#define SDL_TEXTUREACCESS_STATIC 0
#define SDL_TEXTUREACCESS_STREAMING 1
#define SDL_TEXTUREACCESS_TARGET 2

#define SDL_PIXELFORMAT_UNKNOWN 0u
#define SDL_PIXELFORMAT_RGB888 0x16161804u
#define SDL_PIXELFORMAT_ARGB8888 0x16362004u
#define SDL_PIXELFORMAT_RGBA8888 0x16462004u
#define SDL_PIXELFORMAT_ABGR8888 0x16762004u
#define SDL_PIXELFORMAT_BGRA8888 0x16862004u

#define SDL_RELEASED 0
#define SDL_PRESSED 1

typedef enum SDL_BlendMode {
  SDL_BLENDMODE_NONE = 0x00000000,
  SDL_BLENDMODE_BLEND = 0x00000001,
  SDL_BLENDMODE_ADD = 0x00000002,
  SDL_BLENDMODE_MOD = 0x00000004,
} SDL_BlendMode;

typedef enum SDL_RendererFlip {
  SDL_FLIP_NONE = 0x00000000,
  SDL_FLIP_HORIZONTAL = 0x00000001,
  SDL_FLIP_VERTICAL = 0x00000002,
} SDL_RendererFlip;

enum {
  SDL_FIRSTEVENT = 0,
  SDL_QUIT = 0x100,
  SDL_WINDOWEVENT = 0x200,
  SDL_KEYDOWN = 0x300,
  SDL_KEYUP = 0x301,
  SDL_MOUSEMOTION = 0x400,
  SDL_MOUSEBUTTONDOWN = 0x401,
  SDL_MOUSEBUTTONUP = 0x402,
  SDL_MOUSEWHEEL = 0x403,
  SDL_LASTEVENT = 0xFFFF
};

typedef struct SDL_Window SDL_Window;
typedef struct SDL_Renderer SDL_Renderer;
typedef struct SDL_Texture SDL_Texture;

typedef struct SDL_Point {
  int x;
  int y;
} SDL_Point;

typedef struct SDL_Rect {
  int x;
  int y;
  int w;
  int h;
} SDL_Rect;

typedef struct SDL_Color {
  uint8_t r;
  uint8_t g;
  uint8_t b;
  uint8_t a;
} SDL_Color;

typedef struct SDL_PixelFormat {
  uint32_t format;
  void* palette;
  uint8_t BitsPerPixel;
  uint8_t BytesPerPixel;
  uint8_t padding[2];
  uint32_t Rmask;
  uint32_t Gmask;
  uint32_t Bmask;
  uint32_t Amask;
} SDL_PixelFormat;

typedef struct SDL_Surface {
  uint32_t flags;
  SDL_PixelFormat* format;
  int w;
  int h;
  int pitch;
  void* pixels;
  void* userdata;
  int locked;
  void* list_blitmap;
  SDL_Rect clip_rect;
  void* map;
  int refcount;
} SDL_Surface;

typedef struct SDL_Keysym {
  int32_t scancode;
  int32_t sym;
  uint16_t mod;
  uint32_t unused;
} SDL_Keysym;

typedef struct SDL_CommonEvent {
  uint32_t type;
  uint32_t timestamp;
} SDL_CommonEvent;

typedef struct SDL_WindowEvent {
  uint32_t type;
  uint32_t timestamp;
  uint32_t windowID;
  uint8_t event;
  uint8_t padding1;
  uint8_t padding2;
  uint8_t padding3;
  int32_t data1;
  int32_t data2;
} SDL_WindowEvent;

typedef struct SDL_KeyboardEvent {
  uint32_t type;
  uint32_t timestamp;
  uint32_t windowID;
  uint8_t state;
  uint8_t repeat;
  uint8_t padding2;
  uint8_t padding3;
  SDL_Keysym keysym;
} SDL_KeyboardEvent;

typedef struct SDL_MouseMotionEvent {
  uint32_t type;
  uint32_t timestamp;
  uint32_t windowID;
  uint32_t which;
  uint32_t state;
  int32_t x;
  int32_t y;
  int32_t xrel;
  int32_t yrel;
} SDL_MouseMotionEvent;

typedef struct SDL_MouseButtonEvent {
  uint32_t type;
  uint32_t timestamp;
  uint32_t windowID;
  uint32_t which;
  uint8_t button;
  uint8_t state;
  uint8_t clicks;
  uint8_t padding1;
  int32_t x;
  int32_t y;
} SDL_MouseButtonEvent;

typedef struct SDL_MouseWheelEvent {
  uint32_t type;
  uint32_t timestamp;
  uint32_t windowID;
  uint32_t which;
  int32_t x;
  int32_t y;
  uint32_t direction;
  float preciseX;
  float preciseY;
  int32_t mouseX;
  int32_t mouseY;
} SDL_MouseWheelEvent;

typedef struct SDL_QuitEvent {
  uint32_t type;
  uint32_t timestamp;
} SDL_QuitEvent;

typedef union SDL_Event {
  uint32_t type;
  SDL_CommonEvent common;
  SDL_WindowEvent window;
  SDL_KeyboardEvent key;
  SDL_MouseMotionEvent motion;
  SDL_MouseButtonEvent button;
  SDL_MouseWheelEvent wheel;
  SDL_QuitEvent quit;
  uint8_t padding[56];
} SDL_Event;

int SDL_Init(uint32_t flags);
void SDL_Quit(void);
const char* SDL_GetError(void);
void SDL_ClearError(void);
int SDL_SetHint(const char* name, const char* value);
const char* SDL_GetHint(const char* name);

SDL_Window* SDL_CreateWindow(const char* title, int x, int y, int w, int h, uint32_t flags);
void SDL_DestroyWindow(SDL_Window* window);
void SDL_GetWindowSize(SDL_Window* window, int* w, int* h);
void SDL_SetWindowSize(SDL_Window* window, int w, int h);
void SDL_SetWindowTitle(SDL_Window* window, const char* title);
SDL_Surface* SDL_GetWindowSurface(SDL_Window* window);
int SDL_UpdateWindowSurface(SDL_Window* window);
int SDL_UpdateWindowSurfaceRects(SDL_Window* window, const SDL_Rect* rects, int numrects);

SDL_Surface* SDL_CreateRGBSurface(uint32_t flags, int width, int height, int depth,
                                  uint32_t Rmask, uint32_t Gmask, uint32_t Bmask, uint32_t Amask);
void SDL_FreeSurface(SDL_Surface* surface);

SDL_Renderer* SDL_CreateRenderer(SDL_Window* window, int index, uint32_t flags);
void SDL_DestroyRenderer(SDL_Renderer* renderer);
int SDL_RenderSetLogicalSize(SDL_Renderer* renderer, int w, int h);
int SDL_SetRenderDrawColor(SDL_Renderer* renderer, uint8_t r, uint8_t g, uint8_t b, uint8_t a);
int SDL_SetRenderDrawBlendMode(SDL_Renderer* renderer, SDL_BlendMode blendMode);
int SDL_RenderDrawPoint(SDL_Renderer* renderer, int x, int y);
int SDL_RenderDrawLine(SDL_Renderer* renderer, int x1, int y1, int x2, int y2);
int SDL_RenderDrawRect(SDL_Renderer* renderer, const SDL_Rect* rect);
int SDL_RenderFillRect(SDL_Renderer* renderer, const SDL_Rect* rect);
int SDL_RenderFillRects(SDL_Renderer* renderer, const SDL_Rect* rects, int count);
int SDL_UpdateYUVTexture(SDL_Texture* texture, const SDL_Rect* rect,
                         const uint8_t* Yplane, int Ypitch,
                         const uint8_t* Uplane, int Upitch,
                         const uint8_t* Vplane, int Vpitch);
SDL_Texture* SDL_CreateTexture(SDL_Renderer* renderer, uint32_t format, int access, int w, int h);
SDL_Texture* SDL_CreateTextureFromSurface(SDL_Renderer* renderer, SDL_Surface* surface);
void SDL_DestroyTexture(SDL_Texture* texture);
int SDL_SetTextureBlendMode(SDL_Texture* texture, SDL_BlendMode blendMode);
int SDL_SetTextureAlphaMod(SDL_Texture* texture, uint8_t alpha);
int SDL_SetTextureColorMod(SDL_Texture* texture, uint8_t r, uint8_t g, uint8_t b);
int SDL_QueryTexture(SDL_Texture* texture, uint32_t* format, int* access, int* w, int* h);
int SDL_LockTexture(SDL_Texture* texture, const SDL_Rect* rect, void** pixels, int* pitch);
void SDL_UnlockTexture(SDL_Texture* texture);
int SDL_UpdateTexture(SDL_Texture* texture, const SDL_Rect* rect, const void* pixels, int pitch);
int SDL_RenderClear(SDL_Renderer* renderer);
int SDL_RenderCopy(SDL_Renderer* renderer, SDL_Texture* texture, const SDL_Rect* srcrect, const SDL_Rect* dstrect);
int SDL_RenderCopyEx(SDL_Renderer* renderer, SDL_Texture* texture, const SDL_Rect* srcrect,
                     const SDL_Rect* dstrect, double angle, const SDL_Point* center,
                     SDL_RendererFlip flip);
void SDL_RenderPresent(SDL_Renderer* renderer);

int SDL_PollEvent(SDL_Event* event);
const uint8_t* SDL_GetKeyboardState(int* numkeys);
uint32_t SDL_GetMouseState(int* x, int* y);
int SDL_ShowCursor(int toggle);
int SDL_SetRelativeMouseMode(int enabled);
void SDL_StartTextInput(void);
void SDL_StopTextInput(void);
uint32_t SDL_GetTicks(void);
uint64_t SDL_GetTicks64(void);
uint64_t SDL_GetPerformanceCounter(void);
uint64_t SDL_GetPerformanceFrequency(void);
void SDL_Delay(uint32_t ms);

typedef uint32_t SDL_AudioDeviceID;
typedef struct SDL_AudioSpec {
  int freq;
  uint16_t format;
  uint8_t channels;
  uint8_t silence;
  uint16_t samples;
  uint16_t padding;
  uint32_t size;
  void (*callback)(void* userdata, uint8_t* stream, int len);
  void* userdata;
} SDL_AudioSpec;

SDL_AudioDeviceID SDL_OpenAudioDevice(const char* device, int iscapture,
                                      const SDL_AudioSpec* desired, SDL_AudioSpec* obtained,
                                      int allowed_changes);
void SDL_PauseAudioDevice(SDL_AudioDeviceID dev, int pause_on);
int SDL_QueueAudio(SDL_AudioDeviceID dev, const void* data, uint32_t len);
uint32_t SDL_GetQueuedAudioSize(SDL_AudioDeviceID dev);
void SDL_ClearQueuedAudio(SDL_AudioDeviceID dev);
void SDL_CloseAudioDevice(SDL_AudioDeviceID dev);
void SDL_MixAudioFormat(uint8_t* dst, const uint8_t* src, uint16_t format, uint32_t len, int volume);

typedef struct SDL_Thread SDL_Thread;
typedef int (*SDL_ThreadFunction)(void* data);
typedef struct SDL_mutex SDL_mutex;
typedef struct SDL_cond SDL_cond;

SDL_Thread* SDL_CreateThread(SDL_ThreadFunction fn, const char* name, void* data);
void SDL_WaitThread(SDL_Thread* thread, int* status);
SDL_mutex* SDL_CreateMutex(void);
void SDL_DestroyMutex(SDL_mutex* mutex);
int SDL_LockMutex(SDL_mutex* mutex);
int SDL_UnlockMutex(SDL_mutex* mutex);
SDL_cond* SDL_CreateCond(void);
void SDL_DestroyCond(SDL_cond* cond);
int SDL_CondSignal(SDL_cond* cond);
int SDL_CondWait(SDL_cond* cond, SDL_mutex* mutex);
int SDL_CondWaitTimeout(SDL_cond* cond, SDL_mutex* mutex, uint32_t ms);
const char* SDL_getenv(const char* name);
int SDL_setenv(const char* name, const char* value, int overwrite);

int SDL_Vulkan_LoadLibrary(const char* path);
int SDL_Vulkan_GetInstanceExtensions(SDL_Window* window, unsigned int* pCount, const char** pNames);
int SDL_Vulkan_CreateSurface(SDL_Window* window, void* instance, uint64_t* surface);
void SDL_Vulkan_GetDrawableSize(SDL_Window* window, int* w, int* h);

typedef void* SDL_GLContext;
typedef enum SDL_GLattr {
  SDL_GL_RED_SIZE = 0,
  SDL_GL_GREEN_SIZE = 1,
  SDL_GL_BLUE_SIZE = 2,
  SDL_GL_ALPHA_SIZE = 3,
  SDL_GL_BUFFER_SIZE = 4,
  SDL_GL_DOUBLEBUFFER = 5,
  SDL_GL_DEPTH_SIZE = 6,
  SDL_GL_STENCIL_SIZE = 7,
  SDL_GL_CONTEXT_MAJOR_VERSION = 17,
  SDL_GL_CONTEXT_MINOR_VERSION = 18,
  SDL_GL_CONTEXT_PROFILE_MASK = 21,
} SDL_GLattr;

SDL_GLContext SDL_GL_CreateContext(SDL_Window* window);
void SDL_GL_DeleteContext(SDL_GLContext context);
int SDL_GL_MakeCurrent(SDL_Window* window, SDL_GLContext context);
void SDL_GL_SwapWindow(SDL_Window* window);
int SDL_GL_SetAttribute(int attr, int value);
int SDL_GL_SetSwapInterval(int interval);

#ifdef __cplusplus
}
#endif
