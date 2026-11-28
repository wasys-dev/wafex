// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|wayland-client
$end_info$
*/

#include "WaylandThinABI.h"
#include "WaylandBridgeRuntime.h"
#include "common/Guest.h"

#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <unistd.h>

#include "thunkgen_guest_libwayland-client.inl"

LOAD_LIB(libwayland-client)

namespace {

struct MutexGuard {
  explicit MutexGuard(pthread_mutex_t* m) noexcept : mu(m) { pthread_mutex_lock(mu); }
  ~MutexGuard() { pthread_mutex_unlock(mu); }
  pthread_mutex_t* mu;
};

struct GuestShmPool {
  wl_shm_pool* pool = nullptr;
  int32_t fd = -1;
  size_t size = 0;
  uint8_t* pixels = nullptr;
  bool used_shadow_ptr = false;
};

struct GuestBuffer {
  wl_buffer* buffer = nullptr;
  wl_shm_pool* pool = nullptr;
  int32_t offset = 0;
  int32_t width = 0;
  int32_t height = 0;
  int32_t stride = 0;
  uint32_t format = 0;
};

struct GuestSurfaceAttach {
  wl_surface* surface = nullptr;
  wl_buffer* buffer = nullptr;
};

struct GuestRegistryEntry {
  wl_registry* registry = nullptr;
  wl_registry_listener listener{};
  void* data = nullptr;
  bool globals_announced = false;
};

struct GuestToplevelEntry {
  xdg_toplevel* toplevel = nullptr;
  xdg_toplevel_listener listener{};
  void* data = nullptr;
};

struct GuestKeyboardEntry {
  wl_keyboard* keyboard = nullptr;
  wl_keyboard_listener listener{};
  void* data = nullptr;
};

struct GuestPointerEntry {
  wl_pointer* pointer = nullptr;
  wl_pointer_listener listener{};
  void* data = nullptr;
};

pthread_mutex_t g_wl_guest_mutex = PTHREAD_MUTEX_INITIALIZER;

GuestShmPool** g_pools = nullptr;
size_t g_pool_count = 0;

GuestBuffer** g_buffers = nullptr;
size_t g_buffer_count = 0;

GuestSurfaceAttach** g_attaches = nullptr;
size_t g_attach_count = 0;

GuestRegistryEntry** g_registries = nullptr;
size_t g_registry_count = 0;

GuestToplevelEntry** g_toplevels = nullptr;
size_t g_toplevel_count = 0;

GuestKeyboardEntry** g_keyboards = nullptr;
size_t g_keyboard_count = 0;

GuestPointerEntry** g_pointers = nullptr;
size_t g_pointer_count = 0;

template <typename T>
bool AppendEntry(T*** arr, size_t* count, T* item) noexcept {
  auto* grown = static_cast<T**>(std::realloc(*arr, (*count + 1) * sizeof(T*)));
  if (!grown) {
    return false;
  }
  *arr = grown;
  (*arr)[(*count)++] = item;
  return true;
}

GuestShmPool* FindPoolLocked(wl_shm_pool* pool) noexcept {
  for (size_t i = 0; i < g_pool_count; ++i) {
    if (g_pools[i] && g_pools[i]->pool == pool) {
      return g_pools[i];
    }
  }
  return nullptr;
}

GuestBuffer* FindBufferLocked(wl_buffer* buffer) noexcept {
  for (size_t i = 0; i < g_buffer_count; ++i) {
    if (g_buffers[i] && g_buffers[i]->buffer == buffer) {
      return g_buffers[i];
    }
  }
  return nullptr;
}

GuestSurfaceAttach* FindAttachLocked(wl_surface* surface) noexcept {
  for (size_t i = 0; i < g_attach_count; ++i) {
    if (g_attaches[i] && g_attaches[i]->surface == surface) {
      return g_attaches[i];
    }
  }
  return nullptr;
}

void FreePool(GuestShmPool* p) noexcept {
  if (!p) {
    return;
  }
  if (p->fd >= 0) {
    ::close(p->fd);
  }
  std::free(p->pixels);
  std::free(p);
}

} // namespace

