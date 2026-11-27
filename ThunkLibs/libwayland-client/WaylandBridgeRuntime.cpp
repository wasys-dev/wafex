// SPDX-License-Identifier: MIT
#include "WaylandBridgeRuntime.h"

#include <sys/mman.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

std::mutex g_wl_mutex;

#if !defined(__wasm__)
FexWlHostDispatch g_wl_host_dispatch{};
#endif

} // namespace

#if !defined(__wasm__)
extern "C" {

void fex_wl_set_host_dispatch(const FexWlHostDispatch* dispatch) {
  std::lock_guard<std::mutex> lock(g_wl_mutex);
  g_wl_host_dispatch = dispatch ? *dispatch : FexWlHostDispatch{};
}

__attribute__((weak))
int32_t fex_wl_connect(uint64_t name_ptr, uint32_t name_bytes) {
  FexWlHostDispatch d{};
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    d = g_wl_host_dispatch;
  }
  if (d.connect) return d.connect(name_ptr, name_bytes, d.userdata);
  static int32_t next_id = 1;
  return next_id++;
}

__attribute__((weak))
int32_t fex_wl_disconnect(int32_t display_handle) {
  FexWlHostDispatch d{};
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    d = g_wl_host_dispatch;
  }
  return d.disconnect ? d.disconnect(display_handle, d.userdata) : 0;
}

__attribute__((weak))
int32_t fex_wl_flush(int32_t display_handle) {
  FexWlHostDispatch d{};
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    d = g_wl_host_dispatch;
  }
  return d.flush ? d.flush(display_handle, d.userdata) : 0;
}

__attribute__((weak))
int32_t fex_wl_roundtrip(int32_t display_handle) {
  FexWlHostDispatch d{};
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    d = g_wl_host_dispatch;
  }
  return d.roundtrip ? d.roundtrip(display_handle, d.userdata) : 0;
}

__attribute__((weak))
int32_t fex_wl_create_shm_pool(int32_t display_handle, uint64_t shm_guest_ptr,
                               uint32_t size_bytes) {
  FexWlHostDispatch d{};
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    d = g_wl_host_dispatch;
  }
  if (d.create_shm_pool) return d.create_shm_pool(display_handle, shm_guest_ptr, size_bytes, d.userdata);
  static int32_t next_pool = 1;
  return next_pool++;
}

__attribute__((weak))
int32_t fex_wl_create_surface(int32_t display_handle) {
  FexWlHostDispatch d{};
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    d = g_wl_host_dispatch;
  }
  if (d.create_surface) return d.create_surface(display_handle, d.userdata);
  static int32_t next_surf = 1;
  return next_surf++;
}

__attribute__((weak))
int32_t fex_wl_attach_buffer(int32_t surface_id, uint64_t pixels_ptr,
                             uint32_t width, uint32_t height,
                             uint32_t stride_bytes, uint32_t wl_format) {
  FexWlHostDispatch d{};
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    d = g_wl_host_dispatch;
  }
  return d.attach_buffer
             ? d.attach_buffer(surface_id, pixels_ptr, width, height, stride_bytes, wl_format, d.userdata)
             : 0;
}

__attribute__((weak))
int32_t fex_wl_damage_surface(int32_t surface_id, int32_t x, int32_t y,
                              int32_t width, int32_t height) {
  FexWlHostDispatch d{};
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    d = g_wl_host_dispatch;
  }
  return d.damage_surface ? d.damage_surface(surface_id, x, y, width, height, d.userdata) : 0;
}

__attribute__((weak))
int32_t fex_wl_commit_surface(int32_t surface_id) {
  FexWlHostDispatch d{};
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    d = g_wl_host_dispatch;
  }
  return d.commit_surface ? d.commit_surface(surface_id, d.userdata) : 0;
}

__attribute__((weak))
int32_t fex_wl_set_toplevel_title(int32_t surface_id, uint64_t title_ptr, uint32_t title_bytes) {
  FexWlHostDispatch d{};
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    d = g_wl_host_dispatch;
  }
  return d.set_toplevel_title ? d.set_toplevel_title(surface_id, title_ptr, title_bytes, d.userdata) : 0;
}

__attribute__((weak))
int32_t fex_wl_poll_events(int32_t display_handle, uint64_t ring_ptr, uint32_t max_events) {
  FexWlHostDispatch d{};
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    d = g_wl_host_dispatch;
  }
  return d.poll_events ? d.poll_events(display_handle, ring_ptr, max_events, d.userdata) : 0;
}

} // extern "C"
#endif

