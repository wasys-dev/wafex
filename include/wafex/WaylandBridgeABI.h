// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FEX_WL_ABI_VERSION 1u
#define FEX_WL_EVENT_RING_CAPACITY 64u

enum FexWlEventType {
  FEX_WL_EVENT_NONE = 0,
  FEX_WL_EVENT_CLOSE = 1,
  FEX_WL_EVENT_KEY = 2,
  FEX_WL_EVENT_POINTER_MOTION = 3,
  FEX_WL_EVENT_POINTER_BUTTON = 4,
  FEX_WL_EVENT_CONFIGURE = 5,
};

typedef struct FexWlEvent {
  uint32_t type;
  uint32_t timestamp_ms;
  int32_t surface_id;
  uint32_t key_or_button;
  uint32_t state;
  uint32_t serial;
  int32_t x;
  int32_t y;
} FexWlEvent;

typedef struct FexWlEventRing {
  uint32_t head;
  uint32_t tail;
  uint32_t capacity;
  uint32_t reserved;
  FexWlEvent events[FEX_WL_EVENT_RING_CAPACITY];
} FexWlEventRing;

#ifdef __cplusplus
#define FEX_WL_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define FEX_WL_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

FEX_WL_STATIC_ASSERT(sizeof(FexWlEvent) == 32, "FexWlEvent must be 32 bytes");
FEX_WL_STATIC_ASSERT(offsetof(FexWlEventRing, head) == 0, "head offset must be 0");
FEX_WL_STATIC_ASSERT(offsetof(FexWlEventRing, tail) == 4, "tail offset must be 4");
FEX_WL_STATIC_ASSERT(offsetof(FexWlEventRing, capacity) == 8, "capacity offset must be 8");
FEX_WL_STATIC_ASSERT(offsetof(FexWlEventRing, reserved) == 12, "reserved offset must be 12");
FEX_WL_STATIC_ASSERT(offsetof(FexWlEventRing, events) == 16, "events must start at offset 16");
FEX_WL_STATIC_ASSERT(sizeof(FexWlEventRing) == 16 + FEX_WL_EVENT_RING_CAPACITY * 32,
                     "FexWlEventRing size mismatch");

#undef FEX_WL_STATIC_ASSERT

#if defined(__wasm__)
#ifndef WAFEX_WAYLAND_IMPORT_MODULE
#define WAFEX_WAYLAND_IMPORT_MODULE "wasm_wayland_v1"
#endif

__attribute__((import_module(WAFEX_WAYLAND_IMPORT_MODULE), import_name("connect")))
int32_t fex_wl_connect(uint64_t name_ptr, uint32_t name_bytes);

__attribute__((import_module(WAFEX_WAYLAND_IMPORT_MODULE), import_name("disconnect")))
int32_t fex_wl_disconnect(int32_t display_handle);

__attribute__((import_module(WAFEX_WAYLAND_IMPORT_MODULE), import_name("flush")))
int32_t fex_wl_flush(int32_t display_handle);

__attribute__((import_module(WAFEX_WAYLAND_IMPORT_MODULE), import_name("roundtrip")))
int32_t fex_wl_roundtrip(int32_t display_handle);

__attribute__((import_module(WAFEX_WAYLAND_IMPORT_MODULE), import_name("create_shm_pool")))
int32_t fex_wl_create_shm_pool(int32_t display_handle, uint64_t shm_guest_ptr,
                               uint32_t size_bytes);

__attribute__((import_module(WAFEX_WAYLAND_IMPORT_MODULE), import_name("create_surface")))
int32_t fex_wl_create_surface(int32_t display_handle);

__attribute__((import_module(WAFEX_WAYLAND_IMPORT_MODULE), import_name("attach_buffer")))
int32_t fex_wl_attach_buffer(int32_t surface_id, uint64_t pixels_ptr,
                             uint32_t width, uint32_t height,
                             uint32_t stride_bytes, uint32_t wl_format);

__attribute__((import_module(WAFEX_WAYLAND_IMPORT_MODULE), import_name("damage_surface")))
int32_t fex_wl_damage_surface(int32_t surface_id, int32_t x, int32_t y,
                              int32_t width, int32_t height);

__attribute__((import_module(WAFEX_WAYLAND_IMPORT_MODULE), import_name("commit_surface")))
int32_t fex_wl_commit_surface(int32_t surface_id);

__attribute__((import_module(WAFEX_WAYLAND_IMPORT_MODULE), import_name("set_toplevel_title")))
int32_t fex_wl_set_toplevel_title(int32_t surface_id, uint64_t title_ptr, uint32_t title_bytes);

__attribute__((import_module(WAFEX_WAYLAND_IMPORT_MODULE), import_name("poll_events")))
int32_t fex_wl_poll_events(int32_t display_handle, uint64_t ring_ptr, uint32_t max_events);
#else
typedef struct FexWlHostDispatch {
  int32_t (*connect)(uint64_t name_ptr, uint32_t name_bytes, void* userdata);
  int32_t (*disconnect)(int32_t display_handle, void* userdata);
  int32_t (*flush)(int32_t display_handle, void* userdata);
  int32_t (*roundtrip)(int32_t display_handle, void* userdata);
  int32_t (*create_shm_pool)(int32_t display_handle, uint64_t shm_guest_ptr,
                             uint32_t size_bytes, void* userdata);
  int32_t (*create_surface)(int32_t display_handle, void* userdata);
  int32_t (*attach_buffer)(int32_t surface_id, uint64_t pixels_ptr,
                           uint32_t width, uint32_t height,
                           uint32_t stride_bytes, uint32_t wl_format, void* userdata);
  int32_t (*damage_surface)(int32_t surface_id, int32_t x, int32_t y,
                            int32_t width, int32_t height, void* userdata);
  int32_t (*commit_surface)(int32_t surface_id, void* userdata);
  int32_t (*set_toplevel_title)(int32_t surface_id, uint64_t title_ptr,
                                uint32_t title_bytes, void* userdata);
  int32_t (*poll_events)(int32_t display_handle, uint64_t ring_ptr,
                         uint32_t max_events, void* userdata);
  void* userdata;
} FexWlHostDispatch;

void fex_wl_set_host_dispatch(const FexWlHostDispatch* dispatch);

int32_t fex_wl_connect(uint64_t name_ptr, uint32_t name_bytes);
int32_t fex_wl_disconnect(int32_t display_handle);
int32_t fex_wl_flush(int32_t display_handle);
int32_t fex_wl_roundtrip(int32_t display_handle);
int32_t fex_wl_create_shm_pool(int32_t display_handle, uint64_t shm_guest_ptr,
                               uint32_t size_bytes);
int32_t fex_wl_create_surface(int32_t display_handle);
int32_t fex_wl_attach_buffer(int32_t surface_id, uint64_t pixels_ptr,
                             uint32_t width, uint32_t height,
                             uint32_t stride_bytes, uint32_t wl_format);
int32_t fex_wl_damage_surface(int32_t surface_id, int32_t x, int32_t y,
                              int32_t width, int32_t height);
int32_t fex_wl_commit_surface(int32_t surface_id);
int32_t fex_wl_set_toplevel_title(int32_t surface_id, uint64_t title_ptr, uint32_t title_bytes);
int32_t fex_wl_poll_events(int32_t display_handle, uint64_t ring_ptr, uint32_t max_events);
#endif

#ifdef __cplusplus
}
#endif