extern "C" {

const wl_interface fex_wl_compositor_interface = {"wl_compositor", 4};
const wl_interface fex_wl_shm_interface = {"wl_shm", 1};
const wl_interface fex_wl_seat_interface = {"wl_seat", 5};
const wl_interface fex_xdg_wm_base_interface = {"xdg_wm_base", 2};

void fex_wl_display_disconnect(wl_display* display) {
  {
    MutexGuard lock(&g_wl_guest_mutex);
    for (size_t i = 0; i < g_attach_count; ++i) std::free(g_attaches[i]);
    std::free(g_attaches);
    g_attaches = nullptr;
    g_attach_count = 0;

    for (size_t i = 0; i < g_buffer_count; ++i) std::free(g_buffers[i]);
    std::free(g_buffers);
    g_buffers = nullptr;
    g_buffer_count = 0;

    for (size_t i = 0; i < g_pool_count; ++i) FreePool(g_pools[i]);
    std::free(g_pools);
    g_pools = nullptr;
    g_pool_count = 0;

    for (size_t i = 0; i < g_registry_count; ++i) std::free(g_registries[i]);
    std::free(g_registries);
    g_registries = nullptr;
    g_registry_count = 0;

    for (size_t i = 0; i < g_toplevel_count; ++i) std::free(g_toplevels[i]);
    std::free(g_toplevels);
    g_toplevels = nullptr;
    g_toplevel_count = 0;

    for (size_t i = 0; i < g_keyboard_count; ++i) std::free(g_keyboards[i]);
    std::free(g_keyboards);
    g_keyboards = nullptr;
    g_keyboard_count = 0;

    for (size_t i = 0; i < g_pointer_count; ++i) std::free(g_pointers[i]);
    std::free(g_pointers);
    g_pointers = nullptr;
    g_pointer_count = 0;
  }
  fexfn_pack_fex_wl_display_disconnect(display);
}

int fex_wl_registry_add_listener(wl_registry* registry, const wl_registry_listener* listener,
                                 void* data) {
  if (!registry || !listener) {
    return -1;
  }
  MutexGuard lock(&g_wl_guest_mutex);
  for (size_t i = 0; i < g_registry_count; ++i) {
    if (g_registries[i] && g_registries[i]->registry == registry) {
      g_registries[i]->listener = *listener;
      g_registries[i]->data = data;
      return 0;
    }
  }
  auto* entry = static_cast<GuestRegistryEntry*>(std::calloc(1, sizeof(GuestRegistryEntry)));
  if (!entry || !AppendEntry(&g_registries, &g_registry_count, entry)) {
    std::free(entry);
    return -1;
  }
  entry->registry = registry;
  entry->listener = *listener;
  entry->data = data;
  return 0;
}

int fex_wl_display_roundtrip(wl_display* display) {
  if (!display) {
    return -1;
  }
  wl_registry* reg = nullptr;
  wl_registry_listener listener{};
  void* data = nullptr;
  bool should_announce = false;
  {
    MutexGuard lock(&g_wl_guest_mutex);
    for (size_t i = 0; i < g_registry_count; ++i) {
      if (g_registries[i] && !g_registries[i]->globals_announced && g_registries[i]->listener.global) {
        g_registries[i]->globals_announced = true;
        reg = g_registries[i]->registry;
        listener = g_registries[i]->listener;
        data = g_registries[i]->data;
        should_announce = true;
        break;
      }
    }
  }
  if (should_announce && listener.global) {
    listener.global(data, reg, 1, "wl_compositor", 4);
    listener.global(data, reg, 2, "wl_shm", 1);
    listener.global(data, reg, 3, "wl_seat", 5);
    listener.global(data, reg, 4, "xdg_wm_base", 2);
  }
  return fexfn_pack_fex_wl_display_roundtrip(display);
}

int fex_xdg_toplevel_add_listener(xdg_toplevel* toplevel, const xdg_toplevel_listener* listener,
                                  void* data) {
  if (!toplevel || !listener) {
    return -1;
  }
  MutexGuard lock(&g_wl_guest_mutex);
  for (size_t i = 0; i < g_toplevel_count; ++i) {
    if (g_toplevels[i] && g_toplevels[i]->toplevel == toplevel) {
      g_toplevels[i]->listener = *listener;
      g_toplevels[i]->data = data;
      return 0;
    }
  }
  auto* entry = static_cast<GuestToplevelEntry*>(std::calloc(1, sizeof(GuestToplevelEntry)));
  if (!entry || !AppendEntry(&g_toplevels, &g_toplevel_count, entry)) {
    std::free(entry);
    return -1;
  }
  entry->toplevel = toplevel;
  entry->listener = *listener;
  entry->data = data;
  return 0;
}

int fex_wl_keyboard_add_listener(wl_keyboard* keyboard, const wl_keyboard_listener* listener,
                                 void* data) {
  if (!keyboard || !listener) {
    return -1;
  }
  MutexGuard lock(&g_wl_guest_mutex);
  for (size_t i = 0; i < g_keyboard_count; ++i) {
    if (g_keyboards[i] && g_keyboards[i]->keyboard == keyboard) {
      g_keyboards[i]->listener = *listener;
      g_keyboards[i]->data = data;
      return 0;
    }
  }
  auto* entry = static_cast<GuestKeyboardEntry*>(std::calloc(1, sizeof(GuestKeyboardEntry)));
  if (!entry || !AppendEntry(&g_keyboards, &g_keyboard_count, entry)) {
    std::free(entry);
    return -1;
  }
  entry->keyboard = keyboard;
  entry->listener = *listener;
  entry->data = data;
  return 0;
}

int fex_wl_pointer_add_listener(wl_pointer* pointer, const wl_pointer_listener* listener,
                                void* data) {
  if (!pointer || !listener) {
    return -1;
  }
  MutexGuard lock(&g_wl_guest_mutex);
  for (size_t i = 0; i < g_pointer_count; ++i) {
    if (g_pointers[i] && g_pointers[i]->pointer == pointer) {
      g_pointers[i]->listener = *listener;
      g_pointers[i]->data = data;
      return 0;
    }
  }
  auto* entry = static_cast<GuestPointerEntry*>(std::calloc(1, sizeof(GuestPointerEntry)));
  if (!entry || !AppendEntry(&g_pointers, &g_pointer_count, entry)) {
    std::free(entry);
    return -1;
  }
  entry->pointer = pointer;
  entry->listener = *listener;
  entry->data = data;
  return 0;
}

int fex_wl_display_dispatch(wl_display* display) {
  if (!display) {
    return -1;
  }
  FexWlEventRing ring{};
  ring.capacity = FEX_WL_EVENT_RING_CAPACITY;
  const int count = fexfn_pack_FEXWasmWaylandPollEvents(
      display, reinterpret_cast<uint64_t>(&ring), FEX_WL_EVENT_RING_CAPACITY);
  if (count <= 0) {
    return 0;
  }
  uint32_t clamped = static_cast<uint32_t>(count);
  if (clamped > FEX_WL_EVENT_RING_CAPACITY) {
    clamped = FEX_WL_EVENT_RING_CAPACITY;
  }
  for (uint32_t i = 0; i < clamped; ++i) {
    const FexWlEvent& ev = ring.events[(ring.head + i) % FEX_WL_EVENT_RING_CAPACITY];
    switch (ev.type) {
      case FEX_WL_EVENT_CONFIGURE:
      case FEX_WL_EVENT_CLOSE: {
        MutexGuard lock(&g_wl_guest_mutex);
        for (size_t j = 0; j < g_toplevel_count; ++j) {
          GuestToplevelEntry* tl = g_toplevels[j];
          if (!tl) continue;
          if (ev.type == FEX_WL_EVENT_CONFIGURE && tl->listener.configure) {
            tl->listener.configure(tl->data, tl->toplevel, ev.x, ev.y, nullptr);
          } else if (ev.type == FEX_WL_EVENT_CLOSE && tl->listener.close) {
            tl->listener.close(tl->data, tl->toplevel);
          }
        }
        break;
      }
      case FEX_WL_EVENT_KEY: {
        MutexGuard lock(&g_wl_guest_mutex);
        for (size_t j = 0; j < g_keyboard_count; ++j) {
          GuestKeyboardEntry* kb = g_keyboards[j];
          if (kb && kb->listener.key) {
            kb->listener.key(kb->data, kb->keyboard, ev.serial, ev.timestamp_ms,
                             ev.key_or_button, ev.state);
          }
        }
        break;
      }
      case FEX_WL_EVENT_POINTER_MOTION: {
        MutexGuard lock(&g_wl_guest_mutex);
        for (size_t j = 0; j < g_pointer_count; ++j) {
          GuestPointerEntry* ptr = g_pointers[j];
          if (ptr && ptr->listener.motion) {
            ptr->listener.motion(ptr->data, ptr->pointer, ev.timestamp_ms, ev.x, ev.y);
          }
        }
        break;
      }
      case FEX_WL_EVENT_POINTER_BUTTON: {
        MutexGuard lock(&g_wl_guest_mutex);
        for (size_t j = 0; j < g_pointer_count; ++j) {
          GuestPointerEntry* ptr = g_pointers[j];
          if (ptr && ptr->listener.button) {
            ptr->listener.button(ptr->data, ptr->pointer, ev.serial, ev.timestamp_ms,
                                 ev.key_or_button, ev.state);
          }
        }
        break;
      }
      default:
        break;
    }
  }
  return static_cast<int>(clamped);
}

wl_shm_pool* fex_wl_shm_create_pool(wl_shm* shm, int32_t fd, int32_t size) {
  if (!shm || size <= 0) {
    return nullptr;
  }
  wl_shm_pool* pool = fexfn_pack_fex_wl_shm_create_pool(shm, fd, size);
  if (!pool) {
    return nullptr;
  }
  auto* entry = static_cast<GuestShmPool*>(std::calloc(1, sizeof(GuestShmPool)));
  if (!entry) {
    fexfn_pack_fex_wl_shm_pool_destroy(pool);
    return nullptr;
  }
  entry->pool = pool;
  entry->fd = (fd >= 0) ? ::dup(fd) : -1;
  entry->size = static_cast<size_t>(size);
  entry->pixels = static_cast<uint8_t*>(std::calloc(1, entry->size));
  if (!entry->pixels) {
    FreePool(entry);
    fexfn_pack_fex_wl_shm_pool_destroy(pool);
    return nullptr;
  }
  MutexGuard lock(&g_wl_guest_mutex);
  if (!AppendEntry(&g_pools, &g_pool_count, entry)) {
    FreePool(entry);
    fexfn_pack_fex_wl_shm_pool_destroy(pool);
    return nullptr;
  }
  return pool;
}

void* fex_wl_shm_pool_get_data(wl_shm_pool* pool) {
  if (!pool) {
    return nullptr;
  }
  MutexGuard lock(&g_wl_guest_mutex);
  GuestShmPool* entry = FindPoolLocked(pool);
  if (!entry) {
    return nullptr;
  }
  entry->used_shadow_ptr = true;
  return entry->pixels;
}

wl_buffer* fex_wl_shm_pool_create_buffer(wl_shm_pool* pool, int32_t offset, int32_t width,
                                         int32_t height, int32_t stride, uint32_t format) {
  wl_buffer* buf =
      fexfn_pack_fex_wl_shm_pool_create_buffer(pool, offset, width, height, stride, format);
  if (!buf) {
    return nullptr;
  }
  auto* entry = static_cast<GuestBuffer*>(std::calloc(1, sizeof(GuestBuffer)));
  if (!entry) {
    fexfn_pack_fex_wl_buffer_destroy(buf);
    return nullptr;
  }
  entry->buffer = buf;
  entry->pool = pool;
  entry->offset = offset;
  entry->width = width;
  entry->height = height;
  entry->stride = stride;
  entry->format = format;
  MutexGuard lock(&g_wl_guest_mutex);
  if (!AppendEntry(&g_buffers, &g_buffer_count, entry)) {
    std::free(entry);
    fexfn_pack_fex_wl_buffer_destroy(buf);
    return nullptr;
  }
  return buf;
}

void fex_wl_shm_pool_destroy(wl_shm_pool* pool) {
  if (pool) {
    MutexGuard lock(&g_wl_guest_mutex);
    for (size_t i = 0; i < g_pool_count; ++i) {
      if (g_pools[i] && g_pools[i]->pool == pool) {
        FreePool(g_pools[i]);
        g_pools[i] = g_pools[g_pool_count - 1];
        --g_pool_count;
        break;
      }
    }
  }
  fexfn_pack_fex_wl_shm_pool_destroy(pool);
}

void fex_wl_buffer_destroy(wl_buffer* buffer) {
  if (buffer) {
    MutexGuard lock(&g_wl_guest_mutex);
    for (size_t i = 0; i < g_buffer_count; ++i) {
      if (g_buffers[i] && g_buffers[i]->buffer == buffer) {
        std::free(g_buffers[i]);
        g_buffers[i] = g_buffers[g_buffer_count - 1];
        --g_buffer_count;
        break;
      }
    }
  }
  fexfn_pack_fex_wl_buffer_destroy(buffer);
}

void fex_wl_surface_attach(wl_surface* surface, wl_buffer* buffer, int32_t x, int32_t y) {
  if (surface) {
    MutexGuard lock(&g_wl_guest_mutex);
    GuestSurfaceAttach* attach = FindAttachLocked(surface);
    if (!attach) {
      attach = static_cast<GuestSurfaceAttach*>(std::calloc(1, sizeof(GuestSurfaceAttach)));
      if (attach && AppendEntry(&g_attaches, &g_attach_count, attach)) {
        attach->surface = surface;
      } else {
        std::free(attach);
        attach = nullptr;
      }
    }
    if (attach) {
      attach->buffer = buffer;
    }
  }
  fexfn_pack_fex_wl_surface_attach(surface, buffer, x, y);
}

void fex_wl_surface_commit(wl_surface* surface) {
  if (surface) {
    uint64_t src_addr = 0;
    int32_t w = 0;
    int32_t h = 0;
    int32_t stride = 0;
    uint32_t format = 0;
    {
      MutexGuard lock(&g_wl_guest_mutex);
      GuestSurfaceAttach* attach = FindAttachLocked(surface);
      GuestBuffer* buf = attach ? FindBufferLocked(attach->buffer) : nullptr;
      GuestShmPool* pool = buf ? FindPoolLocked(buf->pool) : nullptr;
      if (pool && pool->pixels && buf->offset >= 0 && buf->height > 0 && buf->stride > 0) {
        if (pool->fd >= 0 && !pool->used_shadow_ptr) {
          size_t done = 0;
          while (done < pool->size) {
            const ssize_t n =
                ::pread(pool->fd, pool->pixels + done, pool->size - done, static_cast<off_t>(done));
            if (n <= 0) {
              break;
            }
            done += static_cast<size_t>(n);
          }
        }
        const size_t needed = static_cast<size_t>(buf->offset) +
                              static_cast<size_t>(buf->height) * static_cast<size_t>(buf->stride);
        if (needed <= pool->size) {
          src_addr = reinterpret_cast<uint64_t>(pool->pixels + buf->offset);
          w = buf->width;
          h = buf->height;
          stride = buf->stride;
          format = buf->format;
        }
      }
    }
    if (src_addr != 0) {
      (void)fexfn_pack_FEXWasmWaylandUploadSurfacePixels(surface, src_addr, w, h, stride, format);
    }
  }
  fexfn_pack_fex_wl_surface_commit(surface);
}

void fex_wl_surface_destroy(wl_surface* surface) {
  if (surface) {
    MutexGuard lock(&g_wl_guest_mutex);
    for (size_t i = 0; i < g_attach_count; ++i) {
      if (g_attaches[i] && g_attaches[i]->surface == surface) {
        std::free(g_attaches[i]);
        g_attaches[i] = g_attaches[g_attach_count - 1];
        --g_attach_count;
        break;
      }
    }
  }
  fexfn_pack_fex_wl_surface_destroy(surface);
}

} // extern "C"