struct wl_compositor {
  wl_display* display = nullptr;
};

struct wl_shm {
  wl_display* display = nullptr;
};

struct wl_keyboard {
  const wl_keyboard_listener* listener = nullptr;
  void* data = nullptr;
};

struct wl_pointer {
  const wl_pointer_listener* listener = nullptr;
  void* data = nullptr;
};

struct wl_seat {
  wl_display* display = nullptr;
  wl_keyboard keyboard{};
  wl_pointer pointer{};
};

struct xdg_wm_base {
  wl_display* display = nullptr;
};

struct wl_registry {
  wl_display* display = nullptr;
  const wl_registry_listener* listener = nullptr;
  void* data = nullptr;
  bool globals_announced = false;
};

struct wl_shm_pool {
  wl_display* display = nullptr;
  int32_t pool_id = 0;
  uint8_t* mapped = nullptr;
  bool is_mmap = false;
  size_t size = 0;
  std::vector<uint8_t> fallback_storage;
};

struct wl_buffer {
  wl_shm_pool* pool = nullptr;
  int32_t offset = 0;
  int32_t width = 0;
  int32_t height = 0;
  int32_t stride = 0;
  uint32_t format = 0;
};

struct wl_surface {
  wl_display* display = nullptr;
  int32_t surface_id = 0;
};

struct xdg_surface {
  wl_surface* surface = nullptr;
};

struct xdg_toplevel {
  xdg_surface* xdg_surf = nullptr;
  const xdg_toplevel_listener* listener = nullptr;
  void* data = nullptr;
};

struct wl_display {
  int32_t handle = 0;
  wl_registry registry{};
  wl_compositor compositor{};
  wl_shm shm{};
  wl_seat seat{};
  xdg_wm_base wm_base{};
  std::vector<xdg_toplevel*> toplevels;
};

namespace fex::wl {

void ResetWaylandBridgeForTesting() noexcept {
#if !defined(__wasm__)
  std::lock_guard<std::mutex> lock(g_wl_mutex);
  g_wl_host_dispatch = FexWlHostDispatch{};
#endif
}

void* GetShmPoolData(wl_shm_pool* pool) noexcept {
  return pool ? pool->mapped : nullptr;
}

int32_t GetSurfaceId(const wl_surface* surface) noexcept {
  return surface ? surface->surface_id : 0;
}

} // namespace fex::wl

extern "C" {

const wl_interface fex_wl_compositor_interface{"wl_compositor", 4};
const wl_interface fex_wl_shm_interface{"wl_shm", 1};
const wl_interface fex_wl_seat_interface{"wl_seat", 5};
const wl_interface fex_xdg_wm_base_interface{"xdg_wm_base", 2};

wl_display* fex_wl_display_connect(const char* name) {
  const std::string n = name ? name : "wayland-0";
  const int32_t h = fex_wl_connect(
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(n.c_str())),
      static_cast<uint32_t>(n.size()));
  if (h <= 0) {
    return nullptr;
  }
  auto* dpy = new wl_display();
  dpy->handle = h;
  dpy->registry.display = dpy;
  dpy->compositor.display = dpy;
  dpy->shm.display = dpy;
  dpy->seat.display = dpy;
  dpy->wm_base.display = dpy;
  return dpy;
}

void fex_wl_display_disconnect(wl_display* display) {
  if (!display) {
    return;
  }
  fex_wl_disconnect(display->handle);
  delete display;
}

int fex_wl_display_roundtrip(wl_display* display) {
  if (!display) {
    return -1;
  }
  if (display->registry.listener && display->registry.listener->global &&
      !display->registry.globals_announced) {
    display->registry.globals_announced = true;
    auto* cb = display->registry.listener->global;
    void* ud = display->registry.data;
    cb(ud, &display->registry, 1, "wl_compositor", 4);
    cb(ud, &display->registry, 2, "wl_shm", 1);
    cb(ud, &display->registry, 3, "wl_seat", 5);
    cb(ud, &display->registry, 4, "xdg_wm_base", 2);
  }
  return fex_wl_roundtrip(display->handle);
}

