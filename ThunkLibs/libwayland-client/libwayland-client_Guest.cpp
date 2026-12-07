// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|wayland-client
$end_info$
*/

#include "WaylandThinABI.h"
#include "WaylandBridgeRuntime.h"
#include "common/Guest.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "thunkgen_guest_libwayland-client.inl"

LOAD_LIB(libwayland-client)

struct wl_event_queue;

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
  uint8_t* mapped_ptr = nullptr;
  size_t mapped_size = 0;
  bool used_shadow_ptr = false;
  uint32_t refcount = 1;
};

struct GuestBuffer {
  wl_buffer* buffer = nullptr;
  wl_shm_pool* pool = nullptr;
  GuestShmPool* pool_entry = nullptr;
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
  if (!pool) {
    return nullptr;
  }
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

static bool WlDebugEnabled() noexcept {
  static int cached = -1;
  if (cached < 0) {
    const char* env = std::getenv("FEX_WL_DEBUG");
    cached = (env && env[0] == '1' && env[1] == '\0') ? 1 : 0;
  }
  return cached != 0;
}

static void UnmapPool(GuestShmPool* p) noexcept {
  if (p && p->mapped_ptr && p->mapped_ptr != MAP_FAILED && p->mapped_size > 0) {
    ::munmap(p->mapped_ptr, p->mapped_size);
  }
  if (p) {
    p->mapped_ptr = nullptr;
    p->mapped_size = 0;
  }
}

static void MapPool(GuestShmPool* p) noexcept {
  if (!p || p->fd < 0 || p->size == 0) return;
  UnmapPool(p);
  void* m = ::mmap(nullptr, p->size, PROT_READ, MAP_SHARED, p->fd, 0);
  if (m != MAP_FAILED) {
    p->mapped_ptr = static_cast<uint8_t*>(m);
    p->mapped_size = p->size;
  }
}

void FreePool(GuestShmPool* p) noexcept {
  if (!p) {
    return;
  }
  UnmapPool(p);
  if (p->fd >= 0) {
    ::close(p->fd);
  }
  std::free(p->pixels);
  std::free(p);
}

void ReleasePoolLocked(GuestShmPool* entry) noexcept {
  if (!entry || entry->refcount == 0) {
    return;
  }
  --entry->refcount;
  if (entry->refcount != 0) {
    return;
  }
  for (size_t i = 0; i < g_pool_count; ++i) {
    if (g_pools[i] == entry) {
      g_pools[i] = g_pools[g_pool_count - 1];
      --g_pool_count;
      break;
    }
  }
  FreePool(entry);
}

} // namespace

