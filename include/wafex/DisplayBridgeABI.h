// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FEX_DISP_ABI_VERSION 1u
#define FEX_DISP_EVENT_RING_CAPACITY 64u
#define FEX_DISP_EVENT_RING_HEADER_BYTES 16u
#define FEX_DISP_EVENT_BYTES 32u

enum FexDispPixelFormat {
  FEX_DISP_FORMAT_ARGB8888 = 1,
  FEX_DISP_FORMAT_RGBA8888 = 2,
  FEX_DISP_FORMAT_ABGR8888 = 3,
};

enum FexDispPresentFlags {
  FEX_DISP_PRESENT_NONE = 0,
  FEX_DISP_PRESENT_VSYNC = 1u << 0,
  FEX_DISP_PRESENT_FULL = 1u << 1,
};

enum FexDispEventType {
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

enum FexDispEventModifiers {
  FEX_DISP_MOD_NONE = 0,
  FEX_DISP_MOD_SHIFT = 1u << 0,
  FEX_DISP_MOD_CTRL = 1u << 1,
  FEX_DISP_MOD_ALT = 1u << 2,
  FEX_DISP_MOD_META = 1u << 3,
};

typedef struct FEXDispPresentRect {
  uint32_t x;
  uint32_t y;
  uint32_t width;
  uint32_t height;
  uint32_t flags;
  uint32_t reserved;
} FEXDispPresentRect;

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

typedef struct FexDispEventRing {
  uint32_t head;
  uint32_t tail;
  uint32_t capacity;
  uint32_t reserved;
  FexDispEvent events[FEX_DISP_EVENT_RING_CAPACITY];
} FexDispEventRing;

#ifdef __cplusplus
#define FEX_DISP_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define FEX_DISP_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

FEX_DISP_STATIC_ASSERT(sizeof(FEXDispPresentRect) == 24, "FEXDispPresentRect must be 24 bytes");
FEX_DISP_STATIC_ASSERT(sizeof(FexDispEvent) == 32, "FexDispEvent must be 32 bytes");
FEX_DISP_STATIC_ASSERT(offsetof(FexDispEventRing, head) == 0, "head offset must be 0");
FEX_DISP_STATIC_ASSERT(offsetof(FexDispEventRing, tail) == 4, "tail offset must be 4");
FEX_DISP_STATIC_ASSERT(offsetof(FexDispEventRing, capacity) == 8, "capacity offset must be 8");
FEX_DISP_STATIC_ASSERT(offsetof(FexDispEventRing, events) == 16, "events must start at offset 16");
FEX_DISP_STATIC_ASSERT(sizeof(FexDispEventRing) == 16 + FEX_DISP_EVENT_RING_CAPACITY * 32,
                       "FexDispEventRing size mismatch");

#undef FEX_DISP_STATIC_ASSERT

static inline void fex_disp_event_ring_init(FexDispEventRing* ring, uint32_t capacity) {
  if (!ring) {
    return;
  }
  ring->head = 0u;
  ring->tail = 0u;
  ring->capacity = (capacity == 0u || capacity > FEX_DISP_EVENT_RING_CAPACITY)
                       ? FEX_DISP_EVENT_RING_CAPACITY
                       : capacity;
  ring->reserved = 0u;
}

static inline uint32_t fex_disp_event_ring_available(const FexDispEventRing* ring) {
  uint32_t cap;
  uint32_t head;
  uint32_t tail;
  uint32_t avail;
  if (!ring) {
    return 0u;
  }
  cap = __atomic_load_n(&ring->capacity, __ATOMIC_RELAXED);
  if (cap == 0u || cap > FEX_DISP_EVENT_RING_CAPACITY) {
    return 0u;
  }
  head = __atomic_load_n(&ring->head, __ATOMIC_RELAXED);
  tail = __atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE);
  avail = tail - head;
  return avail > cap ? cap : avail;
}

static inline int fex_disp_event_ring_push(FexDispEventRing* ring, const FexDispEvent* ev) {
  uint32_t cap;
  uint32_t head;
  uint32_t tail;
  uint32_t slot;
  if (!ring || !ev) {
    return 0;
  }
  cap = __atomic_load_n(&ring->capacity, __ATOMIC_RELAXED);
  if (cap == 0u || cap > FEX_DISP_EVENT_RING_CAPACITY) {
    return 0;
  }
  head = __atomic_load_n(&ring->head, __ATOMIC_ACQUIRE);
  tail = __atomic_load_n(&ring->tail, __ATOMIC_RELAXED);
  if ((tail - head) >= cap) {
    return 0;
  }
  slot = tail % cap;
  ring->events[slot] = *ev;
  __atomic_store_n(&ring->tail, tail + 1u, __ATOMIC_RELEASE);
  return 1;
}

static inline int fex_disp_event_ring_pop(FexDispEventRing* ring, FexDispEvent* out_ev) {
  uint32_t cap;
  uint32_t head;
  uint32_t tail;
  uint32_t slot;
  if (!ring || !out_ev) {
    return 0;
  }
  cap = __atomic_load_n(&ring->capacity, __ATOMIC_RELAXED);
  if (cap == 0u || cap > FEX_DISP_EVENT_RING_CAPACITY) {
    return 0;
  }
  head = __atomic_load_n(&ring->head, __ATOMIC_RELAXED);
  tail = __atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE);
  if (head == tail) {
    return 0;
  }
  slot = head % cap;
  *out_ev = ring->events[slot];
  __atomic_store_n(&ring->head, head + 1u, __ATOMIC_RELEASE);
  return 1;
}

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