int fex_wl_display_dispatch(wl_display* display) {
  if (!display) {
    return -1;
  }
  FexWlEventRing ring{};
  ring.capacity = FEX_WL_EVENT_RING_CAPACITY;
  const int32_t count = fex_wl_poll_events(
      display->handle,
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&ring)),
      FEX_WL_EVENT_RING_CAPACITY);
  if (count <= 0) {
    return 0;
  }

  const uint32_t clamped = std::min<uint32_t>(
      static_cast<uint32_t>(count),
      std::min<uint32_t>(ring.capacity, FEX_WL_EVENT_RING_CAPACITY));
  for (uint32_t i = 0; i < clamped; ++i) {
    const FexWlEvent& ev = ring.events[(ring.head + i) % FEX_WL_EVENT_RING_CAPACITY];
    switch (ev.type) {
      case FEX_WL_EVENT_CONFIGURE:
      case FEX_WL_EVENT_CLOSE:
        for (auto* tl : display->toplevels) {
          if (tl->xdg_surf && tl->xdg_surf->surface &&
              (ev.surface_id == 0 || tl->xdg_surf->surface->surface_id == ev.surface_id)) {
            if (ev.type == FEX_WL_EVENT_CONFIGURE && tl->listener && tl->listener->configure) {
              tl->listener->configure(tl->data, tl, ev.x, ev.y, nullptr);
            } else if (ev.type == FEX_WL_EVENT_CLOSE && tl->listener && tl->listener->close) {
              tl->listener->close(tl->data, tl);
            }
          }
        }
        break;
      case FEX_WL_EVENT_KEY:
        if (display->seat.keyboard.listener && display->seat.keyboard.listener->key) {
          display->seat.keyboard.listener->key(display->seat.keyboard.data,
                                               &display->seat.keyboard,
                                               ev.serial, ev.timestamp_ms,
                                               ev.key_or_button, ev.state);
        }
        break;
      case FEX_WL_EVENT_POINTER_MOTION:
        if (display->seat.pointer.listener && display->seat.pointer.listener->motion) {
          display->seat.pointer.listener->motion(display->seat.pointer.data,
                                                 &display->seat.pointer,
                                                 ev.timestamp_ms, ev.x, ev.y);
        }
        break;
      case FEX_WL_EVENT_POINTER_BUTTON:
        if (display->seat.pointer.listener && display->seat.pointer.listener->button) {
          display->seat.pointer.listener->button(display->seat.pointer.data,
                                                 &display->seat.pointer,
                                                 ev.serial, ev.timestamp_ms,
                                                 ev.key_or_button, ev.state);
        }
        break;
      default:
        break;
    }
  }
  return static_cast<int>(clamped);
}

wl_registry* fex_wl_display_get_registry(wl_display* display) {
  return display ? &display->registry : nullptr;
}

int fex_wl_registry_add_listener(wl_registry* registry, const wl_registry_listener* listener,
                                 void* data) {
  if (!registry) {
    return -1;
  }
  registry->listener = listener;
  registry->data = data;
  return 0;
}

void* fex_wl_registry_bind(wl_registry* registry, uint32_t name, const wl_interface* interface,
                           uint32_t version) {
  (void)name;
  (void)version;
  if (!registry || !registry->display || !interface || !interface->name) {
    return nullptr;
  }
  const std::string iface(interface->name);
  if (iface == "wl_compositor") return &registry->display->compositor;
  if (iface == "wl_shm") return &registry->display->shm;
  if (iface == "wl_seat") return &registry->display->seat;
  if (iface == "xdg_wm_base") return &registry->display->wm_base;
  return nullptr;
}

wl_surface* fex_wl_compositor_create_surface(wl_compositor* compositor) {
  if (!compositor || !compositor->display) {
    return nullptr;
  }
  const int32_t sid = fex_wl_create_surface(compositor->display->handle);
  if (sid <= 0) {
    return nullptr;
  }
  auto* surf = new wl_surface();
  surf->display = compositor->display;
  surf->surface_id = sid;
  return surf;
}

void fex_wl_surface_attach(wl_surface* surface, wl_buffer* buffer, int32_t x, int32_t y) {
  (void)x;
  (void)y;
  if (!surface || !buffer || !buffer->pool || !buffer->pool->mapped) {
    return;
  }
  const uint8_t* pixels = buffer->pool->mapped + buffer->offset;
  fex_wl_attach_buffer(surface->surface_id,
                       static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pixels)),
                       static_cast<uint32_t>(buffer->width),
                       static_cast<uint32_t>(buffer->height),
                       static_cast<uint32_t>(buffer->stride),
                       buffer->format);
}

void fex_wl_surface_damage(wl_surface* surface, int32_t x, int32_t y,
                           int32_t width, int32_t height) {
  if (!surface) {
    return;
  }
  fex_wl_damage_surface(surface->surface_id, x, y, width, height);
}