extern "C" {

void NotifySurfaceCommittedWithBuf() noexcept;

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
    if (g_registries[i] && g_registries[i]->registry == registry && g_registries[i]->data == data) {
      g_registries[i]->listener = *listener;
      g_registries[i]->data = data;
      g_registries[i]->globals_announced = false;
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
  for (;;) {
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
    if (!should_announce || !listener.global) {
      break;
    }
    listener.global(data, reg, 1, "wl_compositor", 4);
    listener.global(data, reg, 2, "wl_shm", 1);
    listener.global(data, reg, 3, "wl_seat", 5);
    listener.global(data, reg, 4, "xdg_wm_base", 3);
    listener.global(data, reg, 9, "zxdg_output_manager_v1", 3);
    listener.global(data, reg, 5, "wl_output", 4);
    listener.global(data, reg, 6, "wl_subcompositor", 1);
    listener.global(data, reg, 7, "wl_data_device_manager", 3);
    listener.global(data, reg, 8, "wp_viewporter", 1);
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
    if (g_keyboards[i] && g_keyboards[i]->keyboard == keyboard && g_keyboards[i]->data == data) {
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
    if (g_pointers[i] && g_pointers[i]->pointer == pointer && g_pointers[i]->data == data) {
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
        GuestToplevelEntry snaps[8]{};
        size_t n = 0;
        {
          MutexGuard lock(&g_wl_guest_mutex);
          for (size_t j = 0; j < g_toplevel_count && n < 8; ++j) {
            if (g_toplevels[j]) snaps[n++] = *g_toplevels[j];
          }
        }
        for (size_t j = 0; j < n; ++j) {
          if (ev.type == FEX_WL_EVENT_CONFIGURE && snaps[j].listener.configure) {
            snaps[j].listener.configure(snaps[j].data, snaps[j].toplevel, ev.x, ev.y, nullptr);
          } else if (ev.type == FEX_WL_EVENT_CLOSE && snaps[j].listener.close) {
            snaps[j].listener.close(snaps[j].data, snaps[j].toplevel);
          }
        }
        break;
      }
      case FEX_WL_EVENT_KEY: {
        GuestKeyboardEntry snaps[8]{};
        size_t n = 0;
        {
          MutexGuard lock(&g_wl_guest_mutex);
          for (size_t j = 0; j < g_keyboard_count && n < 8; ++j) {
            if (g_keyboards[j]) snaps[n++] = *g_keyboards[j];
          }
        }
        for (size_t j = 0; j < n; ++j) {
          if (snaps[j].listener.key) {
            snaps[j].listener.key(snaps[j].data, snaps[j].keyboard, ev.serial, ev.timestamp_ms,
                                  ev.key_or_button, ev.state);
          }
        }
        break;
      }
      case FEX_WL_EVENT_POINTER_MOTION: {
        GuestPointerEntry snaps[8]{};
        size_t n = 0;
        {
          MutexGuard lock(&g_wl_guest_mutex);
          for (size_t j = 0; j < g_pointer_count && n < 8; ++j) {
            if (g_pointers[j]) snaps[n++] = *g_pointers[j];
          }
        }
        for (size_t j = 0; j < n; ++j) {
          if (snaps[j].listener.motion) {
            snaps[j].listener.motion(snaps[j].data, snaps[j].pointer, ev.timestamp_ms, ev.x, ev.y);
          }
        }
        break;
      }
      case FEX_WL_EVENT_POINTER_BUTTON: {
        GuestPointerEntry snaps[8]{};
        size_t n = 0;
        {
          MutexGuard lock(&g_wl_guest_mutex);
          for (size_t j = 0; j < g_pointer_count && n < 8; ++j) {
            if (g_pointers[j]) snaps[n++] = *g_pointers[j];
          }
        }
        for (size_t j = 0; j < n; ++j) {
          if (snaps[j].listener.button) {
            snaps[j].listener.button(snaps[j].data, snaps[j].pointer, ev.serial, ev.timestamp_ms,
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
  entry->refcount = 1;
  entry->pixels = static_cast<uint8_t*>(std::calloc(1, entry->size));
  if (!entry->pixels) {
    FreePool(entry);
    fexfn_pack_fex_wl_shm_pool_destroy(pool);
    return nullptr;
  }
  MapPool(entry);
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
  if (!pool || offset < 0 || width <= 0 || height <= 0 || stride <= 0 ||
      static_cast<uint64_t>(stride) < static_cast<uint64_t>(width) * 4u) {
    return nullptr;
  }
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
  GuestShmPool* pool_entry = FindPoolLocked(pool);
  if (pool_entry) {
    pool_entry->refcount++;
    entry->pool_entry = pool_entry;
  }
  return buf;
}

void fex_wl_shm_pool_resize(wl_shm_pool* pool, int32_t new_size) {
  if (!pool || new_size <= 0) return;
  MutexGuard lock(&g_wl_guest_mutex);
  GuestShmPool* entry = FindPoolLocked(pool);
  if (!entry) return;
  const size_t next_size = static_cast<size_t>(new_size);
  if (next_size <= entry->size) return;
  auto* grown = static_cast<uint8_t*>(std::realloc(entry->pixels, next_size));
  if (!grown) return;
  std::memset(grown + entry->size, 0, next_size - entry->size);
  entry->pixels = grown;
  entry->size = next_size;
  MapPool(entry);
}

void fex_wl_shm_pool_destroy(wl_shm_pool* pool) {
  if (pool) {
    MutexGuard lock(&g_wl_guest_mutex);
    GuestShmPool* entry = FindPoolLocked(pool);
    if (entry) {
      entry->pool = nullptr;
      ReleasePoolLocked(entry);
    }
  }
  fexfn_pack_fex_wl_shm_pool_destroy(pool);
}

void fex_wl_buffer_destroy(wl_buffer* buffer) {
  if (buffer) {
    MutexGuard lock(&g_wl_guest_mutex);
    for (size_t i = 0; i < g_buffer_count; ++i) {
      if (g_buffers[i] && g_buffers[i]->buffer == buffer) {
        GuestBuffer* buf = g_buffers[i];
        if (buf->pool_entry) {
          ReleasePoolLocked(buf->pool_entry);
        }
        std::free(buf);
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
      GuestShmPool* pool = buf ? buf->pool_entry : nullptr;
      if (pool && pool->pixels && buf->offset >= 0 && buf->height > 0 && buf->stride > 0) {
        if (pool->fd >= 0 && !pool->used_shadow_ptr) {
          if (pool->mapped_ptr != nullptr && pool->mapped_size >= pool->size) {
            std::memcpy(pool->pixels, pool->mapped_ptr, pool->size);
          } else {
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
        }
        const size_t off = static_cast<size_t>(buf->offset);
        const size_t buf_h = static_cast<size_t>(buf->height);
        const size_t buf_s = static_cast<size_t>(buf->stride);
        if (buf_s > 0 && buf_h <= (std::numeric_limits<size_t>::max)() / buf_s) {
          const size_t byte_size = buf_h * buf_s;
          if (off <= pool->size && byte_size <= pool->size - off) {
            if (buf->format == 1u && buf->width > 0 &&
                static_cast<uint64_t>(buf->stride) >= static_cast<uint64_t>(buf->width) * 4u) {
            for (int32_t row = 0; row < buf->height; ++row) {
              auto* row_px = reinterpret_cast<uint32_t*>(
                  pool->pixels + static_cast<size_t>(buf->offset) +
                  static_cast<size_t>(row) * static_cast<size_t>(buf->stride));
              for (int32_t col = 0; col < buf->width; ++col) {
                row_px[col] |= 0xFF000000u;
              }
            }
          }
            src_addr = reinterpret_cast<uint64_t>(pool->pixels + buf->offset);
            w = buf->width;
            h = buf->height;
            stride = buf->stride;
            format = buf->format;
          }
        }
      }
    }
    if (WlDebugEnabled()) {
      std::fprintf(stderr, "[fex-wl] wl_surface_commit w=%d h=%d has_buf=%d\n", w, h, src_addr != 0 ? 1 : 0);
    }
    if (src_addr != 0) {
      (void)fexfn_pack_FEXWasmWaylandUploadSurfacePixels(surface, src_addr, w, h, stride, format);
      if (w > 0 && h > 0) {
        NotifySurfaceCommittedWithBuf();
      }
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

struct wl_std_interface {
  const char* name;
  int version;
  int method_count;
  const void* methods;
  int event_count;
  const void* events;
};

struct wl_std_array {
  size_t size;
  size_t alloc;
  void* data;
};

struct wl_message;
struct wl_object;

union wl_argument {
  int32_t i;
  uint32_t u;
  int32_t f;
  const char* s;
  struct wl_object* o;
  uint32_t n;
  struct wl_std_array* a;
  int32_t h;
};

typedef int (*wl_dispatcher_func_t)(const void* implementation, void* target, uint32_t opcode,
                                    const struct wl_message* message, union wl_argument* args);

#define WL_IFACE_DEF(sym, ver) \
  const wl_std_interface sym = {#sym == nullptr ? "" : nullptr, ver, 0, nullptr, 0, nullptr}

extern const wl_std_interface wl_display_interface = {"wl_display", 1, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_registry_interface = {"wl_registry", 1, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_callback_interface = {"wl_callback", 1, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_compositor_interface = {"wl_compositor", 4, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_shm_pool_interface = {"wl_shm_pool", 1, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_shm_interface = {"wl_shm", 1, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_buffer_interface = {"wl_buffer", 1, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_data_offer_interface = {"wl_data_offer", 3, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_data_source_interface = {"wl_data_source", 3, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_data_device_interface = {"wl_data_device", 3, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_data_device_manager_interface = {"wl_data_device_manager", 3, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_shell_interface = {"wl_shell", 1, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_shell_surface_interface = {"wl_shell_surface", 1, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_surface_interface = {"wl_surface", 4, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_seat_interface = {"wl_seat", 5, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_pointer_interface = {"wl_pointer", 5, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_keyboard_interface = {"wl_keyboard", 5, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_touch_interface = {"wl_touch", 5, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_output_interface = {"wl_output", 4, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_region_interface = {"wl_region", 1, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_subcompositor_interface = {"wl_subcompositor", 1, 0, nullptr, 0, nullptr};
extern const wl_std_interface wl_subsurface_interface = {"wl_subsurface", 1, 0, nullptr, 0, nullptr};

} // extern "C"

namespace {

enum GuestProxyKind {
  PROXY_DISPLAY = 1,
  PROXY_REGISTRY,
  PROXY_CALLBACK,
  PROXY_COMPOSITOR,
  PROXY_SURFACE,
  PROXY_REGION,
  PROXY_SHM,
  PROXY_SHM_POOL,
  PROXY_BUFFER,
  PROXY_SEAT,
  PROXY_POINTER,
  PROXY_KEYBOARD,
  PROXY_TOUCH,
  PROXY_OUTPUT,
  PROXY_SUBCOMPOSITOR,
  PROXY_SUBSURFACE,
  PROXY_DATA_DEVICE_MANAGER,
  PROXY_DATA_DEVICE,
  PROXY_DATA_SOURCE,
  PROXY_DATA_OFFER,
  PROXY_XDG_WM_BASE,
  PROXY_XDG_SURFACE,
  PROXY_XDG_TOPLEVEL,
  PROXY_XDG_POSITIONER,
  PROXY_XDG_POPUP,
  PROXY_VIEWPORTER,
  PROXY_VIEWPORT,
  PROXY_XDG_OUTPUT_MANAGER,
  PROXY_XDG_OUTPUT,
};

struct GuestWlProxy {
  uint32_t magic;
  uint32_t id;
  uint32_t version;
  GuestProxyKind kind;
  void* handle;
  void (**listener)(void);
  wl_dispatcher_func_t dispatcher;
  const void* dispatcher_impl;
  void* user_data;
  const char* const* tag;
  ::wl_event_queue* queue;
  wl_display* real_display;
  GuestWlProxy* parent_surface;
  GuestWlProxy* parent_output;
  GuestWlProxy* child_toplevel;
  GuestWlProxy* attached_buffer;
  GuestWlProxy* last_committed_buffer;
  GuestWlProxy* keyboard_entered_surface;
  GuestWlProxy* pointer_entered_surface;
  bool is_wrapper;
  bool configured_sent;
  bool done_pending;
  bool globals_sent;
  bool seat_info_pending;
  bool keymap_pending;
  bool output_info_pending;
  bool xdg_output_info_pending;
  bool shm_formats_pending;
  bool release_pending;
  bool has_pending_damage;
  bool pointer_entered;
  bool keyboard_entered;
  int32_t preferred_width;
  int32_t preferred_height;
  int32_t last_pointer_fixed_x;
  int32_t last_pointer_fixed_y;
  uint32_t mods_depressed;
  bool pipe_armed;
  bool get_fd_logged;
  bool surface_committed_with_buf;
  bool wake_thread_started;
  volatile uint32_t wake_stop;
  volatile uint32_t wake_burst_ticks;
  pthread_t wake_thread;
  int pipe_fds[2];
  int wake_event_fd;
  int wake_timer_fd;
};

constexpr uint32_t kGuestProxyMagic = 0x574C5058u;
GuestWlProxy** g_proxies = nullptr;
size_t g_proxy_count = 0;
uint32_t g_next_proxy_id = 1;
uint32_t g_next_serial = 1;

GuestWlProxy* FindProxyLocked(const void* p) noexcept {
  if (!p) return nullptr;
  for (size_t i = 0; i < g_proxy_count; ++i) {
    if (g_proxies[i] == p) return g_proxies[i];
  }
  return nullptr;
}

GuestWlProxy* AllocProxy(GuestProxyKind kind, void* handle, uint32_t version, wl_display* real_disp) noexcept {
  auto* px = static_cast<GuestWlProxy*>(std::calloc(1, sizeof(GuestWlProxy)));
  if (!px) return nullptr;
  px->magic = kGuestProxyMagic;
  px->kind = kind;
  px->handle = handle;
  px->version = version ? version : 1u;
  px->real_display = real_disp;
  px->pipe_fds[0] = -1;
  px->pipe_fds[1] = -1;
  px->wake_event_fd = -1;
  px->wake_timer_fd = -1;
  MutexGuard lock(&g_wl_guest_mutex);
  px->id = g_next_proxy_id++;
  if (!AppendEntry(&g_proxies, &g_proxy_count, px)) {
    std::free(px);
    return nullptr;
  }
  return px;
}

template <typename EntryT>
void RemoveEntriesByData(EntryT** entries, size_t* count, const void* data) noexcept {
  for (size_t i = 0; i < *count;) {
    if (entries[i] && entries[i]->data == data) {
      std::free(entries[i]);
      entries[i] = entries[*count - 1];
      --(*count);
    } else {
      ++i;
    }
  }
}

void RemoveProxy(GuestWlProxy* px) noexcept {
  if (!px) return;
  bool join_wake = false;
  pthread_t wake_tid{};
  {
    MutexGuard lock(&g_wl_guest_mutex);
    for (size_t i = 0; i < g_proxy_count; ++i) {
      if (g_proxies[i] == px) {
        g_proxies[i] = g_proxies[g_proxy_count - 1];
        --g_proxy_count;
        break;
      }
    }
    for (size_t i = 0; i < g_proxy_count; ++i) {
      GuestWlProxy* other = g_proxies[i];
      if (!other) continue;
      if (other->attached_buffer == px) other->attached_buffer = nullptr;
      if (other->last_committed_buffer == px) other->last_committed_buffer = nullptr;
      if (other->parent_surface == px) other->parent_surface = nullptr;
      if (other->parent_output == px) other->parent_output = nullptr;
      if (other->child_toplevel == px) other->child_toplevel = nullptr;
      if (other->keyboard_entered_surface == px) {
        other->keyboard_entered_surface = nullptr;
        other->keyboard_entered = false;
      }
      if (other->pointer_entered_surface == px) {
        other->pointer_entered_surface = nullptr;
        other->pointer_entered = false;
      }
    }
    if (px->kind == PROXY_REGISTRY) {
      RemoveEntriesByData(g_registries, &g_registry_count, px);
    } else if (px->kind == PROXY_KEYBOARD) {
      RemoveEntriesByData(g_keyboards, &g_keyboard_count, px);
    } else if (px->kind == PROXY_POINTER) {
      RemoveEntriesByData(g_pointers, &g_pointer_count, px);
    } else if (px->kind == PROXY_XDG_TOPLEVEL) {
      for (size_t i = 0; i < g_toplevel_count;) {
        if (g_toplevels[i] &&
            (g_toplevels[i]->data == px ||
             (px->handle && g_toplevels[i]->toplevel == static_cast<xdg_toplevel*>(px->handle)))) {
          std::free(g_toplevels[i]);
          g_toplevels[i] = g_toplevels[g_toplevel_count - 1];
          --g_toplevel_count;
        } else {
          ++i;
        }
      }
    } else if (px->kind == PROXY_SURFACE && px->handle && !px->is_wrapper) {
      auto* surf = static_cast<wl_surface*>(px->handle);
      for (size_t i = 0; i < g_attach_count;) {
        if (g_attaches[i] && g_attaches[i]->surface == surf) {
          std::free(g_attaches[i]);
          g_attaches[i] = g_attaches[g_attach_count - 1];
          --g_attach_count;
        } else {
          ++i;
        }
      }
    }
    if (px->wake_thread_started) {
      __atomic_store_n(&px->wake_stop, 1u, __ATOMIC_RELEASE);
      join_wake = true;
      wake_tid = px->wake_thread;
      px->wake_thread_started = false;
    }
  }
  if (join_wake) {
    (void)::pthread_join(wake_tid, nullptr);
  }
  if (px->pipe_fds[0] >= 0) ::close(px->pipe_fds[0]);
  if (px->pipe_fds[1] >= 0) ::close(px->pipe_fds[1]);
  if (px->wake_event_fd >= 0) ::close(px->wake_event_fd);
  if (px->wake_timer_fd >= 0) ::close(px->wake_timer_fd);
  std::free(px);
}

wl_display* UnwrapDisplay(wl_display* dpy) noexcept {
  MutexGuard lock(&g_wl_guest_mutex);
  GuestWlProxy* px = FindProxyLocked(dpy);
  return px ? px->real_display : dpy;
}

void ForwardRegistryGlobal(void* data, wl_registry*, uint32_t name, const char* iface, uint32_t ver) {
  auto* px = static_cast<GuestWlProxy*>(data);
  if (px && px->listener && px->listener[0]) {
    using Fn = void (*)(void*, void*, uint32_t, const char*, uint32_t);
    reinterpret_cast<Fn>(px->listener[0])(px->user_data, px, name, iface, ver);
  }
}

void ForwardRegistryRemove(void* data, wl_registry*, uint32_t name) {
  auto* px = static_cast<GuestWlProxy*>(data);
  if (px && px->listener && px->listener[1]) {
    using Fn = void (*)(void*, void*, uint32_t);
    reinterpret_cast<Fn>(px->listener[1])(px->user_data, px, name);
  }
}

GuestWlProxy* FindActiveSurfaceLocked(wl_display* real_disp) noexcept;
uint32_t NextSerial() noexcept;
uint32_t NextInputTimestamp(uint32_t raw_time) noexcept;

static void EmitKeyboardFocusTransition(GuestWlProxy* kb, GuestWlProxy* leave_surf,
                                        GuestWlProxy* enter_surf, uint32_t serial) noexcept {
  if (!kb || !kb->listener) return;
  if (leave_surf && kb->listener[2]) {
    using KbLeaveFn = void (*)(void*, void*, uint32_t, void*);
    reinterpret_cast<KbLeaveFn>(kb->listener[2])(kb->user_data, kb, serial, leave_surf);
  }
  if (enter_surf) {
    if (kb->listener[1]) {
      wl_std_array empty_keys{0, 0, nullptr};
      using KbEnterFn = void (*)(void*, void*, uint32_t, void*, wl_std_array*);
      reinterpret_cast<KbEnterFn>(kb->listener[1])(
          kb->user_data, kb, serial, enter_surf, &empty_keys);
    }
    if (kb->listener[4]) {
      using KbModFn = void (*)(void*, void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
      reinterpret_cast<KbModFn>(kb->listener[4])(
          kb->user_data, kb, serial, kb->mods_depressed, 0u, 0u, 0u);
    }
  }
}

static void SyncKeyboardFocus(GuestWlProxy* kb, uint32_t serial) noexcept {
  GuestWlProxy* leave_surf = nullptr;
  GuestWlProxy* enter_surf = nullptr;
  {
    MutexGuard lock(&g_wl_guest_mutex);
    GuestWlProxy* active_surf = FindActiveSurfaceLocked(kb->real_display);
    if (kb->keyboard_entered_surface != active_surf) {
      leave_surf = FindProxyLocked(kb->keyboard_entered_surface);
      kb->keyboard_entered_surface = active_surf;
      kb->keyboard_entered = (active_surf != nullptr);
      enter_surf = active_surf;
    }
  }
  if (leave_surf || enter_surf) {
    static uint32_t kb_focus_dbg_count = 0;
    if (WlDebugEnabled() && kb_focus_dbg_count < 20u) {
      ++kb_focus_dbg_count;
      std::fprintf(stderr, "[fex-wl] SyncKeyboardFocus leave=%p enter=%p listener1=%d\n",
                   static_cast<void*>(leave_surf), static_cast<void*>(enter_surf),
                   (kb->listener && kb->listener[1]) ? 1 : 0);
    }
    EmitKeyboardFocusTransition(kb, leave_surf, enter_surf, serial ? serial : NextSerial());
  }
}

void SendMinimalXkbKeymap(GuestWlProxy* px) noexcept;

void ForwardKeyboardKey(void* data, wl_keyboard*, uint32_t serial, uint32_t time, uint32_t key, uint32_t state) {
  auto* px = static_cast<GuestWlProxy*>(data);
  if (!px || !px->listener) return;
  bool need_keymap = false;
  {
    MutexGuard lock(&g_wl_guest_mutex);
    if (px->keymap_pending && px->listener && px->listener[0]) {
      px->keymap_pending = false;
      need_keymap = true;
    }
  }
  if (need_keymap) {
    SendMinimalXkbKeymap(px);
  }
  const uint32_t use_serial = serial ? serial : NextSerial();
  SyncKeyboardFocus(px, use_serial);
  const uint32_t event_time = NextInputTimestamp(time);
  uint32_t norm_key = key;
  if (norm_key == 27u || norm_key == 0xff1bu) {
    norm_key = 1u;
  }
  uint32_t mod_bit = 0u;
  if (norm_key == 42u || norm_key == 54u) {
    mod_bit = 1u; // Shift
  } else if (norm_key == 29u || norm_key == 97u) {
    mod_bit = 4u; // Control
  } else if (norm_key == 56u || norm_key == 100u) {
    mod_bit = 8u; // Mod1 (Alt)
  }
  static uint32_t kbd_dbg_count = 0;
  if (WlDebugEnabled() && kbd_dbg_count < 20u) {
    ++kbd_dbg_count;
    std::fprintf(stderr, "[fex-wl] ForwardKeyboardKey key=%u state=%u\n", norm_key, state);
  }
  if (px->listener[3]) {
    using Fn = void (*)(void*, void*, uint32_t, uint32_t, uint32_t, uint32_t);
    reinterpret_cast<Fn>(px->listener[3])(px->user_data, px, use_serial, event_time, norm_key, state);
  }
  if (mod_bit != 0u) {
    if (state != 0u) {
      px->mods_depressed |= mod_bit;
    } else {
      px->mods_depressed &= ~mod_bit;
    }
    if (px->listener[4]) {
      using ModFn = void (*)(void*, void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
      reinterpret_cast<ModFn>(px->listener[4])(px->user_data, px, use_serial, px->mods_depressed, 0u, 0u, 0u);
    }
  }
}

void SendMinimalXkbKeymap(GuestWlProxy* px) noexcept {
  if (!px || !px->listener || !px->listener[0]) {
    return;
  }
  static const char kMinimalXkbKeymap[] =
      "xkb_keymap {\n"
      "  xkb_keycodes {\n"
      "    minimum = 8; maximum = 255;\n"
      "    <ESC> = 9; <AE01> = 10; <AE02> = 11; <AE03> = 12; <AE04> = 13; <AE05> = 14;\n"
      "    <AE06> = 15; <AE07> = 16; <AE08> = 17; <AE09> = 18; <AE10> = 19; <AE11> = 20;\n"
      "    <AE12> = 21; <BKSP> = 22; <TAB> = 23;\n"
      "    <AD01> = 24; <AD02> = 25; <AD03> = 26; <AD04> = 27; <AD05> = 28; <AD06> = 29;\n"
      "    <AD07> = 30; <AD08> = 31; <AD09> = 32; <AD10> = 33; <AD11> = 34; <AD12> = 35;\n"
      "    <RTRN> = 36; <LCTL> = 37;\n"
      "    <AC01> = 38; <AC02> = 39; <AC03> = 40; <AC04> = 41; <AC05> = 42; <AC06> = 43;\n"
      "    <AC07> = 44; <AC08> = 45; <AC09> = 46; <AC10> = 47; <AC11> = 48; <TLDE> = 49;\n"
      "    <LFSH> = 50; <BKSL> = 51;\n"
      "    <AB01> = 52; <AB02> = 53; <AB03> = 54; <AB04> = 55; <AB05> = 56; <AB06> = 57;\n"
      "    <AB07> = 58; <AB08> = 59; <AB09> = 60; <AB10> = 61; <RTSH> = 62;\n"
      "    <LALT> = 64; <SPCE> = 65;\n"
      "    <UP> = 111; <LEFT> = 113; <RGHT> = 114; <DOWN> = 116;\n"
      "  };\n"
      "  xkb_types {\n"
      "    virtual_modifiers Alt;\n"
      "    type \"ONE_LEVEL\" { modifiers = none; };\n"
      "    type \"TWO_LEVEL\" { modifiers = Shift; map[Shift] = Level2; };\n"
      "  };\n"
      "  xkb_compatibility { interpret Any { action = NoAction(); }; };\n"
      "  xkb_symbols {\n"
      "    key <ESC> { [ Escape ] };\n"
      "    key <AE01> { type=\"TWO_LEVEL\", [ 1, exclam ] };\n"
      "    key <AE02> { type=\"TWO_LEVEL\", [ 2, at ] };\n"
      "    key <AE03> { type=\"TWO_LEVEL\", [ 3, numbersign ] };\n"
      "    key <AE04> { type=\"TWO_LEVEL\", [ 4, dollar ] };\n"
      "    key <AE05> { type=\"TWO_LEVEL\", [ 5, percent ] };\n"
      "    key <AE06> { type=\"TWO_LEVEL\", [ 6, asciicircum ] };\n"
      "    key <AE07> { type=\"TWO_LEVEL\", [ 7, ampersand ] };\n"
      "    key <AE08> { type=\"TWO_LEVEL\", [ 8, asterisk ] };\n"
      "    key <AE09> { type=\"TWO_LEVEL\", [ 9, parenleft ] };\n"
      "    key <AE10> { type=\"TWO_LEVEL\", [ 0, parenright ] };\n"
      "    key <AE11> { type=\"TWO_LEVEL\", [ minus, underscore ] };\n"
      "    key <AE12> { type=\"TWO_LEVEL\", [ equal, plus ] };\n"
      "    key <BKSP> { [ BackSpace ] };\n"
      "    key <TAB>  { type=\"TWO_LEVEL\", [ Tab, ISO_Left_Tab ] };\n"
      "    key <AD01> { type=\"TWO_LEVEL\", [ q, Q ] };\n"
      "    key <AD02> { type=\"TWO_LEVEL\", [ w, W ] };\n"
      "    key <AD03> { type=\"TWO_LEVEL\", [ e, E ] };\n"
      "    key <AD04> { type=\"TWO_LEVEL\", [ r, R ] };\n"
      "    key <AD05> { type=\"TWO_LEVEL\", [ t, T ] };\n"
      "    key <AD06> { type=\"TWO_LEVEL\", [ y, Y ] };\n"
      "    key <AD07> { type=\"TWO_LEVEL\", [ u, U ] };\n"
      "    key <AD08> { type=\"TWO_LEVEL\", [ i, I ] };\n"
      "    key <AD09> { type=\"TWO_LEVEL\", [ o, O ] };\n"
      "    key <AD10> { type=\"TWO_LEVEL\", [ p, P ] };\n"
      "    key <AD11> { type=\"TWO_LEVEL\", [ bracketleft, braceleft ] };\n"
      "    key <AD12> { type=\"TWO_LEVEL\", [ bracketright, braceright ] };\n"
      "    key <RTRN> { [ Return ] };\n"
      "    key <LCTL> { [ Control_L ] };\n"
      "    key <AC01> { type=\"TWO_LEVEL\", [ a, A ] };\n"
      "    key <AC02> { type=\"TWO_LEVEL\", [ s, S ] };\n"
      "    key <AC03> { type=\"TWO_LEVEL\", [ d, D ] };\n"
      "    key <AC04> { type=\"TWO_LEVEL\", [ f, F ] };\n"
      "    key <AC05> { type=\"TWO_LEVEL\", [ g, G ] };\n"
      "    key <AC06> { type=\"TWO_LEVEL\", [ h, H ] };\n"
      "    key <AC07> { type=\"TWO_LEVEL\", [ j, J ] };\n"
      "    key <AC08> { type=\"TWO_LEVEL\", [ k, K ] };\n"
      "    key <AC09> { type=\"TWO_LEVEL\", [ l, L ] };\n"
      "    key <AC10> { type=\"TWO_LEVEL\", [ semicolon, colon ] };\n"
      "    key <AC11> { type=\"TWO_LEVEL\", [ apostrophe, quotedbl ] };\n"
      "    key <TLDE> { type=\"TWO_LEVEL\", [ grave, asciitilde ] };\n"
      "    key <LFSH> { [ Shift_L ] };\n"
      "    key <BKSL> { type=\"TWO_LEVEL\", [ backslash, bar ] };\n"
      "    key <AB01> { type=\"TWO_LEVEL\", [ z, Z ] };\n"
      "    key <AB02> { type=\"TWO_LEVEL\", [ x, X ] };\n"
      "    key <AB03> { type=\"TWO_LEVEL\", [ c, C ] };\n"
      "    key <AB04> { type=\"TWO_LEVEL\", [ v, V ] };\n"
      "    key <AB05> { type=\"TWO_LEVEL\", [ b, B ] };\n"
      "    key <AB06> { type=\"TWO_LEVEL\", [ n, N ] };\n"
      "    key <AB07> { type=\"TWO_LEVEL\", [ m, M ] };\n"
      "    key <AB08> { type=\"TWO_LEVEL\", [ comma, less ] };\n"
      "    key <AB09> { type=\"TWO_LEVEL\", [ period, greater ] };\n"
      "    key <AB10> { type=\"TWO_LEVEL\", [ slash, question ] };\n"
      "    key <RTSH> { [ Shift_R ] };\n"
      "    key <LALT> { [ Alt_L ] };\n"
      "    key <SPCE> { [ space ] };\n"
      "    key <UP>   { [ Up ] };\n"
      "    key <LEFT> { [ Left ] };\n"
      "    key <RGHT> { [ Right ] };\n"
      "    key <DOWN> { [ Down ] };\n"
      "    modifier_map Shift { <LFSH>, <RTSH> };\n"
      "    modifier_map Control { <LCTL> };\n"
      "    modifier_map Mod1 { <LALT> };\n"
      "  };\n"
      "};\n";
  const size_t map_size = sizeof(kMinimalXkbKeymap);
  int fd = ::memfd_create("fex-xkb-keymap", MFD_CLOEXEC);
  if (fd < 0) {
    return;
  }
  size_t written = 0;
  while (written < map_size) {
    const ssize_t n = ::write(fd, kMinimalXkbKeymap + written, map_size - written);
    if (n <= 0) break;
    written += static_cast<size_t>(n);
  }
  ::lseek(fd, 0, SEEK_SET);
  using KeymapFn = void (*)(void*, void*, uint32_t, int32_t, uint32_t);
  reinterpret_cast<KeymapFn>(px->listener[0])(px->user_data, px, 1u, fd, static_cast<uint32_t>(map_size));
}

GuestWlProxy* FindActiveSurfaceLocked(wl_display* real_disp) noexcept {
  GuestWlProxy* tier1_committed_tl = nullptr;
  GuestWlProxy* tier1_tl = nullptr;
  GuestWlProxy* tier1_any = nullptr;
  for (size_t i = 0; i < g_proxy_count; ++i) {
    GuestWlProxy* xs = g_proxies[i];
    if (xs && xs->real_display == real_disp && xs->kind == PROXY_XDG_SURFACE && xs->parent_surface) {
      GuestWlProxy* ps = FindProxyLocked(xs->parent_surface);
      if (ps && ps->real_display == real_disp && ps->kind == PROXY_SURFACE) {
        const bool has_tl = (xs->child_toplevel != nullptr && FindProxyLocked(xs->child_toplevel) != nullptr);
        const bool has_buf = (ps->last_committed_buffer != nullptr);
        if (has_tl && has_buf && (!tier1_committed_tl || ps->id > tier1_committed_tl->id)) {
          tier1_committed_tl = ps;
        } else if (has_tl && (!tier1_tl || ps->id > tier1_tl->id)) {
          tier1_tl = ps;
        } else if (!tier1_any || ps->id > tier1_any->id) {
          tier1_any = ps;
        }
      }
    }
  }
  if (tier1_committed_tl) return tier1_committed_tl;
  if (tier1_tl) return tier1_tl;
  if (tier1_any) return tier1_any;

  GuestWlProxy* tier2 = nullptr;
  GuestWlProxy* tier3 = nullptr;
  for (size_t i = 0; i < g_proxy_count; ++i) {
    GuestWlProxy* p = g_proxies[i];
    if (p && p->real_display == real_disp && p->kind == PROXY_SURFACE) {
      if (!tier3 || p->id > tier3->id) {
        tier3 = p;
      }
      GuestSurfaceAttach* attach = FindAttachLocked(static_cast<wl_surface*>(p->handle));
      GuestBuffer* buf = attach ? FindBufferLocked(attach->buffer) : nullptr;
      if (buf && buf->width >= 64 && buf->height >= 64 && (!tier2 || p->id > tier2->id)) {
        tier2 = p;
      }
    }
  }
  return tier2 ? tier2 : tier3;
}

uint32_t NextSerial() noexcept {
  MutexGuard lock(&g_wl_guest_mutex);
  return g_next_serial++;
}

uint32_t g_last_input_timestamp = 0;

uint32_t NextInputTimestamp(uint32_t raw_time) noexcept {
  MutexGuard lock(&g_wl_guest_mutex);
  uint32_t ts = raw_time;
  if (ts == 0u || ts <= g_last_input_timestamp) {
    ts = g_last_input_timestamp + 1u;
    if (ts == 0u) {
      ts = 1u;
    }
  }
  g_last_input_timestamp = ts;
  return ts;
}

static void SyncPointerFocus(GuestWlProxy* px, uint32_t serial, int32_t fixed_x, int32_t fixed_y) {
  GuestWlProxy* surf = nullptr;
  GuestWlProxy* old_surf = nullptr;
  {
    MutexGuard lock(&g_wl_guest_mutex);
    surf = FindActiveSurfaceLocked(px->real_display);
    if (px->pointer_entered_surface != surf) {
      old_surf = FindProxyLocked(px->pointer_entered_surface);
      px->pointer_entered_surface = surf;
      px->pointer_entered = (surf != nullptr);
    } else {
      surf = nullptr;
    }
  }
  if (old_surf && px->listener[1]) {
    using LeaveFn = void (*)(void*, void*, uint32_t, void*);
    reinterpret_cast<LeaveFn>(px->listener[1])(px->user_data, px, serial, old_surf);
  }
  if (surf && px->listener[0]) {
    static uint32_t ptr_focus_dbg_count = 0;
    if (WlDebugEnabled() && ptr_focus_dbg_count < 20u) {
      ++ptr_focus_dbg_count;
      std::fprintf(stderr, "[fex-wl] SyncPointerFocus enter=%p x=%d y=%d\n",
                   static_cast<void*>(surf), fixed_x >> 8, fixed_y >> 8);
    }
    using EnterFn = void (*)(void*, void*, uint32_t, void*, int32_t, int32_t);
    reinterpret_cast<EnterFn>(px->listener[0])(px->user_data, px, serial, surf, fixed_x, fixed_y);
  }
}

void ForwardPointerMotion(void* data, wl_pointer*, uint32_t time, int32_t x, int32_t y) {
  auto* px = static_cast<GuestWlProxy*>(data);
  if (!px || !px->listener) return;
  const int32_t fixed_x = x << 8;
  const int32_t fixed_y = y << 8;
  px->last_pointer_fixed_x = fixed_x;
  px->last_pointer_fixed_y = fixed_y;
  const uint32_t event_time = NextInputTimestamp(time);
  SyncPointerFocus(px, NextSerial(), fixed_x, fixed_y);
  static uint32_t mot_dbg_count = 0;
  if (WlDebugEnabled() && mot_dbg_count < 20u) {
    ++mot_dbg_count;
    std::fprintf(stderr, "[fex-wl] ForwardPointerMotion x=%d y=%d listener2=%d\n",
                 x, y, px->listener[2] ? 1 : 0);
  }
  if (px->listener[2]) {
    using Fn = void (*)(void*, void*, uint32_t, int32_t, int32_t);
    reinterpret_cast<Fn>(px->listener[2])(px->user_data, px, event_time, fixed_x, fixed_y);
  }
  if (px->version >= 5u && px->listener[5]) {
    using FrameFn = void (*)(void*, void*);
    reinterpret_cast<FrameFn>(px->listener[5])(px->user_data, px);
  }
}

void ForwardPointerButton(void* data, wl_pointer*, uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
  auto* px = static_cast<GuestWlProxy*>(data);
  if (!px || !px->listener) return;
  const uint32_t use_serial = serial ? serial : NextSerial();
  const uint32_t event_time = NextInputTimestamp(time);
  SyncPointerFocus(px, use_serial, px->last_pointer_fixed_x, px->last_pointer_fixed_y);
  if (state == 1u) {
    GuestWlProxy* kb_target = nullptr;
    GuestWlProxy* kb_leave = nullptr;
    GuestWlProxy* kb_enter = nullptr;
    bool need_kb_keymap = false;
    {
      MutexGuard lock(&g_wl_guest_mutex);
      GuestWlProxy* ptr_surf = FindProxyLocked(px->pointer_entered_surface);
      if (!ptr_surf) {
        ptr_surf = FindActiveSurfaceLocked(px->real_display);
      }
      if (ptr_surf) {
        for (size_t i = 0; i < g_proxy_count; ++i) {
          GuestWlProxy* k = g_proxies[i];
          if (k && k->real_display == px->real_display && k->kind == PROXY_KEYBOARD && k->listener &&
              k->keyboard_entered_surface != ptr_surf) {
            kb_target = k;
            kb_leave = FindProxyLocked(k->keyboard_entered_surface);
            k->keyboard_entered_surface = ptr_surf;
            k->keyboard_entered = true;
            kb_enter = ptr_surf;
            if (k->keymap_pending && k->listener[0]) {
              k->keymap_pending = false;
              need_kb_keymap = true;
            }
            break;
          }
        }
      }
    }
    if (kb_target && need_kb_keymap) {
      SendMinimalXkbKeymap(kb_target);
    }
    if (kb_target && (kb_leave || kb_enter)) {
      EmitKeyboardFocusTransition(kb_target, kb_leave, kb_enter, use_serial);
    }
  }
  uint32_t mapped_button = button;
  if (mapped_button == 1u) {
    mapped_button = 272u; // BTN_LEFT
  } else if (mapped_button == 2u) {
    mapped_button = 274u; // BTN_MIDDLE
  } else if (mapped_button == 3u) {
    mapped_button = 273u; // BTN_RIGHT
  }
  static uint32_t btn_dbg_count = 0;
  if (WlDebugEnabled() && btn_dbg_count < 20u) {
    ++btn_dbg_count;
    std::fprintf(stderr, "[fex-wl] ForwardPointerButton button=%u state=%u\n", mapped_button, state);
  }
  if (px->listener[3]) {
    using Fn = void (*)(void*, void*, uint32_t, uint32_t, uint32_t, uint32_t);
    reinterpret_cast<Fn>(px->listener[3])(px->user_data, px, use_serial, event_time, mapped_button, state);
  }
  if (px->version >= 5u && px->listener[5]) {
    using FrameFn = void (*)(void*, void*);
    reinterpret_cast<FrameFn>(px->listener[5])(px->user_data, px);
  }
}

void EnsureRegistryGlobalsSent(wl_display* real_disp) noexcept {
  bool need_roundtrip = false;
  {
    MutexGuard lock(&g_wl_guest_mutex);
    for (size_t i = 0; i < g_proxy_count; ++i) {
      GuestWlProxy* p = g_proxies[i];
      if (p && p->real_display == real_disp && p->kind == PROXY_REGISTRY && p->listener && !p->globals_sent) {
        p->globals_sent = true;
        need_roundtrip = true;
      }
    }
  }
  if (need_roundtrip) {
    (void)fex_wl_display_roundtrip(real_disp);
  }
}

static void EmitXdgOutputEvents(GuestWlProxy* xdg_out) noexcept {
  if (!xdg_out || !xdg_out->listener) return;
  if (xdg_out->listener[0]) {
    using PosFn = void (*)(void*, void*, int32_t, int32_t);
    reinterpret_cast<PosFn>(xdg_out->listener[0])(xdg_out->user_data, xdg_out, 0, 0);
  }
  if (xdg_out->listener[1]) {
    using SizeFn = void (*)(void*, void*, int32_t, int32_t);
    reinterpret_cast<SizeFn>(xdg_out->listener[1])(xdg_out->user_data, xdg_out, 640, 480);
  }
  if (xdg_out->version >= 2u && xdg_out->listener[3]) {
    using NameFn = void (*)(void*, void*, const char*);
    reinterpret_cast<NameFn>(xdg_out->listener[3])(xdg_out->user_data, xdg_out, "FEX-0");
  }
  if (xdg_out->version >= 2u && xdg_out->listener[4]) {
    using DescFn = void (*)(void*, void*, const char*);
    reinterpret_cast<DescFn>(xdg_out->listener[4])(xdg_out->user_data, xdg_out, "FEX WebGPU Display");
  }
  if (xdg_out->version < 3u && xdg_out->listener[2]) {
    using DoneFn = void (*)(void*, void*);
    reinterpret_cast<DoneFn>(xdg_out->listener[2])(xdg_out->user_data, xdg_out);
  }
}

void FlushPendingGuestEvents(wl_display* real_disp) noexcept {
  for (;;) {
    GuestWlProxy* cb = nullptr;
    GuestWlProxy* xs = nullptr;
    GuestWlProxy* seat = nullptr;
    GuestWlProxy* kb = nullptr;
    GuestWlProxy* kb_enter = nullptr;
    GuestWlProxy* kb_leave_surf = nullptr;
    GuestWlProxy* kb_enter_surf = nullptr;
    GuestWlProxy* out = nullptr;
    GuestWlProxy* xdg_child = nullptr;
    GuestWlProxy* xdg_out = nullptr;
    GuestWlProxy* xdg_parent_out = nullptr;
    GuestWlProxy* shm = nullptr;
    GuestWlProxy* rel = nullptr;
    {
      MutexGuard lock(&g_wl_guest_mutex);
      GuestWlProxy* active_surf = FindActiveSurfaceLocked(real_disp);
      for (size_t i = 0; i < g_proxy_count; ++i) {
        GuestWlProxy* p = g_proxies[i];
        if (!p || p->real_display != real_disp) continue;
        if (p->kind == PROXY_BUFFER && p->release_pending && p->listener && p->listener[0]) {
          p->release_pending = false;
          rel = p;
          break;
        }
        if (p->kind == PROXY_SHM && p->shm_formats_pending && p->listener && p->listener[0]) {
          p->shm_formats_pending = false;
          shm = p;
          break;
        }
        if (p->kind == PROXY_OUTPUT && p->output_info_pending && p->listener) {
          p->output_info_pending = false;
          out = p;
          for (size_t j = 0; j < g_proxy_count; ++j) {
            GuestWlProxy* c = g_proxies[j];
            if (c && c->real_display == real_disp && c->kind == PROXY_XDG_OUTPUT &&
                c->parent_output == p && c->xdg_output_info_pending && c->listener) {
              c->xdg_output_info_pending = false;
              xdg_child = c;
              break;
            }
          }
          break;
        }
        if (p->kind == PROXY_XDG_OUTPUT && p->xdg_output_info_pending && p->listener) {
          p->xdg_output_info_pending = false;
          xdg_out = p;
          xdg_parent_out = FindProxyLocked(p->parent_output);
          break;
        }
        if (p->kind == PROXY_SEAT && p->seat_info_pending && p->listener) {
          p->seat_info_pending = false;
          seat = p;
          break;
        }
        if (p->kind == PROXY_KEYBOARD && p->keymap_pending && p->listener && p->listener[0]) {
          p->keymap_pending = false;
          kb = p;
          break;
        }
        if (p->kind == PROXY_KEYBOARD && !p->keymap_pending &&
            p->keyboard_entered_surface != active_surf && p->listener) {
          kb_leave_surf = FindProxyLocked(p->keyboard_entered_surface);
          p->keyboard_entered_surface = active_surf;
          p->keyboard_entered = (active_surf != nullptr);
          kb_enter = p;
          kb_enter_surf = active_surf;
          break;
        }
        if (p->kind == PROXY_CALLBACK && p->done_pending && p->listener && p->listener[0]) {
          p->done_pending = false;
          cb = p;
          break;
        }
        if (p->kind == PROXY_XDG_SURFACE && !p->configured_sent && p->listener && p->listener[0]) {
          p->configured_sent = true;
          xs = p;
          break;
        }
      }
    }
    if (rel) {
      if (WlDebugEnabled()) {
        std::fprintf(stderr, "[fex-wl] wl_buffer.release id=%u\n", rel->id);
      }
      using RelFn = void (*)(void*, void*);
      reinterpret_cast<RelFn>(rel->listener[0])(rel->user_data, rel);
      continue;
    }
    if (shm) {
      using ShmFmtFn = void (*)(void*, void*, uint32_t);
      reinterpret_cast<ShmFmtFn>(shm->listener[0])(shm->user_data, shm, 0u);
      reinterpret_cast<ShmFmtFn>(shm->listener[0])(shm->user_data, shm, 1u);
      continue;
    }
    if (out) {
      if (out->listener[0]) {
        using GeoFn = void (*)(void*, void*, int32_t, int32_t, int32_t, int32_t, int32_t,
                               const char*, const char*, int32_t);
        reinterpret_cast<GeoFn>(out->listener[0])(out->user_data, out, 0, 0, 338, 190, 0,
                                                 "FEX", "FEX-Wasm", 0);
      }
      if (out->listener[1]) {
        using ModeFn = void (*)(void*, void*, uint32_t, int32_t, int32_t, int32_t);
        reinterpret_cast<ModeFn>(out->listener[1])(out->user_data, out, 3u, 640, 480, 60000);
      }
      if (out->version >= 2u && out->listener[3]) {
        using ScaleFn = void (*)(void*, void*, int32_t);
        reinterpret_cast<ScaleFn>(out->listener[3])(out->user_data, out, 1);
      }
      if (out->version >= 4u && out->listener[4]) {
        using NameFn = void (*)(void*, void*, const char*);
        reinterpret_cast<NameFn>(out->listener[4])(out->user_data, out, "FEX-0");
      }
      if (out->version >= 4u && out->listener[5]) {
        using DescFn = void (*)(void*, void*, const char*);
        reinterpret_cast<DescFn>(out->listener[5])(out->user_data, out, "FEX WebGPU Display");
      }
      if (xdg_child) {
        EmitXdgOutputEvents(xdg_child);
      }
      if (out->listener[2]) {
        using DoneFn = void (*)(void*, void*);
        reinterpret_cast<DoneFn>(out->listener[2])(out->user_data, out);
      }
      continue;
    }
    if (xdg_out) {
      EmitXdgOutputEvents(xdg_out);
      if (xdg_parent_out && xdg_parent_out->listener && xdg_parent_out->listener[2]) {
        using OutDoneFn = void (*)(void*, void*);
        reinterpret_cast<OutDoneFn>(xdg_parent_out->listener[2])(xdg_parent_out->user_data, xdg_parent_out);
      }
      continue;
    }
    if (seat) {
      if (seat->listener[0]) {
        using CapFn = void (*)(void*, void*, uint32_t);
        reinterpret_cast<CapFn>(seat->listener[0])(seat->user_data, seat, 3u);
      }
      if (seat->version >= 2u && seat->listener[1]) {
        using NameFn = void (*)(void*, void*, const char*);
        reinterpret_cast<NameFn>(seat->listener[1])(seat->user_data, seat, "seat0");
      }
      continue;
    }
    if (kb) {
      SendMinimalXkbKeymap(kb);
      continue;
    }
    if (kb_enter) {
      EmitKeyboardFocusTransition(kb_enter, kb_leave_surf, kb_enter_surf, NextSerial());
      continue;
    }
    if (cb) {
      struct timespec ts{};
      uint32_t cb_ms = 1u;
      if (::clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        const uint64_t ms = static_cast<uint64_t>(ts.tv_sec) * 1000ull +
                            static_cast<uint64_t>(ts.tv_nsec) / 1000000ull;
        cb_ms = static_cast<uint32_t>(ms & 0xffffffffu);
        if (cb_ms == 0u) cb_ms = 1u;
      }
      if (WlDebugEnabled()) {
        std::fprintf(stderr, "[fex-wl] wl_callback.done id=%u ts=%u\n", cb->id, cb_ms);
      }
      using DoneFn = void (*)(void*, void*, uint32_t);
      reinterpret_cast<DoneFn>(cb->listener[0])(cb->user_data, cb, cb_ms);
      continue;
    }
    if (xs) {
      if (WlDebugEnabled()) {
        std::fprintf(stderr, "[fex-wl] xdg_surface.configure id=%u\n", xs->id);
      }
      if (xs->child_toplevel && xs->child_toplevel->listener && xs->child_toplevel->listener[0]) {
        const int32_t def_w = xs->preferred_width > 0 ? xs->preferred_width : 640;
        const int32_t def_h = xs->preferred_height > 0 ? xs->preferred_height : 480;
        uint32_t active_state = 4u; // XDG_TOPLEVEL_STATE_ACTIVATED
        wl_std_array states{sizeof(uint32_t), sizeof(uint32_t), &active_state};
        using TlCfgFn = void (*)(void*, void*, int32_t, int32_t, wl_std_array*);
        reinterpret_cast<TlCfgFn>(xs->child_toplevel->listener[0])(
            xs->child_toplevel->user_data, xs->child_toplevel, def_w, def_h, &states);
      }
      using XsCfgFn = void (*)(void*, void*, uint32_t);
      reinterpret_cast<XsCfgFn>(xs->listener[0])(xs->user_data, xs, 1u);
      continue;
    }
    break;
  }
}

} // namespace

extern "C" {

wl_display* wl_display_connect(const char* name) {
  const char* target = name;
  if (!target || target[0] == '\0') {
    const char* env_disp = std::getenv("WAYLAND_DISPLAY");
    if (env_disp && env_disp[0] != '\0') {
      target = env_disp;
    } else {
      const char* env_sock = std::getenv("WAYLAND_SOCKET");
      if (env_sock && env_sock[0] != '\0') {
        target = "wayland-0";
      } else {
        errno = ENOENT;
        return nullptr;
      }
    }
  }
  wl_display* real_disp = fex_wl_display_connect(target);
  if (!real_disp) return nullptr;
  GuestWlProxy* px = AllocProxy(PROXY_DISPLAY, real_disp, 1, real_disp);
  if (!px) {
    fex_wl_display_disconnect(real_disp);
    return nullptr;
  }
  return reinterpret_cast<wl_display*>(px);
}

wl_display* wl_display_connect_to_fd(int fd) {
  if (fd < 0) {
    errno = EBADF;
    return nullptr;
  }
  return wl_display_connect("wayland-0");
}

int wl_display_get_error(wl_display* display) {
  (void)display;
  return 0;
}

uint32_t wl_display_get_protocol_error(wl_display* display, const struct wl_std_interface** interface, uint32_t* id) {
  (void)display;
  if (interface) *interface = nullptr;
  if (id) *id = 0u;
  return 0u;
}

void wl_display_disconnect(wl_display* display) {
  if (!display) return;
  wl_display* real_disp = UnwrapDisplay(display);
  for (;;) {
    GuestWlProxy* victim = nullptr;
    {
      MutexGuard lock(&g_wl_guest_mutex);
      for (size_t i = 0; i < g_proxy_count; ++i) {
        if (g_proxies[i] && g_proxies[i]->real_display == real_disp) {
          victim = g_proxies[i];
          break;
        }
      }
    }
    if (!victim) break;
    RemoveProxy(victim);
  }
  fex_wl_display_disconnect(real_disp);
}

bool HasPendingGuestEventsLocked(wl_display* real_disp) noexcept {
  GuestWlProxy* active_surf = FindActiveSurfaceLocked(real_disp);
  for (size_t i = 0; i < g_proxy_count; ++i) {
    GuestWlProxy* p = g_proxies[i];
    if (!p || p->real_display != real_disp) continue;
    if (p->kind == PROXY_REGISTRY && p->listener && !p->globals_sent) return true;
    if (p->kind == PROXY_BUFFER && p->release_pending && p->listener && p->listener[0]) return true;
    if (p->kind == PROXY_SHM && p->shm_formats_pending && p->listener && p->listener[0]) return true;
    if (p->kind == PROXY_OUTPUT && p->output_info_pending && p->listener) return true;
    if (p->kind == PROXY_XDG_OUTPUT && p->xdg_output_info_pending && p->listener) return true;
    if (p->kind == PROXY_SEAT && p->seat_info_pending && p->listener) return true;
    if (p->kind == PROXY_KEYBOARD && p->keymap_pending && p->listener && p->listener[0]) return true;
    if (p->kind == PROXY_KEYBOARD && !p->keymap_pending && p->keyboard_entered_surface != active_surf && p->listener) return true;
    if (p->kind == PROXY_CALLBACK && p->done_pending && p->listener && p->listener[0]) return true;
    if (p->kind == PROXY_XDG_SURFACE && !p->configured_sent && p->listener && p->listener[0]) return true;
  }
  return false;
}

void ArmWakePipeLocked(GuestWlProxy* px) noexcept {
  if (!px) return;
  if (px->wake_event_fd >= 0) {
    if (px->pipe_armed) return;
    const uint64_t val = 1u;
    if (::write(px->wake_event_fd, &val, sizeof(val)) == static_cast<ssize_t>(sizeof(val))) {
      px->pipe_armed = true;
    }
    return;
  }
  if (px->wake_timer_fd >= 0) {
    itimerspec its{{0, 50000000}, {0, 1000}};
    (void)::timerfd_settime(px->wake_timer_fd, 0, &its, nullptr);
    px->pipe_armed = true;
    return;
  }
  if (px->pipe_fds[1] < 0 || px->pipe_armed) return;
  const char wake = 'w';
  if (::write(px->pipe_fds[1], &wake, 1) == 1) {
    px->pipe_armed = true;
  }
}

void* PipeWakeThreadEntry(void* arg) noexcept {
  auto* px = static_cast<GuestWlProxy*>(arg);
  uint32_t write_count = 0;
  while (__atomic_load_n(&px->wake_stop, __ATOMIC_ACQUIRE) == 0u) {
    uint32_t burst = __atomic_load_n(&px->wake_burst_ticks, __ATOMIC_ACQUIRE);
    long sleep_ns = 200000000L;
    if (burst > 0u) {
      sleep_ns = 20000000L;
      (void)__atomic_compare_exchange_n(&px->wake_burst_ticks, &burst, burst - 1u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    }
    timespec ts{0, sleep_ns};
    (void)::nanosleep(&ts, nullptr);
    if (__atomic_load_n(&px->wake_stop, __ATOMIC_ACQUIRE) != 0u) {
      break;
    }
    MutexGuard lock(&g_wl_guest_mutex);
    if (!px->pipe_armed) {
      int wake_fd = -1;
      bool wrote = false;
      if (px->wake_event_fd >= 0) {
        wake_fd = px->wake_event_fd;
        const uint64_t val = 1u;
        wrote = (::write(px->wake_event_fd, &val, sizeof(val)) == static_cast<ssize_t>(sizeof(val)));
      } else if (px->pipe_fds[1] >= 0) {
        wake_fd = px->pipe_fds[1];
        const char wake = 'w';
        wrote = (::write(px->pipe_fds[1], &wake, 1) == 1);
      }
      if (wrote) {
        px->pipe_armed = true;
        ++write_count;
        if (WlDebugEnabled() && (write_count == 1u || write_count == 5u)) {
          std::fprintf(stderr, "[fex-wl-guest] PipeWakeThread write #%u fd=%d\n",
                       write_count, wake_fd);
        }
      }
    }
  }
  return nullptr;
}

void EnsurePipeWakeThreadLocked(GuestWlProxy* px) noexcept {
  if (!px || px->wake_timer_fd >= 0 || (px->wake_event_fd < 0 && px->pipe_fds[1] < 0) ||
      !px->surface_committed_with_buf || px->wake_thread_started) {
    return;
  }
  __atomic_store_n(&px->wake_stop, 0u, __ATOMIC_RELEASE);
  if (::pthread_create(&px->wake_thread, nullptr, &PipeWakeThreadEntry, px) == 0) {
    px->wake_thread_started = true;
  }
}

void NotifySurfaceCommittedWithBuf() noexcept {
  MutexGuard lock(&g_wl_guest_mutex);
  for (size_t i = 0; i < g_proxy_count; ++i) {
    GuestWlProxy* disp_px = g_proxies[i];
    if (disp_px && disp_px->kind == PROXY_DISPLAY) {
      disp_px->surface_committed_with_buf = true;
      if (disp_px->wake_event_fd >= 0 || disp_px->pipe_fds[1] >= 0) {
        EnsurePipeWakeThreadLocked(disp_px);
        ArmWakePipeLocked(disp_px);
      }
    }
  }
}

void DrainWakePipeLocked(GuestWlProxy* px) noexcept {
  if (!px) return;
  if (px->wake_event_fd >= 0) {
    uint64_t val = 0;
    while (::read(px->wake_event_fd, &val, sizeof(val)) > 0) {}
    px->pipe_armed = false;
    EnsurePipeWakeThreadLocked(px);
    return;
  }
  if (px->wake_timer_fd >= 0) {
    uint64_t exp = 0;
    while (::read(px->wake_timer_fd, &exp, sizeof(exp)) > 0) {}
    itimerspec its{{0, 50000000}, {0, 50000000}};
    (void)::timerfd_settime(px->wake_timer_fd, 0, &its, nullptr);
    px->pipe_armed = false;
    return;
  }
  if (px->pipe_fds[0] < 0) return;
  char buf[64];
  while (::read(px->pipe_fds[0], buf, sizeof(buf)) > 0) {}
  px->pipe_armed = false;
  EnsurePipeWakeThreadLocked(px);
}

void SyncWakePipe(wl_display* display, bool force_arm) noexcept {
  MutexGuard lock(&g_wl_guest_mutex);
  GuestWlProxy* px = FindProxyLocked(display);
  if (!px || (px->wake_event_fd < 0 && px->wake_timer_fd < 0 && px->pipe_fds[0] < 0)) return;
  if (force_arm || HasPendingGuestEventsLocked(px->real_display)) {
    ArmWakePipeLocked(px);
    EnsurePipeWakeThreadLocked(px);
  } else {
    DrainWakePipeLocked(px);
  }
}

void SyncWakePipeByRealDisplay(wl_display* real_disp) noexcept {
  MutexGuard lock(&g_wl_guest_mutex);
  if (!HasPendingGuestEventsLocked(real_disp)) return;
  for (size_t i = 0; i < g_proxy_count; ++i) {
    GuestWlProxy* p = g_proxies[i];
    if (p && p->real_display == real_disp && p->kind == PROXY_DISPLAY &&
        (p->wake_event_fd >= 0 || p->wake_timer_fd >= 0 || p->pipe_fds[0] >= 0)) {
      ArmWakePipeLocked(p);
    }
  }
}

int wl_display_get_fd(wl_display* display) {
  MutexGuard lock(&g_wl_guest_mutex);
  GuestWlProxy* px = FindProxyLocked(display);
  if (!px) return -1;
  int efd_errno = 0;
  if (px->wake_event_fd < 0 && px->pipe_fds[0] < 0) {
    px->wake_timer_fd = -1;
    px->wake_event_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (px->wake_event_fd < 0) {
      efd_errno = errno;
      if (::pipe2(px->pipe_fds, O_NONBLOCK | O_CLOEXEC) != 0) {
        if (WlDebugEnabled() && !px->get_fd_logged) {
          px->get_fd_logged = true;
          std::fprintf(stderr, "[fex-wl-guest] wl_display_get_fd eventfd=%d errno=%d pipe=%d\n",
                       px->wake_event_fd, efd_errno, px->pipe_fds[0]);
        }
        return -1;
      }
    }
    ArmWakePipeLocked(px);
    EnsurePipeWakeThreadLocked(px);
  }
  if (WlDebugEnabled() && !px->get_fd_logged) {
    px->get_fd_logged = true;
    std::fprintf(stderr, "[fex-wl-guest] wl_display_get_fd eventfd=%d errno=%d pipe=%d\n",
                 px->wake_event_fd, efd_errno, px->pipe_fds[0]);
  }
  return px->wake_event_fd >= 0 ? px->wake_event_fd : px->pipe_fds[0];
}

int wl_display_flush(wl_display* display) {
  if (!display) return -1;
  SyncWakePipe(display, false);
  return 0;
}

int wl_display_prepare_read(wl_display* display) {
  if (!display) {
    errno = EINVAL;
    return -1;
  }
  wl_display* real_disp = UnwrapDisplay(display);
  bool has_pending = false;
  {
    MutexGuard lock(&g_wl_guest_mutex);
    has_pending = HasPendingGuestEventsLocked(real_disp);
  }
  if (has_pending) {
    errno = EAGAIN;
    return -1;
  }
  return 0;
}

struct wl_event_queue {
  wl_display* display;
};

struct wl_event_queue* wl_display_create_queue(wl_display* display) {
  if (!display) return nullptr;
  auto* q = static_cast<struct wl_event_queue*>(std::calloc(1, sizeof(struct wl_event_queue)));
  if (q) {
    q->display = display;
  }
  return q;
}

void wl_event_queue_destroy(struct wl_event_queue* queue) {
  if (!queue) return;
  {
    MutexGuard lock(&g_wl_guest_mutex);
    for (size_t i = 0; i < g_proxy_count; ++i) {
      if (g_proxies[i] && g_proxies[i]->queue == queue) {
        g_proxies[i]->queue = nullptr;
      }
    }
  }
  std::free(queue);
}

int wl_display_prepare_read_queue(wl_display* display, struct wl_event_queue* queue) {
  (void)queue;
  return wl_display_prepare_read(display);
}

int wl_display_read_events(wl_display* display) {
  if (!display) {
    errno = EINVAL;
    return -1;
  }
  wl_display* real_disp = UnwrapDisplay(display);
  bool has_pending = false;
  {
    MutexGuard lock(&g_wl_guest_mutex);
    has_pending = HasPendingGuestEventsLocked(real_disp);
  }
  SyncWakePipe(display, has_pending);
  static uint32_t read_dbg_count = 0;
  if (WlDebugEnabled() && read_dbg_count < 5u) {
    ++read_dbg_count;
    std::fprintf(stderr, "[fex-wl-guest] wl_display_read_events #%u has_pending=%d\n",
                 read_dbg_count, has_pending ? 1 : 0);
  }
  return 0;
}

void wl_display_cancel_read(wl_display* display) {
  (void)display;
}

int wl_display_dispatch_pending(wl_display* display) {
  if (!display) return -1;
  wl_display* real_disp = UnwrapDisplay(display);
  EnsureRegistryGlobalsSent(real_disp);
  FlushPendingGuestEvents(real_disp);
  const int n = fex_wl_display_dispatch(real_disp);
  FlushPendingGuestEvents(real_disp);
  SyncWakePipe(display, n > 0);
  if (n > 0) {
    MutexGuard lock(&g_wl_guest_mutex);
    GuestWlProxy* px = FindProxyLocked(display);
    if (px) {
      __atomic_store_n(&px->wake_burst_ticks, 100u, __ATOMIC_RELEASE);
    }
  }
  static uint32_t disp_dbg_count = 0;
  if (WlDebugEnabled() && (disp_dbg_count < 5u || n > 0)) {
    ++disp_dbg_count;
    std::fprintf(stderr, "[fex-wl-guest] wl_display_dispatch_pending #%u n=%d\n",
                 disp_dbg_count, n);
  }
  return n < 0 ? -1 : n;
}

int wl_display_dispatch(wl_display* display) {
  if (!display) return -1;
  wl_display* real_disp = UnwrapDisplay(display);
  EnsureRegistryGlobalsSent(real_disp);
  FlushPendingGuestEvents(real_disp);
  const int n = fex_wl_display_dispatch(real_disp);
  FlushPendingGuestEvents(real_disp);
  SyncWakePipe(display, n > 0);
  if (n > 0) {
    MutexGuard lock(&g_wl_guest_mutex);
    GuestWlProxy* px = FindProxyLocked(display);
    if (px) {
      __atomic_store_n(&px->wake_burst_ticks, 100u, __ATOMIC_RELEASE);
    }
  }
  return n < 0 ? -1 : n;
}

int wl_display_dispatch_queue_pending(wl_display* display, struct wl_event_queue* queue) {
  (void)queue;
  return wl_display_dispatch_pending(display);
}

int wl_display_dispatch_queue(wl_display* display, struct wl_event_queue* queue) {
  (void)queue;
  return wl_display_dispatch(display);
}

int wl_display_roundtrip(wl_display* display) {
  if (!display) return -1;
  wl_display* real_disp = UnwrapDisplay(display);
  {
    MutexGuard lock(&g_wl_guest_mutex);
    for (size_t i = 0; i < g_proxy_count; ++i) {
      GuestWlProxy* p = g_proxies[i];
      if (p && p->real_display == real_disp && p->kind == PROXY_REGISTRY && p->listener) {
        p->globals_sent = true;
      }
    }
  }
  const int rc = fex_wl_display_roundtrip(real_disp);
  FlushPendingGuestEvents(real_disp);
  SyncWakePipe(display, false);
  return rc < 0 ? -1 : 0;
}

int wl_display_roundtrip_queue(wl_display* display, struct wl_event_queue* queue) {
  (void)queue;
  return wl_display_roundtrip(display);
}

static GuestProxyKind KindFromInterfaceName(const char* name) noexcept {
  if (!name) return PROXY_REGION;
  if (std::strcmp(name, "wl_display") == 0) return PROXY_DISPLAY;
  if (std::strcmp(name, "wl_registry") == 0) return PROXY_REGISTRY;
  if (std::strcmp(name, "wl_callback") == 0) return PROXY_CALLBACK;
  if (std::strcmp(name, "wl_compositor") == 0) return PROXY_COMPOSITOR;
  if (std::strcmp(name, "wl_surface") == 0) return PROXY_SURFACE;
  if (std::strcmp(name, "wl_region") == 0) return PROXY_REGION;
  if (std::strcmp(name, "wl_shm") == 0) return PROXY_SHM;
  if (std::strcmp(name, "wl_shm_pool") == 0) return PROXY_SHM_POOL;
  if (std::strcmp(name, "wl_buffer") == 0) return PROXY_BUFFER;
  if (std::strcmp(name, "wl_seat") == 0) return PROXY_SEAT;
  if (std::strcmp(name, "wl_pointer") == 0) return PROXY_POINTER;
  if (std::strcmp(name, "wl_keyboard") == 0) return PROXY_KEYBOARD;
  if (std::strcmp(name, "wl_touch") == 0) return PROXY_TOUCH;
  if (std::strcmp(name, "wl_output") == 0) return PROXY_OUTPUT;
  if (std::strcmp(name, "zxdg_output_manager_v1") == 0) return PROXY_XDG_OUTPUT_MANAGER;
  if (std::strcmp(name, "zxdg_output_v1") == 0) return PROXY_XDG_OUTPUT;
  if (std::strcmp(name, "wl_subcompositor") == 0) return PROXY_SUBCOMPOSITOR;
  if (std::strcmp(name, "wl_subsurface") == 0) return PROXY_SUBSURFACE;
  if (std::strcmp(name, "wl_data_device_manager") == 0) return PROXY_DATA_DEVICE_MANAGER;
  if (std::strcmp(name, "wl_data_device") == 0) return PROXY_DATA_DEVICE;
  if (std::strcmp(name, "wl_data_source") == 0) return PROXY_DATA_SOURCE;
  if (std::strcmp(name, "wl_data_offer") == 0) return PROXY_DATA_OFFER;
  if (std::strcmp(name, "xdg_wm_base") == 0) return PROXY_XDG_WM_BASE;
  if (std::strcmp(name, "xdg_surface") == 0) return PROXY_XDG_SURFACE;
  if (std::strcmp(name, "xdg_toplevel") == 0) return PROXY_XDG_TOPLEVEL;
  if (std::strcmp(name, "xdg_positioner") == 0) return PROXY_XDG_POSITIONER;
  if (std::strcmp(name, "xdg_popup") == 0) return PROXY_XDG_POPUP;
  if (std::strcmp(name, "wp_viewporter") == 0) return PROXY_VIEWPORTER;
  if (std::strcmp(name, "wp_viewport") == 0) return PROXY_VIEWPORT;
  return PROXY_REGION;
}

struct wl_proxy* wl_proxy_create(struct wl_proxy* factory, const struct wl_std_interface* interface) {
  GuestWlProxy* factory_px = nullptr;
  {
    MutexGuard lock(&g_wl_guest_mutex);
    factory_px = FindProxyLocked(factory);
  }
  if (!factory_px) return nullptr;
  const GuestProxyKind kind = KindFromInterfaceName(interface ? interface->name : nullptr);
  const uint32_t ver = (interface && interface->version > 0) ? static_cast<uint32_t>(interface->version) : factory_px->version;
  return reinterpret_cast<struct wl_proxy*>(AllocProxy(kind, nullptr, ver, factory_px->real_display));
}

void* wl_proxy_create_wrapper(void* proxy) {
  GuestProxyKind kind = PROXY_REGION;
  void* handle = nullptr;
  uint32_t version = 1u;
  wl_display* real_disp = nullptr;
  uint32_t id = 0u;
  ::wl_event_queue* queue = nullptr;
  GuestWlProxy* parent_surface = nullptr;
  GuestWlProxy* child_toplevel = nullptr;
  {
    MutexGuard lock(&g_wl_guest_mutex);
    GuestWlProxy* src = FindProxyLocked(proxy);
    if (!src) return nullptr;
    kind = src->kind;
    handle = src->handle;
    version = src->version;
    real_disp = src->real_display;
    id = src->id;
    queue = src->queue;
    parent_surface = src->parent_surface;
    child_toplevel = src->child_toplevel;
  }
  GuestWlProxy* wrapper = AllocProxy(kind, handle, version, real_disp);
  if (!wrapper) return nullptr;
  wrapper->is_wrapper = true;
  wrapper->id = id;
  wrapper->queue = queue;
  wrapper->parent_surface = parent_surface;
  wrapper->child_toplevel = child_toplevel;
  return wrapper;
}

void wl_proxy_wrapper_destroy(void* proxy_wrapper) {
  GuestWlProxy* px = nullptr;
  {
    MutexGuard lock(&g_wl_guest_mutex);
    px = FindProxyLocked(proxy_wrapper);
  }
  if (!px) return;
  RemoveProxy(px);
}

int wl_proxy_add_dispatcher(struct wl_proxy* proxy, wl_dispatcher_func_t dispatcher_func,
                            const void* implementation, void* data) {
  MutexGuard lock(&g_wl_guest_mutex);
  GuestWlProxy* px = FindProxyLocked(proxy);
  if (!px) return -1;
  px->dispatcher = dispatcher_func;
  px->dispatcher_impl = implementation;
  px->user_data = data;
  return 0;
}

int wl_proxy_add_listener(struct wl_proxy* proxy, void (**implementation)(void), void* data) {
  GuestWlProxy* px = nullptr;
  {
    MutexGuard lock(&g_wl_guest_mutex);
    px = FindProxyLocked(proxy);
    if (!px || !implementation) return -1;
    px->listener = implementation;
    px->user_data = data;
  }
  if (px->kind == PROXY_REGISTRY && px->handle) {
    const wl_registry_listener fwd{&ForwardRegistryGlobal, &ForwardRegistryRemove};
    (void)fex_wl_registry_add_listener(static_cast<wl_registry*>(px->handle), &fwd, px);
  } else if (px->kind == PROXY_SEAT) {
    {
      MutexGuard lock(&g_wl_guest_mutex);
      px->seat_info_pending = true;
    }
    if (WlDebugEnabled()) {
      std::fprintf(stderr, "[fex-wl] add_listener seat px=%p ver=%u\n",
                   static_cast<void*>(px), px->version);
    }
  } else if (px->kind == PROXY_KEYBOARD && px->handle) {
    {
      MutexGuard lock(&g_wl_guest_mutex);
      px->keymap_pending = true;
    }
    if (WlDebugEnabled()) {
      std::fprintf(stderr, "[fex-wl] add_listener keyboard handle=%p\n", px->handle);
    }
    const wl_keyboard_listener fwd{&ForwardKeyboardKey};
    (void)fex_wl_keyboard_add_listener(static_cast<wl_keyboard*>(px->handle), &fwd, px);
  } else if (px->kind == PROXY_POINTER && px->handle) {
    if (WlDebugEnabled()) {
      std::fprintf(stderr, "[fex-wl] add_listener pointer handle=%p\n", px->handle);
    }
    const wl_pointer_listener fwd{&ForwardPointerMotion, &ForwardPointerButton};
    (void)fex_wl_pointer_add_listener(static_cast<wl_pointer*>(px->handle), &fwd, px);
  } else if (px->kind == PROXY_OUTPUT) {
    MutexGuard lock(&g_wl_guest_mutex);
    px->output_info_pending = true;
  } else if (px->kind == PROXY_XDG_OUTPUT) {
    MutexGuard lock(&g_wl_guest_mutex);
    px->xdg_output_info_pending = true;
  } else if (px->kind == PROXY_SHM) {
    MutexGuard lock(&g_wl_guest_mutex);
    px->shm_formats_pending = true;
  } else if (px->kind == PROXY_DATA_DEVICE) {
    if (px->handle) {
      (void)fex_wl_data_device_add_listener(static_cast<wl_data_device*>(px->handle),
                                            px->listener, px->user_data);
    }
    char clip_buf[4096]{};
    const uint32_t clip_len = fexfn_pack_fex_wl_clipboard_get_text(clip_buf, sizeof(clip_buf));
    if (clip_len > 0) {
      GuestWlProxy* offer_px = AllocProxy(PROXY_DATA_OFFER, nullptr, px->version, px->real_display);
      if (offer_px) {
        if (px->listener[0]) {
          using OfferFn = void (*)(void*, void*, void*);
          reinterpret_cast<OfferFn>(px->listener[0])(px->user_data, px, offer_px);
        }
        if (offer_px->listener && offer_px->listener[0]) {
          using MimeFn = void (*)(void*, void*, const char*);
          reinterpret_cast<MimeFn>(offer_px->listener[0])(
              offer_px->user_data, offer_px, "text/plain;charset=utf-8");
        }
        if (px->listener[5]) {
          using SelFn = void (*)(void*, void*, void*);
          reinterpret_cast<SelFn>(px->listener[5])(px->user_data, px, offer_px);
        }
      }
    }
  }
  SyncWakePipeByRealDisplay(px->real_display);
  return 0;
}

const void* wl_proxy_get_listener(struct wl_proxy* proxy) {
  MutexGuard lock(&g_wl_guest_mutex);
  GuestWlProxy* px = FindProxyLocked(proxy);
  return px ? px->listener : nullptr;
}

void wl_proxy_set_user_data(struct wl_proxy* proxy, void* user_data) {
  MutexGuard lock(&g_wl_guest_mutex);
  if (GuestWlProxy* px = FindProxyLocked(proxy)) {
    px->user_data = user_data;
  }
}

void* wl_proxy_get_user_data(struct wl_proxy* proxy) {
  MutexGuard lock(&g_wl_guest_mutex);
  GuestWlProxy* px = FindProxyLocked(proxy);
  return px ? px->user_data : nullptr;
}

uint32_t wl_proxy_get_version(struct wl_proxy* proxy) {
  MutexGuard lock(&g_wl_guest_mutex);
  GuestWlProxy* px = FindProxyLocked(proxy);
  return px ? px->version : 1u;
}

uint32_t wl_proxy_get_id(struct wl_proxy* proxy) {
  MutexGuard lock(&g_wl_guest_mutex);
  GuestWlProxy* px = FindProxyLocked(proxy);
  return px ? px->id : 0u;
}

const char* wl_proxy_get_class(struct wl_proxy* proxy) {
  MutexGuard lock(&g_wl_guest_mutex);
  GuestWlProxy* px = FindProxyLocked(proxy);
  if (!px) return nullptr;
  switch (px->kind) {
    case PROXY_DISPLAY: return "wl_display";
    case PROXY_REGISTRY: return "wl_registry";
    case PROXY_CALLBACK: return "wl_callback";
    case PROXY_COMPOSITOR: return "wl_compositor";
    case PROXY_SURFACE: return "wl_surface";
    case PROXY_REGION: return "wl_region";
    case PROXY_SHM: return "wl_shm";
    case PROXY_SHM_POOL: return "wl_shm_pool";
    case PROXY_BUFFER: return "wl_buffer";
    case PROXY_SEAT: return "wl_seat";
    case PROXY_POINTER: return "wl_pointer";
    case PROXY_KEYBOARD: return "wl_keyboard";
    case PROXY_TOUCH: return "wl_touch";
    case PROXY_OUTPUT: return "wl_output";
    case PROXY_SUBCOMPOSITOR: return "wl_subcompositor";
    case PROXY_SUBSURFACE: return "wl_subsurface";
    case PROXY_DATA_DEVICE_MANAGER: return "wl_data_device_manager";
    case PROXY_DATA_DEVICE: return "wl_data_device";
    case PROXY_DATA_SOURCE: return "wl_data_source";
    case PROXY_DATA_OFFER: return "wl_data_offer";
    case PROXY_XDG_WM_BASE: return "xdg_wm_base";
    case PROXY_XDG_SURFACE: return "xdg_surface";
    case PROXY_XDG_TOPLEVEL: return "xdg_toplevel";
    case PROXY_XDG_POSITIONER: return "xdg_positioner";
    case PROXY_XDG_POPUP: return "xdg_popup";
    case PROXY_VIEWPORTER: return "wp_viewporter";
    case PROXY_VIEWPORT: return "wp_viewport";
    case PROXY_XDG_OUTPUT_MANAGER: return "zxdg_output_manager_v1";
    case PROXY_XDG_OUTPUT: return "zxdg_output_v1";
    default: return nullptr;
  }
}

void wl_proxy_set_queue(struct wl_proxy* proxy, struct wl_event_queue* queue) {
  MutexGuard lock(&g_wl_guest_mutex);
  if (GuestWlProxy* px = FindProxyLocked(proxy)) {
    px->queue = queue;
  }
}

void wl_proxy_set_tag(struct wl_proxy* proxy, const char* const* tag) {
  MutexGuard lock(&g_wl_guest_mutex);
  if (GuestWlProxy* px = FindProxyLocked(proxy)) {
    px->tag = tag;
  }
}

const char* const* wl_proxy_get_tag(struct wl_proxy* proxy) {
  MutexGuard lock(&g_wl_guest_mutex);
  GuestWlProxy* px = FindProxyLocked(proxy);
  return px ? px->tag : nullptr;
}

typedef void (*wl_log_func_t)(const char*, va_list);
static wl_log_func_t g_wl_log_handler_client = nullptr;

void wl_log_set_handler_client(wl_log_func_t handler) {
  g_wl_log_handler_client = handler;
}

void wl_array_init(struct wl_std_array* array) {
  if (!array) return;
  array->size = 0;
  array->alloc = 0;
  array->data = nullptr;
}

void wl_array_release(struct wl_std_array* array) {
  if (!array) return;
  std::free(array->data);
  array->data = nullptr;
  array->size = 0;
  array->alloc = 0;
}

void* wl_array_add(struct wl_std_array* array, size_t size) {
  if (!array) return nullptr;
  if (array->alloc > 0 && array->size + size <= array->alloc) {
    void* p = static_cast<char*>(array->data) + array->size;
    array->size += size;
    return p;
  }
  size_t alloc = array->alloc ? array->alloc * 2 : 16;
  while (alloc < array->size + size) {
    if (alloc > (static_cast<size_t>(-1) / 2)) {
      alloc = array->size + size;
      break;
    }
    alloc *= 2;
  }
  void* data = std::realloc(array->data, alloc);
  if (!data) return nullptr;
  array->data = data;
  array->alloc = alloc;
  void* p = static_cast<char*>(array->data) + array->size;
  array->size += size;
  return p;
}

int wl_array_copy(struct wl_std_array* array, struct wl_std_array* source) {
  if (!array || !source) return -1;
  if (source->size > 0) {
    if (array->alloc < source->size) {
      void* p = std::realloc(array->data, source->size);
      if (!p) return -1;
      array->data = p;
      array->alloc = source->size;
    }
    std::memcpy(array->data, source->data, source->size);
  }
  array->size = source->size;
  return 0;
}

struct wl_list {
  struct wl_list* prev;
  struct wl_list* next;
};

void wl_list_init(struct wl_list* list) {
  if (!list) return;
  list->prev = list;
  list->next = list;
}

void wl_list_insert(struct wl_list* list, struct wl_list* elm) {
  if (!list || !elm) return;
  elm->prev = list;
  elm->next = list->next;
  list->next = elm;
  elm->next->prev = elm;
}

void wl_list_remove(struct wl_list* elm) {
  if (!elm) return;
  elm->prev->next = elm->next;
  elm->next->prev = elm->prev;
  elm->next = nullptr;
  elm->prev = nullptr;
}

int wl_list_length(const struct wl_list* list) {
  if (!list) return 0;
  int count = 0;
  for (const struct wl_list* e = list->next; e != list; e = e->next) {
    ++count;
  }
  return count;
}

int wl_list_empty(const struct wl_list* list) {
  if (!list) return 1;
  return list->next == list ? 1 : 0;
}

void wl_list_insert_list(struct wl_list* list, struct wl_list* other) {
  if (!list || !other || wl_list_empty(other)) return;
  other->next->prev = list;
  other->prev->next = list->next;
  list->next->prev = other->prev;
  list->next = other->next;
}

void wl_proxy_destroy(struct wl_proxy* proxy) {
  GuestWlProxy* px = nullptr;
  {
    MutexGuard lock(&g_wl_guest_mutex);
    px = FindProxyLocked(proxy);
  }
  if (!px) return;
  if (!px->is_wrapper) {
    if (px->kind == PROXY_SURFACE && px->handle) {
      fex_wl_surface_destroy(static_cast<wl_surface*>(px->handle));
    } else if (px->kind == PROXY_SHM_POOL && px->handle) {
      fex_wl_shm_pool_destroy(static_cast<wl_shm_pool*>(px->handle));
    } else if (px->kind == PROXY_BUFFER && px->handle) {
      fex_wl_buffer_destroy(static_cast<wl_buffer*>(px->handle));
    }
  }
  RemoveProxy(px);
}

struct MarshalArgReader {
  const union wl_argument* args = nullptr;
  va_list* ap = nullptr;
  size_t idx = 0;

  int32_t NextI32() {
    return args ? args[idx++].i : va_arg(*ap, int32_t);
  }
  uint32_t NextU32() {
    return args ? args[idx++].u : va_arg(*ap, uint32_t);
  }
  const char* NextStr() {
    return args ? args[idx++].s : va_arg(*ap, const char*);
  }
  void* NextPtr() {
    return args ? static_cast<void*>(args[idx++].o) : va_arg(*ap, void*);
  }
  int32_t NextFd() {
    return args ? args[idx++].h : va_arg(*ap, int32_t);
  }
};

static struct wl_proxy* ProxyMarshalImpl(struct wl_proxy* proxy, uint32_t opcode,
                                          const struct wl_std_interface* interface,
                                          uint32_t version, uint32_t flags, MarshalArgReader& reader) {
  GuestWlProxy* px = nullptr;
  {
    MutexGuard lock(&g_wl_guest_mutex);
    px = FindProxyLocked(proxy);
  }
  if (!px) return nullptr;
  const bool destroy_after = (flags & 1u) != 0u;
  struct wl_proxy* ret = nullptr;

  switch (px->kind) {
    case PROXY_DISPLAY: {
      if (opcode == 0u) { // sync
        (void)reader.NextPtr();
        GuestWlProxy* cb = AllocProxy(PROXY_CALLBACK, nullptr, 1, px->real_display);
        if (cb) cb->done_pending = true;
        SyncWakePipeByRealDisplay(px->real_display);
        ret = reinterpret_cast<struct wl_proxy*>(cb);
      } else if (opcode == 1u) { // get_registry
        (void)reader.NextPtr();
        wl_registry* reg = fex_wl_display_get_registry(px->real_display);
        ret = reinterpret_cast<struct wl_proxy*>(AllocProxy(PROXY_REGISTRY, reg, 1, px->real_display));
      }
      break;
    }
    case PROXY_REGISTRY: {
      if (opcode == 0u) { // bind
        const uint32_t name = reader.NextU32();
        const char* iface_name = reader.NextStr();
        const uint32_t ver = reader.NextU32();
        (void)reader.NextPtr();
        const char* target_name = iface_name ? iface_name : (interface ? interface->name : "");
        const wl_interface tmp_iface{target_name, static_cast<int>(ver ? ver : version)};
        void* bound = fex_wl_registry_bind(static_cast<wl_registry*>(px->handle), name, &tmp_iface, tmp_iface.version);
        GuestProxyKind kind = PROXY_REGION;
        if (std::strcmp(target_name, "wl_compositor") == 0) kind = PROXY_COMPOSITOR;
        else if (std::strcmp(target_name, "wl_shm") == 0) kind = PROXY_SHM;
        else if (std::strcmp(target_name, "wl_seat") == 0) kind = PROXY_SEAT;
        else if (std::strcmp(target_name, "xdg_wm_base") == 0) kind = PROXY_XDG_WM_BASE;
        else if (std::strcmp(target_name, "wl_output") == 0) kind = PROXY_OUTPUT;
        else if (std::strcmp(target_name, "wl_subcompositor") == 0) kind = PROXY_SUBCOMPOSITOR;
        else if (std::strcmp(target_name, "wl_data_device_manager") == 0) kind = PROXY_DATA_DEVICE_MANAGER;
        else if (std::strcmp(target_name, "wp_viewporter") == 0) kind = PROXY_VIEWPORTER;
        else if (std::strcmp(target_name, "zxdg_output_manager_v1") == 0) kind = PROXY_XDG_OUTPUT_MANAGER;
        ret = reinterpret_cast<struct wl_proxy*>(AllocProxy(kind, bound, ver ? ver : version, px->real_display));
      }
      break;
    }
    case PROXY_COMPOSITOR: {
      if (opcode == 0u) { // create_surface
        (void)reader.NextPtr();
        wl_surface* surf = fex_wl_compositor_create_surface(static_cast<wl_compositor*>(px->handle));
        ret = reinterpret_cast<struct wl_proxy*>(AllocProxy(PROXY_SURFACE, surf, px->version, px->real_display));
      } else if (opcode == 1u) { // create_region
        (void)reader.NextPtr();
        ret = reinterpret_cast<struct wl_proxy*>(AllocProxy(PROXY_REGION, nullptr, px->version, px->real_display));
      }
      break;
    }
    case PROXY_SURFACE: {
      if (opcode == 0u) { // destroy
        if (px->handle && !px->is_wrapper) fex_wl_surface_destroy(static_cast<wl_surface*>(px->handle));
      } else if (opcode == 1u) { // attach
        void* buf_arg = reader.NextPtr();
        const int32_t x = reader.NextI32();
        const int32_t y = reader.NextI32();
        GuestWlProxy* buf_px = nullptr;
        {
          MutexGuard lock(&g_wl_guest_mutex);
          buf_px = FindProxyLocked(buf_arg);
        }
        wl_buffer* real_buf = buf_px ? static_cast<wl_buffer*>(buf_px->handle) : static_cast<wl_buffer*>(buf_arg);
        px->attached_buffer = buf_px;
        if (!buf_arg) px->last_committed_buffer = nullptr;
        fex_wl_surface_attach(static_cast<wl_surface*>(px->handle), real_buf, x, y);
      } else if (opcode == 2u || opcode == 9u) { // damage / damage_buffer
        const int32_t x = reader.NextI32();
        const int32_t y = reader.NextI32();
        const int32_t w = reader.NextI32();
        const int32_t h = reader.NextI32();
        {
          MutexGuard lock(&g_wl_guest_mutex);
          px->has_pending_damage = true;
        }
        if (WlDebugEnabled()) {
          std::fprintf(stderr, "[fex-wl] wl_surface_%s x=%d y=%d w=%d h=%d\n",
                       opcode == 2u ? "damage" : "damage_buffer", x, y, w, h);
        }
        fex_wl_surface_damage(static_cast<wl_surface*>(px->handle), x, y, w, h);
      } else if (opcode == 3u) { // frame
        (void)reader.NextPtr();
        GuestWlProxy* cb = AllocProxy(PROXY_CALLBACK, nullptr, 1, px->real_display);
        if (cb) cb->done_pending = true;
        SyncWakePipeByRealDisplay(px->real_display);
        ret = reinterpret_cast<struct wl_proxy*>(cb);
      } else if (opcode == 4u || opcode == 5u) { // set_opaque_region / set_input_region
        (void)reader.NextPtr();
      } else if (opcode == 6u) { // commit
        wl_buffer* reused_real_buf = nullptr;
        bool reused_last_buf = false;
        bool had_pending_damage = false;
        {
          MutexGuard lock(&g_wl_guest_mutex);
          had_pending_damage = px->has_pending_damage;
          if (!px->attached_buffer && px->has_pending_damage && px->last_committed_buffer &&
              FindProxyLocked(px->last_committed_buffer) != nullptr) {
            reused_real_buf = static_cast<wl_buffer*>(px->last_committed_buffer->handle);
            reused_last_buf = (reused_real_buf != nullptr);
          }
        }
        if (WlDebugEnabled()) {
          std::fprintf(stderr, "[fex-wl] wl_surface_commit reused_last_buf=%d has_pending_damage=%d\n",
                       reused_last_buf ? 1 : 0, had_pending_damage ? 1 : 0);
        }
        if (reused_last_buf) {
          fex_wl_surface_attach(static_cast<wl_surface*>(px->handle), reused_real_buf, 0, 0);
        }
        fex_wl_surface_commit(static_cast<wl_surface*>(px->handle));
        {
          MutexGuard lock(&g_wl_guest_mutex);
          GuestWlProxy* rel_buf = nullptr;
          if (px->attached_buffer && FindProxyLocked(px->attached_buffer) != nullptr) {
            rel_buf = px->attached_buffer;
            px->last_committed_buffer = rel_buf;
          } else if (px->last_committed_buffer && FindProxyLocked(px->last_committed_buffer) != nullptr) {
            rel_buf = px->last_committed_buffer;
          }
          if (rel_buf) {
            rel_buf->release_pending = true;
          }
          px->attached_buffer = nullptr;
          px->has_pending_damage = false;
        }
        SyncWakePipeByRealDisplay(px->real_display);
      } else if (opcode == 7u || opcode == 8u) { // set_buffer_transform / set_buffer_scale
        (void)reader.NextI32();
      } else if (opcode == 10u) { // offset
        (void)reader.NextI32();
        (void)reader.NextI32();
      }
      break;
    }
    case PROXY_REGION: {
      if (opcode == 1u || opcode == 2u) { // add / subtract
        (void)reader.NextI32();
        (void)reader.NextI32();
        (void)reader.NextI32();
        (void)reader.NextI32();
      }
      break;
    }
    case PROXY_XDG_WM_BASE: {
      if (opcode == 1u) { // create_positioner
        (void)reader.NextPtr();
        xdg_positioner* pos = fex_xdg_wm_base_create_positioner(static_cast<xdg_wm_base*>(px->handle));
        ret = reinterpret_cast<struct wl_proxy*>(
            AllocProxy(PROXY_XDG_POSITIONER, pos, px->version, px->real_display));
      } else if (opcode == 2u) { // get_xdg_surface
        (void)reader.NextPtr();
        void* surf_arg = reader.NextPtr();
        GuestWlProxy* surf_px = nullptr;
        {
          MutexGuard lock(&g_wl_guest_mutex);
          surf_px = FindProxyLocked(surf_arg);
        }
        wl_surface* real_surf = surf_px ? static_cast<wl_surface*>(surf_px->handle) : static_cast<wl_surface*>(surf_arg);
        xdg_surface* xs = fex_xdg_wm_base_get_xdg_surface(static_cast<xdg_wm_base*>(px->handle), real_surf);
        GuestWlProxy* xs_px = AllocProxy(PROXY_XDG_SURFACE, xs, px->version, px->real_display);
        if (xs_px) xs_px->parent_surface = surf_px;
        SyncWakePipeByRealDisplay(px->real_display);
        ret = reinterpret_cast<struct wl_proxy*>(xs_px);
      }
      break;
    }
    case PROXY_XDG_SURFACE: {
      if (opcode == 1u) { // get_toplevel
        (void)reader.NextPtr();
        xdg_toplevel* tl = fex_xdg_surface_get_toplevel(static_cast<xdg_surface*>(px->handle));
        GuestWlProxy* tl_px = AllocProxy(PROXY_XDG_TOPLEVEL, tl, px->version, px->real_display);
        if (tl_px) px->child_toplevel = tl_px;
        SyncWakePipeByRealDisplay(px->real_display);
        ret = reinterpret_cast<struct wl_proxy*>(tl_px);
      } else if (opcode == 2u) { // get_popup
        (void)reader.NextPtr();
        void* parent_arg = reader.NextPtr();
        void* pos_arg = reader.NextPtr();
        GuestWlProxy* parent_px = nullptr;
        GuestWlProxy* pos_px = nullptr;
        {
          MutexGuard lock(&g_wl_guest_mutex);
          parent_px = FindProxyLocked(parent_arg);
          pos_px = FindProxyLocked(pos_arg);
        }
        xdg_surface* real_parent = parent_px ? static_cast<xdg_surface*>(parent_px->handle)
                                             : static_cast<xdg_surface*>(parent_arg);
        xdg_positioner* real_pos = pos_px ? static_cast<xdg_positioner*>(pos_px->handle)
                                          : static_cast<xdg_positioner*>(pos_arg);
        xdg_popup* popup = fex_xdg_surface_get_popup(static_cast<xdg_surface*>(px->handle),
                                                     real_parent, real_pos);
        ret = reinterpret_cast<struct wl_proxy*>(
            AllocProxy(PROXY_XDG_POPUP, popup, px->version, px->real_display));
      }
      break;
    }
    case PROXY_XDG_POSITIONER: {
      if (opcode == 0u && px->handle) { // destroy
        fex_xdg_positioner_destroy(static_cast<xdg_positioner*>(px->handle));
      } else if (opcode == 1u && px->handle) { // set_size
        const int32_t w = reader.NextI32();
        const int32_t h = reader.NextI32();
        fex_xdg_positioner_set_size(static_cast<xdg_positioner*>(px->handle), w, h);
      } else if (opcode == 2u && px->handle) { // set_anchor_rect
        const int32_t x = reader.NextI32();
        const int32_t y = reader.NextI32();
        const int32_t w = reader.NextI32();
        const int32_t h = reader.NextI32();
        fex_xdg_positioner_set_anchor_rect(static_cast<xdg_positioner*>(px->handle), x, y, w, h);
      } else if (opcode == 3u && px->handle) { // set_anchor
        const uint32_t anchor = reader.NextU32();
        fex_xdg_positioner_set_anchor(static_cast<xdg_positioner*>(px->handle), anchor);
      } else if (opcode == 4u && px->handle) { // set_gravity
        const uint32_t gravity = reader.NextU32();
        fex_xdg_positioner_set_gravity(static_cast<xdg_positioner*>(px->handle), gravity);
      } else if (opcode == 6u && px->handle) { // set_offset
        const int32_t x = reader.NextI32();
        const int32_t y = reader.NextI32();
        fex_xdg_positioner_set_offset(static_cast<xdg_positioner*>(px->handle), x, y);
      }
      break;
    }
    case PROXY_XDG_POPUP: {
      if (opcode == 0u && px->handle) { // destroy
        fex_xdg_popup_destroy(static_cast<xdg_popup*>(px->handle));
      }
      break;
    }
    case PROXY_VIEWPORTER: {
      if (opcode == 1u) { // get_viewport
        (void)reader.NextPtr();
        (void)reader.NextPtr();
        ret = reinterpret_cast<struct wl_proxy*>(
            AllocProxy(PROXY_VIEWPORT, nullptr, px->version ? px->version : 1u, px->real_display));
      }
      break;
    }
    case PROXY_VIEWPORT: {
      if (opcode == 1u) { // set_source
        (void)reader.NextI32();
        (void)reader.NextI32();
        (void)reader.NextI32();
        (void)reader.NextI32();
      } else if (opcode == 2u) { // set_destination
        (void)reader.NextI32();
        (void)reader.NextI32();
      }
      break;
    }
    case PROXY_XDG_OUTPUT_MANAGER: {
      if (opcode == 0u) { // destroy
        break;
      }
      if (opcode == 1u) { // get_xdg_output(id, wl_output*)
        (void)reader.NextPtr();
        void* out_arg = reader.NextPtr();
        GuestWlProxy* out_px = nullptr;
        {
          MutexGuard lock(&g_wl_guest_mutex);
          out_px = FindProxyLocked(out_arg);
        }
        GuestWlProxy* xdg_out =
            AllocProxy(PROXY_XDG_OUTPUT, nullptr, px->version ? px->version : 1u, px->real_display);
        if (xdg_out) {
          MutexGuard lock(&g_wl_guest_mutex);
          xdg_out->parent_output = out_px;
        }
        ret = reinterpret_cast<struct wl_proxy*>(xdg_out);
      }
      break;
    }
    case PROXY_XDG_OUTPUT: {
      if (opcode == 0u) { // destroy
        break;
      }
      break;
    }
    case PROXY_XDG_TOPLEVEL: {
      if (opcode == 2u) { // set_title
        const char* title = reader.NextStr();
        fex_xdg_toplevel_set_title(static_cast<xdg_toplevel*>(px->handle), title);
      } else if (opcode == 3u) { // set_app_id
        (void)reader.NextStr();
      } else if (opcode == 7u || opcode == 8u) { // set_max_size / set_min_size
        (void)reader.NextI32();
        (void)reader.NextI32();
      }
      break;
    }
    case PROXY_SEAT: {
      if (opcode == 0u) { // get_pointer
        (void)reader.NextPtr();
        wl_pointer* ptr = fex_wl_seat_get_pointer(static_cast<wl_seat*>(px->handle));
        ret = reinterpret_cast<struct wl_proxy*>(AllocProxy(PROXY_POINTER, ptr, px->version, px->real_display));
      } else if (opcode == 1u) { // get_keyboard
        (void)reader.NextPtr();
        wl_keyboard* kb = fex_wl_seat_get_keyboard(static_cast<wl_seat*>(px->handle));
        ret = reinterpret_cast<struct wl_proxy*>(AllocProxy(PROXY_KEYBOARD, kb, px->version, px->real_display));
      } else if (opcode == 2u) { // get_touch
        (void)reader.NextPtr();
        ret = reinterpret_cast<struct wl_proxy*>(AllocProxy(PROXY_TOUCH, nullptr, px->version, px->real_display));
      }
      break;
    }
    case PROXY_SUBCOMPOSITOR: {
      if (opcode == 1u) { // get_subsurface
        (void)reader.NextPtr();
        void* surf_arg = reader.NextPtr();
        void* parent_arg = reader.NextPtr();
        GuestWlProxy* surf_px = nullptr;
        GuestWlProxy* parent_px = nullptr;
        {
          MutexGuard lock(&g_wl_guest_mutex);
          surf_px = FindProxyLocked(surf_arg);
          parent_px = FindProxyLocked(parent_arg);
        }
        wl_surface* real_surf = surf_px ? static_cast<wl_surface*>(surf_px->handle) : static_cast<wl_surface*>(surf_arg);
        wl_surface* real_parent = parent_px ? static_cast<wl_surface*>(parent_px->handle) : static_cast<wl_surface*>(parent_arg);
        wl_subsurface* sub = fex_wl_subcompositor_get_subsurface(
            static_cast<wl_subcompositor*>(px->handle), real_surf, real_parent);
        ret = reinterpret_cast<struct wl_proxy*>(AllocProxy(PROXY_SUBSURFACE, sub, px->version, px->real_display));
      }
      break;
    }
    case PROXY_DATA_DEVICE_MANAGER: {
      if (opcode == 0u) { // create_data_source
        (void)reader.NextPtr();
        wl_data_source* src = fex_wl_data_device_manager_create_data_source(
            static_cast<wl_data_device_manager*>(px->handle));
        ret = reinterpret_cast<struct wl_proxy*>(AllocProxy(PROXY_DATA_SOURCE, src, px->version, px->real_display));
      } else if (opcode == 1u) { // get_data_device
        (void)reader.NextPtr();
        void* seat_arg = reader.NextPtr();
        GuestWlProxy* seat_px = nullptr;
        {
          MutexGuard lock(&g_wl_guest_mutex);
          seat_px = FindProxyLocked(seat_arg);
        }
        wl_seat* real_seat = seat_px ? static_cast<wl_seat*>(seat_px->handle) : static_cast<wl_seat*>(seat_arg);
        wl_data_device* dev = fex_wl_data_device_manager_get_data_device(
            static_cast<wl_data_device_manager*>(px->handle), real_seat);
        ret = reinterpret_cast<struct wl_proxy*>(AllocProxy(PROXY_DATA_DEVICE, dev, px->version, px->real_display));
      }
      break;
    }
    case PROXY_SHM: {
      if (opcode == 0u) { // create_pool
        (void)reader.NextPtr();
        const int32_t fd = reader.NextFd();
        const int32_t size = reader.NextI32();
        wl_shm_pool* pool = fex_wl_shm_create_pool(static_cast<wl_shm*>(px->handle), fd, size);
        ret = reinterpret_cast<struct wl_proxy*>(AllocProxy(PROXY_SHM_POOL, pool, px->version, px->real_display));
      }
      break;
    }
    case PROXY_SHM_POOL: {
      if (opcode == 0u) { // create_buffer
        (void)reader.NextPtr();
        const int32_t off = reader.NextI32();
        const int32_t w = reader.NextI32();
        const int32_t h = reader.NextI32();
        const int32_t stride = reader.NextI32();
        const uint32_t fmt = reader.NextU32();
        wl_buffer* buf = fex_wl_shm_pool_create_buffer(static_cast<wl_shm_pool*>(px->handle), off, w, h, stride, fmt);
        ret = reinterpret_cast<struct wl_proxy*>(AllocProxy(PROXY_BUFFER, buf, px->version, px->real_display));
      } else if (opcode == 1u) { // destroy
        if (px->handle && !px->is_wrapper) fex_wl_shm_pool_destroy(static_cast<wl_shm_pool*>(px->handle));
      } else if (opcode == 2u) { // resize
        const int32_t new_size = reader.NextI32();
        fex_wl_shm_pool_resize(static_cast<wl_shm_pool*>(px->handle), new_size);
      }
      break;
    }
    case PROXY_BUFFER: {
      if (opcode == 0u && px->handle && !px->is_wrapper) {
        fex_wl_buffer_destroy(static_cast<wl_buffer*>(px->handle));
      }
      break;
    }
    case PROXY_DATA_SOURCE: {
      if (opcode == 0u && px->handle) { // offer
        const char* mime = reader.NextStr();
        fex_wl_data_source_offer(static_cast<wl_data_source*>(px->handle), mime);
      } else if (opcode == 1u && px->handle) { // destroy
        fex_wl_data_source_destroy(static_cast<wl_data_source*>(px->handle));
      }
      break;
    }
    case PROXY_DATA_DEVICE: {
      if (opcode == 1u && px->handle) { // set_selection
        void* src_arg = reader.NextPtr();
        const uint32_t serial = reader.NextU32();
        GuestWlProxy* src_px = nullptr;
        {
          MutexGuard lock(&g_wl_guest_mutex);
          src_px = FindProxyLocked(src_arg);
        }
        wl_data_source* real_src =
            src_px ? static_cast<wl_data_source*>(src_px->handle) : static_cast<wl_data_source*>(src_arg);
        if (src_px && src_px->kind == PROXY_DATA_SOURCE && src_px->listener && src_px->listener[1] &&
            real_src) {
          int fds[2]{-1, -1};
          if (::pipe2(fds, O_CLOEXEC) == 0) {
            using SendFn = void (*)(void*, void*, const char*, int32_t);
            reinterpret_cast<SendFn>(src_px->listener[1])(
                src_px->user_data, src_px, "text/plain;charset=utf-8", fds[1]);
            (void)::fcntl(fds[0], F_SETFL, O_NONBLOCK);
            constexpr size_t kPrefixLen = 23; // strlen("__fex_clipboard_utf8__:")
            constexpr size_t kMaxClip = 65536;
            auto* buf = static_cast<char*>(std::malloc(kPrefixLen + kMaxClip + 1));
            if (buf) {
              std::memcpy(buf, "__fex_clipboard_utf8__:", kPrefixLen);
              size_t total = 0;
              while (total < kMaxClip) {
                const ssize_t n = ::read(fds[0], buf + kPrefixLen + total, kMaxClip - total);
                if (n <= 0) break;
                total += static_cast<size_t>(n);
              }
              if (total > 0) {
                buf[kPrefixLen + total] = '\0';
                fex_wl_data_source_offer(real_src, buf);
              }
              std::free(buf);
            }
            ::close(fds[0]);
          }
        }
        fex_wl_data_device_set_selection(static_cast<wl_data_device*>(px->handle), real_src, serial);
      }
      break;
    }
    case PROXY_DATA_OFFER: {
      if (opcode == 1u) { // receive
        const char* mime = reader.NextStr();
        const int32_t fd = reader.NextFd();
        if (px->handle != nullptr) {
          fex_wl_data_offer_receive(static_cast<wl_data_offer*>(px->handle), mime, fd);
        } else if (fd >= 0) {
          char clip_buf[4096]{};
          const uint32_t len = fexfn_pack_fex_wl_clipboard_get_text(clip_buf, sizeof(clip_buf));
          const size_t write_len = len < sizeof(clip_buf) ? len : (sizeof(clip_buf) - 1u);
          size_t off = 0;
          while (off < write_len) {
            const ssize_t n = ::write(fd, clip_buf + off, write_len - off);
            if (n > 0) {
              off += static_cast<size_t>(n);
            } else if (n < 0 && errno == EINTR) {
              continue;
            } else {
              break;
            }
          }
        }
      } else if (opcode == 2u && px->handle) { // destroy
        fex_wl_data_offer_destroy(static_cast<wl_data_offer*>(px->handle));
      }
      break;
    }
    default:
      break;
  }

  if (destroy_after) {
    RemoveProxy(px);
  }
  return ret;
}

static struct wl_proxy* ProxyMarshalV(struct wl_proxy* proxy, uint32_t opcode,
                                      const struct wl_std_interface* interface,
                                      uint32_t version, uint32_t flags, va_list ap) {
  MarshalArgReader reader{};
  va_list ap_copy;
  va_copy(ap_copy, ap);
  reader.ap = &ap_copy;
  struct wl_proxy* r = ProxyMarshalImpl(proxy, opcode, interface, version, flags, reader);
  va_end(ap_copy);
  return r;
}

struct wl_proxy* wl_proxy_marshal_array_flags(struct wl_proxy* proxy, uint32_t opcode,
                                              const struct wl_std_interface* interface,
                                              uint32_t version, uint32_t flags, union wl_argument* args) {
  MarshalArgReader reader{};
  reader.args = args;
  return ProxyMarshalImpl(proxy, opcode, interface, version, flags, reader);
}

struct wl_proxy* wl_proxy_marshal_array_constructor_versioned(struct wl_proxy* proxy, uint32_t opcode,
                                                                union wl_argument* args,
                                                                const struct wl_std_interface* interface,
                                                                uint32_t version) {
  return wl_proxy_marshal_array_flags(proxy, opcode, interface, version, 0u, args);
}

struct wl_proxy* wl_proxy_marshal_array_constructor(struct wl_proxy* proxy, uint32_t opcode,
                                                      union wl_argument* args,
                                                      const struct wl_std_interface* interface) {
  const uint32_t ver = interface ? static_cast<uint32_t>(interface->version) : 1u;
  return wl_proxy_marshal_array_flags(proxy, opcode, interface, ver, 0u, args);
}

void wl_proxy_marshal_array(struct wl_proxy* proxy, uint32_t opcode, union wl_argument* args) {
  (void)wl_proxy_marshal_array_flags(proxy, opcode, nullptr, 1u, 0u, args);
}

struct wl_proxy* wl_proxy_marshal_flags(struct wl_proxy* proxy, uint32_t opcode,
                                        const struct wl_std_interface* interface,
                                        uint32_t version, uint32_t flags, ...) {
  va_list ap;
  va_start(ap, flags);
  struct wl_proxy* r = ProxyMarshalV(proxy, opcode, interface, version, flags, ap);
  va_end(ap);
  return r;
}

struct wl_proxy* wl_proxy_marshal_constructor_versioned(struct wl_proxy* proxy, uint32_t opcode,
                                                          const struct wl_std_interface* interface,
                                                          uint32_t version, ...) {
  va_list ap;
  va_start(ap, version);
  struct wl_proxy* r = ProxyMarshalV(proxy, opcode, interface, version, 0u, ap);
  va_end(ap);
  return r;
}

struct wl_proxy* wl_proxy_marshal_constructor(struct wl_proxy* proxy, uint32_t opcode,
                                              const struct wl_std_interface* interface, ...) {
  va_list ap;
  va_start(ap, interface);
  struct wl_proxy* r = ProxyMarshalV(proxy, opcode, interface, interface ? static_cast<uint32_t>(interface->version) : 1u, 0u, ap);
  va_end(ap);
  return r;
}

void wl_proxy_marshal(struct wl_proxy* proxy, uint32_t opcode, ...) {
  va_list ap;
  va_start(ap, opcode);
  (void)ProxyMarshalV(proxy, opcode, nullptr, 1u, 0u, ap);
  va_end(ap);
}

wl_subsurface* wl_subcompositor_get_subsurface(wl_subcompositor* sc, wl_surface* surf,
                                               wl_surface* parent) {
  return fex_wl_subcompositor_get_subsurface(sc, surf, parent);
}
void wl_subsurface_set_position(wl_subsurface* sub, int32_t x, int32_t y) {
  fex_wl_subsurface_set_position(sub, x, y);
}
void wl_subsurface_place_above(wl_subsurface* sub, wl_surface* sibling) {
  fex_wl_subsurface_place_above(sub, sibling);
}
void wl_subsurface_place_below(wl_subsurface* sub, wl_surface* sibling) {
  fex_wl_subsurface_place_below(sub, sibling);
}
void wl_subsurface_set_sync(wl_subsurface* sub) { fex_wl_subsurface_set_sync(sub); }
void wl_subsurface_set_desync(wl_subsurface* sub) { fex_wl_subsurface_set_desync(sub); }
void wl_subsurface_destroy(wl_subsurface* sub) { fex_wl_subsurface_destroy(sub); }

wl_data_source* wl_data_device_manager_create_data_source(wl_data_device_manager* mgr) {
  return fex_wl_data_device_manager_create_data_source(mgr);
}
wl_data_device* wl_data_device_manager_get_data_device(wl_data_device_manager* mgr,
                                                       wl_seat* seat) {
  return fex_wl_data_device_manager_get_data_device(mgr, seat);
}
void wl_data_source_offer(wl_data_source* src, const char* mime_type) {
  fex_wl_data_source_offer(src, mime_type);
}
void wl_data_source_destroy(wl_data_source* src) { fex_wl_data_source_destroy(src); }
void wl_data_device_set_selection(wl_data_device* dev, wl_data_source* src, uint32_t serial) {
  fex_wl_data_device_set_selection(dev, src, serial);
}
void wl_data_offer_receive(wl_data_offer* offer, const char* mime_type, int32_t fd) {
  fex_wl_data_offer_receive(offer, mime_type, fd);
}
void wl_data_offer_destroy(wl_data_offer* offer) { fex_wl_data_offer_destroy(offer); }

__attribute__((weak))
int fex_wl_data_device_add_listener(wl_data_device*, void (**)(void), void*) {
  return 0;
}

} // extern "C"
