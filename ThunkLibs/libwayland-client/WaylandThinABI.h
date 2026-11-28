// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WL_SHM_FORMAT_ARGB8888 0u
#define WL_SHM_FORMAT_XRGB8888 1u
#define WL_SHM_FORMAT_RGBA8888 0x34324152u
#define WL_SHM_FORMAT_ABGR8888 0x34324241u

typedef struct wl_display wl_display;
typedef struct wl_registry wl_registry;
typedef struct wl_compositor wl_compositor;
typedef struct wl_surface wl_surface;
typedef struct wl_shm wl_shm;
typedef struct wl_shm_pool wl_shm_pool;
typedef struct wl_buffer wl_buffer;
typedef struct wl_seat wl_seat;
typedef struct wl_keyboard wl_keyboard;
typedef struct wl_pointer wl_pointer;
typedef struct xdg_wm_base xdg_wm_base;
typedef struct xdg_surface xdg_surface;
typedef struct xdg_toplevel xdg_toplevel;

typedef struct wl_interface {
  const char* name;
  int version;
} wl_interface;

typedef struct wl_registry_listener {
  void (*global)(void* data, wl_registry* registry, uint32_t name,
                 const char* interface, uint32_t version);
  void (*global_remove)(void* data, wl_registry* registry, uint32_t name);
} wl_registry_listener;

typedef struct xdg_toplevel_listener {
  void (*configure)(void* data, xdg_toplevel* toplevel, int32_t width, int32_t height, void* states);
  void (*close)(void* data, xdg_toplevel* toplevel);
} xdg_toplevel_listener;

typedef struct wl_keyboard_listener {
  void (*key)(void* data, wl_keyboard* keyboard, uint32_t serial, uint32_t time,
              uint32_t key, uint32_t state);
} wl_keyboard_listener;

typedef struct wl_pointer_listener {
  void (*motion)(void* data, wl_pointer* pointer, uint32_t time, int32_t x, int32_t y);
  void (*button)(void* data, wl_pointer* pointer, uint32_t serial, uint32_t time,
                 uint32_t button, uint32_t state);
} wl_pointer_listener;

extern const wl_interface fex_wl_compositor_interface;
extern const wl_interface fex_wl_shm_interface;
extern const wl_interface fex_wl_seat_interface;
extern const wl_interface fex_xdg_wm_base_interface;

wl_display* fex_wl_display_connect(const char* name);
void fex_wl_display_disconnect(wl_display* display);
int fex_wl_display_dispatch(wl_display* display);
int fex_wl_display_roundtrip(wl_display* display);
wl_registry* fex_wl_display_get_registry(wl_display* display);
int fex_wl_registry_add_listener(wl_registry* registry, const wl_registry_listener* listener, void* data);
void* fex_wl_registry_bind(wl_registry* registry, uint32_t name, const wl_interface* interface, uint32_t version);

wl_surface* fex_wl_compositor_create_surface(wl_compositor* compositor);
void fex_wl_surface_attach(wl_surface* surface, wl_buffer* buffer, int32_t x, int32_t y);
void fex_wl_surface_damage(wl_surface* surface, int32_t x, int32_t y, int32_t width, int32_t height);
void fex_wl_surface_commit(wl_surface* surface);
void fex_wl_surface_destroy(wl_surface* surface);

wl_shm_pool* fex_wl_shm_create_pool(wl_shm* shm, int32_t fd, int32_t size);
void* fex_wl_shm_pool_get_data(wl_shm_pool* pool);
wl_buffer* fex_wl_shm_pool_create_buffer(wl_shm_pool* pool, int32_t offset, int32_t width,
                                         int32_t height, int32_t stride, uint32_t format);
void fex_wl_shm_pool_destroy(wl_shm_pool* pool);
void fex_wl_buffer_destroy(wl_buffer* buffer);

xdg_surface* fex_xdg_wm_base_get_xdg_surface(xdg_wm_base* wm_base, wl_surface* surface);
xdg_toplevel* fex_xdg_surface_get_toplevel(xdg_surface* xdg_surf);
void fex_xdg_toplevel_set_title(xdg_toplevel* toplevel, const char* title);
int fex_xdg_toplevel_add_listener(xdg_toplevel* toplevel, const xdg_toplevel_listener* listener, void* data);

wl_keyboard* fex_wl_seat_get_keyboard(wl_seat* seat);
wl_pointer* fex_wl_seat_get_pointer(wl_seat* seat);
int fex_wl_keyboard_add_listener(wl_keyboard* keyboard, const wl_keyboard_listener* listener, void* data);
int fex_wl_pointer_add_listener(wl_pointer* pointer, const wl_pointer_listener* listener, void* data);

#ifdef __cplusplus
}
#endif