void fex_wl_surface_commit(wl_surface* surface) {
  if (!surface) {
    return;
  }
  fex_wl_commit_surface(surface->surface_id);
}

void fex_wl_surface_destroy(wl_surface* surface) {
  delete surface;
}

wl_shm_pool* fex_wl_shm_create_pool(wl_shm* shm, int32_t fd, int32_t size) {
  if (!shm || !shm->display || size <= 0) {
    return nullptr;
  }
  auto* pool = new wl_shm_pool();
  pool->display = shm->display;
  pool->size = static_cast<size_t>(size);

  if (fd >= 0) {
    void* ptr = ::mmap(nullptr, pool->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr != MAP_FAILED) {
      pool->mapped = static_cast<uint8_t*>(ptr);
      pool->is_mmap = true;
    }
  }
  if (!pool->mapped) {
    pool->fallback_storage.assign(pool->size, 0u);
    pool->mapped = pool->fallback_storage.data();
    pool->is_mmap = false;
  }

  pool->pool_id = fex_wl_create_shm_pool(
      shm->display->handle,
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pool->mapped)),
      static_cast<uint32_t>(pool->size));
  if (pool->pool_id <= 0) {
    if (pool->is_mmap) {
      ::munmap(pool->mapped, pool->size);
    }
    delete pool;
    return nullptr;
  }
  return pool;
}

wl_buffer* fex_wl_shm_pool_create_buffer(wl_shm_pool* pool, int32_t offset, int32_t width,
                                         int32_t height, int32_t stride, uint32_t format) {
  if (!pool || offset < 0 || width <= 0 || height <= 0 || stride <= 0) {
    return nullptr;
  }
  if (static_cast<size_t>(offset) + static_cast<size_t>(height) * static_cast<size_t>(stride) >
      pool->size) {
    return nullptr;
  }
  auto* buf = new wl_buffer();
  buf->pool = pool;
  buf->offset = offset;
  buf->width = width;
  buf->height = height;
  buf->stride = stride;
  buf->format = format;
  return buf;
}

void fex_wl_shm_pool_destroy(wl_shm_pool* pool) {
  if (!pool) {
    return;
  }
  if (pool->is_mmap && pool->mapped) {
    ::munmap(pool->mapped, pool->size);
  }
  delete pool;
}

void fex_wl_buffer_destroy(wl_buffer* buffer) {
  delete buffer;
}

xdg_surface* fex_xdg_wm_base_get_xdg_surface(xdg_wm_base* wm_base, wl_surface* surface) {
  (void)wm_base;
  if (!surface) {
    return nullptr;
  }
  return new xdg_surface{surface};
}

xdg_toplevel* fex_xdg_surface_get_toplevel(xdg_surface* xdg_surf) {
  if (!xdg_surf || !xdg_surf->surface || !xdg_surf->surface->display) {
    return nullptr;
  }
  auto* tl = new xdg_toplevel();
  tl->xdg_surf = xdg_surf;
  xdg_surf->surface->display->toplevels.push_back(tl);
  return tl;
}

void fex_xdg_toplevel_set_title(xdg_toplevel* toplevel, const char* title) {
  if (!toplevel || !toplevel->xdg_surf || !toplevel->xdg_surf->surface || !title) {
    return;
  }
  const std::string t(title);
  fex_wl_set_toplevel_title(toplevel->xdg_surf->surface->surface_id,
                            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(t.c_str())),
                            static_cast<uint32_t>(t.size()));
}

int fex_xdg_toplevel_add_listener(xdg_toplevel* toplevel, const xdg_toplevel_listener* listener,
                                  void* data) {
  if (!toplevel) {
    return -1;
  }
  toplevel->listener = listener;
  toplevel->data = data;
  return 0;
}

wl_keyboard* fex_wl_seat_get_keyboard(wl_seat* seat) {
  return seat ? &seat->keyboard : nullptr;
}

wl_pointer* fex_wl_seat_get_pointer(wl_seat* seat) {
  return seat ? &seat->pointer : nullptr;
}

int fex_wl_keyboard_add_listener(wl_keyboard* keyboard, const wl_keyboard_listener* listener,
                                 void* data) {
  if (!keyboard) {
    return -1;
  }
  keyboard->listener = listener;
  keyboard->data = data;
  return 0;
}

int fex_wl_pointer_add_listener(wl_pointer* pointer, const wl_pointer_listener* listener,
                                void* data) {
  if (!pointer) {
    return -1;
  }
  pointer->listener = listener;
  pointer->data = data;
  return 0;
}

} // extern "C"
