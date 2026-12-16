// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum FexDispPixelFormat : uint32_t {
  FEX_DISP_FORMAT_ARGB8888 = 1,
  FEX_DISP_FORMAT_RGBA8888 = 2,
  FEX_DISP_FORMAT_ABGR8888 = 3,
};

enum FexDispEventType : uint32_t {
  FEX_DISP_EVENT_NONE = 0,
  FEX_DISP_EVENT_QUIT = 1,
  FEX_DISP_EVENT_KEY_DOWN = 2,
  FEX_DISP_EVENT_KEY_UP = 3,
  FEX_DISP_EVENT_MOUSE_MOTION = 4,
  FEX_DISP_EVENT_MOUSE_BUTTON_DOWN = 5,
  FEX_DISP_EVENT_MOUSE_BUTTON_UP = 6,
  FEX_DISP_EVENT_MOUSE_WHEEL = 7,
  FEX_DISP_EVENT_WINDOW_RESIZE = 8,
};

typedef struct FexDispEvent {
  uint32_t type;
  uint32_t timestamp_ms;
  int32_t key_or_button;
  uint32_t modifiers;
  int32_t x;
  int32_t y;
  int32_t dx;
  int32_t dy;
} FexDispEvent;

#define FEX_DISP_EVENT_RING_CAPACITY 64u

typedef struct FexDispEventRing {
  uint32_t head;
  uint32_t tail;
  uint32_t capacity;
  uint32_t reserved;
  FexDispEvent events[FEX_DISP_EVENT_RING_CAPACITY];
} FexDispEventRing;

#if defined(__wasm__)
#ifndef WAFEX_DISPLAY_IMPORT_MODULE
#define WAFEX_DISPLAY_IMPORT_MODULE "wasm_display_v1"
#endif

__attribute__((import_module(WAFEX_DISPLAY_IMPORT_MODULE), import_name("surface_create")))
int32_t fex_disp_surface_create(uint32_t width, uint32_t height, uint32_t format,
                                uint64_t shm_guest_ptr, uint32_t stride_bytes);

__attribute__((import_module(WAFEX_DISPLAY_IMPORT_MODULE), import_name("surface_destroy")))
int32_t fex_disp_surface_destroy(int32_t handle);

__attribute__((import_module(WAFEX_DISPLAY_IMPORT_MODULE), import_name("surface_present")))
int32_t fex_disp_surface_present(int32_t handle, uint32_t x, uint32_t y,
                                 uint32_t w, uint32_t h, uint32_t flags);

__attribute__((import_module(WAFEX_DISPLAY_IMPORT_MODULE), import_name("poll_events")))
int32_t fex_disp_poll_events(int32_t handle, uint64_t ring_ptr, uint32_t max_events);

__attribute__((import_module(WAFEX_DISPLAY_IMPORT_MODULE), import_name("clipboard_set")))
int32_t fex_disp_clipboard_set(uint64_t utf8_ptr, uint32_t utf8_len);

__attribute__((import_module(WAFEX_DISPLAY_IMPORT_MODULE), import_name("clipboard_get")))
int32_t fex_disp_clipboard_get(uint64_t out_ptr, uint32_t out_cap);
#else
typedef struct FexDispHostDispatch {
  int32_t (*surface_create)(uint32_t width, uint32_t height, uint32_t format,
                            uint64_t shm_guest_ptr, uint32_t stride_bytes, void* userdata);
  int32_t (*surface_destroy)(int32_t handle, void* userdata);
  int32_t (*surface_present)(int32_t handle, uint32_t x, uint32_t y,
                             uint32_t w, uint32_t h, uint32_t flags, void* userdata);
  int32_t (*poll_events)(int32_t handle, uint64_t ring_ptr, uint32_t max_events, void* userdata);
  int32_t (*clipboard_set)(uint64_t utf8_ptr, uint32_t utf8_len, void* userdata);
  int32_t (*clipboard_get)(uint64_t out_ptr, uint32_t out_cap, void* userdata);
  void* userdata;
} FexDispHostDispatch;

void fex_disp_set_host_dispatch(const FexDispHostDispatch* dispatch);

int32_t fex_disp_surface_create(uint32_t width, uint32_t height, uint32_t format,
                                uint64_t shm_guest_ptr, uint32_t stride_bytes);
int32_t fex_disp_surface_destroy(int32_t handle);
int32_t fex_disp_surface_present(int32_t handle, uint32_t x, uint32_t y,
                                 uint32_t w, uint32_t h, uint32_t flags);
int32_t fex_disp_poll_events(int32_t handle, uint64_t ring_ptr, uint32_t max_events);
int32_t fex_disp_clipboard_set(uint64_t utf8_ptr, uint32_t utf8_len);
int32_t fex_disp_clipboard_get(uint64_t out_ptr, uint32_t out_cap);
#endif

#ifdef __cplusplus
}
#endif
