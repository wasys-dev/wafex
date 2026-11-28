// SPDX-License-Identifier: MIT
#include <stdint.h>
#include <stdio.h>

#include "SDL2ThinABI.h"

typedef int GLint;
typedef int GLsizei;
typedef unsigned int GLbitfield;
typedef float GLfloat;
#define GL_COLOR_BUFFER_BIT 0x00004000u

void glViewport(GLint x, GLint y, GLsizei width, GLsizei height);
void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
void glClear(GLbitfield mask);
void glFinish(void);

typedef int32_t VkResult;
typedef uint32_t VkFlags;
typedef struct VkInstance_T* VkInstance;
#define VK_SUCCESS 0
#define VK_MAKE_API_VERSION(variant, major, minor, patch) \
  ((((uint32_t)(variant)) << 29) | (((uint32_t)(major)) << 22) | (((uint32_t)(minor)) << 12) | ((uint32_t)(patch)))

typedef struct VkApplicationInfo {
  uint32_t sType;
  const void* pNext;
  const char* pApplicationName;
  uint32_t applicationVersion;
  const char* pEngineName;
  uint32_t engineVersion;
  uint32_t apiVersion;
} VkApplicationInfo;

typedef struct VkInstanceCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  const VkApplicationInfo* pApplicationInfo;
  uint32_t enabledLayerCount;
  const char* const* ppEnabledLayerNames;
  uint32_t enabledExtensionCount;
  const char* const* ppEnabledExtensionNames;
} VkInstanceCreateInfo;

VkResult vkCreateInstance(const VkInstanceCreateInfo* pCreateInfo,
                          const void* pAllocator,
                          VkInstance* pInstance);
void vkDestroyInstance(VkInstance instance, const void* pAllocator);

int main(void) {
  if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_TIMER) != 0) {
    fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
    return 1;
  }

  SDL_Window* win =
      SDL_CreateWindow("FEX Phase2 Thunk Smoke", 0, 0, 64, 64, SDL_WINDOW_SHOWN);
  if (!win) {
    fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
    return 2;
  }

  SDL_Surface* surf = SDL_GetWindowSurface(win);
  if (!surf || !surf->pixels || surf->w != 64 || surf->h != 64) {
    fprintf(stderr, "SDL_GetWindowSurface failed\n");
    return 3;
  }

  uint32_t* px = (uint32_t*)surf->pixels;
  for (int y = 0; y < surf->h; ++y) {
    for (int x = 0; x < surf->w; ++x) {
      uint32_t r = (uint32_t)(x * 4);
      uint32_t g = (uint32_t)(y * 4);
      uint32_t b = 0x80u;
      px[y * (surf->pitch / 4) + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
    }
  }
  if (SDL_UpdateWindowSurface(win) != 0) {
    fprintf(stderr, "SDL_UpdateWindowSurface failed: %s\n", SDL_GetError());
    return 4;
  }

  glViewport(0, 0, 64, 64);
  glClearColor(0.2f, 0.4f, 0.6f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  glFinish();

  VkApplicationInfo app = {0, NULL, "fex-phase2-thunk", 1, "fex", 1,
                           VK_MAKE_API_VERSION(0, 1, 2, 0)};
  VkInstanceCreateInfo ici = {0, NULL, 0, &app, 0, NULL, 0, NULL};
  VkInstance inst = NULL;
  if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS || !inst) {
    fprintf(stderr, "vkCreateInstance failed\n");
    return 5;
  }
  vkDestroyInstance(inst, NULL);

  SDL_DestroyWindow(win);
  SDL_Quit();

  printf("SDL2_GL_VK_THUNK_OK sdl=1 gl=1 vk=1\n");
  printf("::vm-test::pass\n");
  fflush(stdout);
  return 0;
}
