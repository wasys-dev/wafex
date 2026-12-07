// SPDX-License-Identifier: MIT
#include "WaylandBridgeRuntime.h"
#include "FEXWasm/DisplayBridgeABI.h"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

struct wl_data_device;

namespace {

std::mutex g_wl_mutex;
std::string g_wl_clipboard_text;
std::vector<wl_data_device*> g_data_devices;
uint32_t g_idle_polls_since_clip_sync = 0;
std::vector<char> g_clipboard_scratch;
fex::wl::InputStats g_wl_input_stats{};

bool HostWlDebugEnabled() noexcept {
  const char* env = std::getenv("FEX_WL_DEBUG");
  return env && env[0] == '1' && env[1] == '\0';
}

void LogPollDisplayCall(int rc, int32_t sid) noexcept {
  if (!HostWlDebugEnabled()) {
    return;
  }
  static std::atomic<uint32_t> zero_poll_count{0};
  static std::atomic<uint32_t> nonzero_poll_count{0};
  uint32_t call_seq = 0;
  if (rc > 0) {
    call_seq = nonzero_poll_count.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (call_seq > 64u) {
      return;
    }
  } else {
    call_seq = zero_poll_count.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (call_seq > 5u) {
      return;
    }
  }
  char buf[128];
  const int len = std::snprintf(
      buf, sizeof(buf), "[fex-wl] PollDisplayEvents call #%u rc=%d sid=%d\n",
      call_seq, rc, sid);
  if (len > 0) {
    const size_t nbytes = std::min<size_t>(static_cast<size_t>(len), sizeof(buf) - 1);
    if (::write(STDERR_FILENO, buf, nbytes) < 0) {}
  }
}

void LogDeliveredDisplayEvents(const FexWlEventRing* ring, int count) noexcept {
  if (!ring || count <= 0 || !HostWlDebugEnabled()) {
    return;
  }
  static std::atomic<uint32_t> logged_events{0};
  const uint32_t n = std::min<uint32_t>(static_cast<uint32_t>(count), FEX_WL_EVENT_RING_CAPACITY);
  for (uint32_t i = 0; i < n; ++i) {
    const FexWlEvent& ev = ring->events[i];
    if (ev.type != FEX_WL_EVENT_KEY && ev.type != FEX_WL_EVENT_POINTER_MOTION &&
        ev.type != FEX_WL_EVENT_POINTER_BUTTON && ev.type != FEX_WL_EVENT_CONFIGURE) {
      continue;
    }
    const uint32_t seq = logged_events.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (seq > 64u) {
      break;
    }
    char buf[160];
    const int len = std::snprintf(
        buf, sizeof(buf),
        "[fex-wl] PollDisplayEvents #%u type=%u sid=%d key_btn=%u state=%u x=%d y=%d\n",
        seq, ev.type, ev.surface_id, ev.key_or_button, ev.state, ev.x, ev.y);
    if (len > 0) {
      const size_t nbytes = std::min<size_t>(static_cast<size_t>(len), sizeof(buf) - 1);
      if (::write(STDERR_FILENO, buf, nbytes) < 0) {}
    }
  }
}

#if !defined(__wasm__)
FexWlHostDispatch g_wl_host_dispatch{};
#else
std::vector<wl_surface*> g_wasm_surfaces;
int32_t g_wasm_next_display_id = 1;
int32_t g_wasm_next_pool_id = 1;
int32_t g_wasm_next_surface_id = 1;
uint64_t g_wasm_commit_seq = 0;

uint32_t ConvertWlPixelToARGB8888(uint32_t wl_format, const uint8_t* p) noexcept {
  uint32_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  switch (wl_format) {
    case WL_SHM_FORMAT_ARGB8888:
      return v;
    case WL_SHM_FORMAT_XRGB8888:
      return 0xFF000000u | (v & 0x00FFFFFFu);
    case WL_SHM_FORMAT_RGBA8888: {
      // Byte order R, G, B, A on little-endian -> u32 = A<<24|B<<16|G<<8|R,
      // or packed R<<24|G<<16|B<<8|A. Match DisplayImports/SDL2: treat u32 bits.
      const uint8_t r = static_cast<uint8_t>((v >> 24) & 0xFFu);
      const uint8_t g = static_cast<uint8_t>((v >> 16) & 0xFFu);
      const uint8_t b = static_cast<uint8_t>((v >> 8) & 0xFFu);
      const uint8_t a = static_cast<uint8_t>(v & 0xFFu);
      return (static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(r) << 16) |
             (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
    }
    case WL_SHM_FORMAT_ABGR8888: {
      const uint8_t a = static_cast<uint8_t>((v >> 24) & 0xFFu);
      const uint8_t b = static_cast<uint8_t>((v >> 16) & 0xFFu);
      const uint8_t g = static_cast<uint8_t>((v >> 8) & 0xFFu);
      const uint8_t r = static_cast<uint8_t>(v & 0xFFu);
      return (static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(r) << 16) |
             (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
    }
    default:
      return v;
  }
}

FexWlEvent TranslateDispEventToWl(const FexDispEvent& ev, int32_t surface_id) noexcept {
  FexWlEvent out{};
  out.timestamp_ms = ev.timestamp_ms;
  out.surface_id = surface_id;
  out.x = ev.x;
  out.y = ev.y;
  switch (ev.type) {
    case FEX_DISP_EVENT_QUIT:
      out.type = FEX_WL_EVENT_CLOSE;
      break;
    case FEX_DISP_EVENT_KEY_DOWN:
    case FEX_DISP_EVENT_KEY_UP:
      out.type = FEX_WL_EVENT_KEY;
      out.key_or_button = static_cast<uint32_t>(ev.key_or_button);
      out.state = (ev.type == FEX_DISP_EVENT_KEY_DOWN) ? 1u : 0u;
      break;
    case FEX_DISP_EVENT_MOUSE_MOTION:
      out.type = FEX_WL_EVENT_POINTER_MOTION;
      break;
    case FEX_DISP_EVENT_MOUSE_BUTTON_DOWN:
    case FEX_DISP_EVENT_MOUSE_BUTTON_UP:
      out.type = FEX_WL_EVENT_POINTER_BUTTON;
      switch (ev.key_or_button) {
        case 1:
          out.key_or_button = 272u; // BTN_LEFT
          break;
        case 2:
          out.key_or_button = 274u; // BTN_MIDDLE
          break;
        case 3:
          out.key_or_button = 273u; // BTN_RIGHT
          break;
        default:
          out.key_or_button = static_cast<uint32_t>(ev.key_or_button);
          break;
      }
      out.state = (ev.type == FEX_DISP_EVENT_MOUSE_BUTTON_DOWN) ? 1u : 0u;
      break;
    case FEX_DISP_EVENT_WINDOW_RESIZE:
      out.type = FEX_WL_EVENT_CONFIGURE;
      break;
    default:
      out.type = FEX_WL_EVENT_NONE;
      break;
  }
  return out;
}
#endif

} // namespace

extern "C" {
static bool SyncHostClipboard() noexcept;
static void NotifyDataDevicesClipboardChanged() noexcept;
}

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

__attribute__((weak))
int32_t fex_disp_clipboard_set(uint64_t, uint32_t) {
  return 0;
}

__attribute__((weak))
int32_t fex_disp_clipboard_get(uint64_t, uint32_t) {
  return 0;
}

} // extern "C"
#else
extern "C" {
int32_t fex_wl_connect(uint64_t, uint32_t) {
  std::lock_guard<std::mutex> lock(g_wl_mutex);
  return g_wasm_next_display_id++;
}
int32_t fex_wl_disconnect(int32_t) { return 0; }
int32_t fex_wl_flush(int32_t) { return 0; }
int32_t fex_wl_roundtrip(int32_t) { return 0; }
int32_t fex_wl_create_shm_pool(int32_t, uint64_t, uint32_t) {
  std::lock_guard<std::mutex> lock(g_wl_mutex);
  return g_wasm_next_pool_id++;
}
int32_t fex_wl_create_surface(int32_t) {
  std::lock_guard<std::mutex> lock(g_wl_mutex);
  return g_wasm_next_surface_id++;
}
int32_t fex_wl_attach_buffer(int32_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t) {
  return 0;
}
int32_t fex_wl_damage_surface(int32_t, int32_t, int32_t, int32_t, int32_t) { return 0; }
int32_t fex_wl_commit_surface(int32_t) { return 0; }
int32_t fex_wl_set_toplevel_title(int32_t, uint64_t, uint32_t) { return 0; }
int32_t fex_wl_poll_events(int32_t, uint64_t, uint32_t) { return 0; }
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
  uint32_t refcount = 1;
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
  int32_t disp_handle = 0;
  uint32_t disp_w = 0;
  uint32_t disp_h = 0;
  std::vector<uint32_t> disp_pixels;
  uint32_t attached_w = 0;
  uint32_t attached_h = 0;
  uint32_t attached_stride = 0;
  uint32_t attached_format = 0;
  std::vector<uint8_t> attached_pixels;
  bool has_attached = false;
  bool has_toplevel = false;
  uint64_t commit_seq = 0;
};

struct xdg_surface {
  wl_surface* surface = nullptr;
};

struct xdg_toplevel {
  xdg_surface* xdg_surf = nullptr;
  const xdg_toplevel_listener* listener = nullptr;
  void* data = nullptr;
};

struct wl_output {
  wl_display* display = nullptr;
};

struct wl_subcompositor {
  int dummy = 0;
};

struct wl_data_device_manager {
  int dummy = 0;
};

struct wl_display {
  int32_t handle = 0;
  wl_registry registry{};
  wl_compositor compositor{};
  wl_shm shm{};
  wl_seat seat{};
  xdg_wm_base wm_base{};
  wl_output output{};
  wl_subcompositor subcompositor{};
  wl_data_device_manager data_device_manager{};
  std::vector<xdg_toplevel*> toplevels;
};

namespace fex::wl {

void ResetWaylandBridgeForTesting() noexcept {
#if !defined(__wasm__)
  std::lock_guard<std::mutex> lock(g_wl_mutex);
  g_wl_host_dispatch = FexWlHostDispatch{};
  g_wl_clipboard_text.clear();
  g_data_devices.clear();
  g_idle_polls_since_clip_sync = 0;
  g_wl_input_stats = InputStats{};
#endif
}

InputStats GetInputStats() noexcept {
  std::lock_guard<std::mutex> lock(g_wl_mutex);
  return g_wl_input_stats;
}

void* GetShmPoolData(wl_shm_pool* pool) noexcept {
  return pool ? pool->mapped : nullptr;
}

int32_t GetSurfaceId(const wl_surface* surface) noexcept {
  return surface ? surface->surface_id : 0;
}

int SetSurfaceAttachedPixels(wl_surface* surface, const void* pixels, int32_t width,
                             int32_t height, int32_t stride, uint32_t format) noexcept {
  if (!surface || !pixels || width <= 0 || height <= 0 || stride <= 0 ||
      static_cast<uint64_t>(stride) < static_cast<uint64_t>(width) * 4u ||
      static_cast<size_t>(height) > std::numeric_limits<size_t>::max() / static_cast<size_t>(stride)) {
    return -1;
  }
  const size_t total_bytes = static_cast<size_t>(height) * static_cast<size_t>(stride);
  surface->attached_pixels.resize(total_bytes);
  std::memcpy(surface->attached_pixels.data(), pixels, total_bytes);
  if (format == WL_SHM_FORMAT_XRGB8888) {
    for (int32_t row = 0; row < height; ++row) {
      auto* row_px = reinterpret_cast<uint32_t*>(
          surface->attached_pixels.data() + static_cast<size_t>(row) * static_cast<size_t>(stride));
      for (int32_t col = 0; col < width; ++col) {
        row_px[col] |= 0xFF000000u;
      }
    }
  }
  surface->attached_w = static_cast<uint32_t>(width);
  surface->attached_h = static_cast<uint32_t>(height);
  surface->attached_stride = static_cast<uint32_t>(stride);
  surface->attached_format = format;
  surface->has_attached = true;
  return 0;
}

int PollDisplayEvents(wl_display* display, FexWlEventRing* out_ring,
                      uint32_t max_events) noexcept {
  if (!display || !out_ring || max_events == 0) {
    return 0;
  }
#if defined(__wasm__)
  int32_t active_sid = 0;
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    const wl_surface* best = nullptr;
    for (const wl_surface* s : g_wasm_surfaces) {
      if (!s || s->display != display || s->disp_handle <= 0) {
        continue;
      }
      if (!best || (s->has_toplevel && !best->has_toplevel) ||
          (s->has_toplevel == best->has_toplevel &&
           (s->commit_seq > best->commit_seq ||
            (s->commit_seq == best->commit_seq && s->surface_id > best->surface_id)))) {
        best = s;
      }
    }
    if (best) {
      active_sid = best->surface_id;
    }
  }
  FexDispEventRing disp_ring{};
  fex_disp_event_ring_init(&disp_ring, FEX_DISP_EVENT_RING_CAPACITY);
  const uint32_t clamped_max = std::min<uint32_t>(max_events, FEX_WL_EVENT_RING_CAPACITY);
  const int32_t count =
      fex_disp_poll_events(0, reinterpret_cast<uint64_t>(&disp_ring), clamped_max);
  LogPollDisplayCall(count, active_sid);
  if (count <= 0) {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    ++g_wl_input_stats.poll_calls;
    return 0;
  }
  out_ring->head = 0;
  out_ring->capacity = FEX_WL_EVENT_RING_CAPACITY;
  uint32_t written = 0;
  FexDispEvent ev{};
  while (written < clamped_max && fex_disp_event_ring_pop(&disp_ring, &ev)) {
    const FexWlEvent wl_ev = TranslateDispEventToWl(ev, active_sid);
    if (wl_ev.type != FEX_WL_EVENT_NONE) {
      out_ring->events[written++] = wl_ev;
    }
  }
  out_ring->tail = written;
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    ++g_wl_input_stats.poll_calls;
    g_wl_input_stats.events_polled += static_cast<uint64_t>(count);
    g_wl_input_stats.events_translated += static_cast<uint64_t>(written);
  }
  LogDeliveredDisplayEvents(out_ring, static_cast<int>(written));
  return static_cast<int>(written);
#else
  out_ring->capacity = FEX_WL_EVENT_RING_CAPACITY;
  const int count = fex_wl_poll_events(display->handle, reinterpret_cast<uint64_t>(out_ring),
                                       std::min<uint32_t>(max_events, FEX_WL_EVENT_RING_CAPACITY));
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    ++g_wl_input_stats.poll_calls;
    if (count > 0) {
      g_wl_input_stats.events_polled += static_cast<uint64_t>(count);
      g_wl_input_stats.events_translated += static_cast<uint64_t>(count);
    }
  }
  LogPollDisplayCall(count, 0);
  LogDeliveredDisplayEvents(out_ring, count);
  return count;
#endif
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
  dpy->output.display = dpy;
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
    cb(ud, &display->registry, 5, "wl_output", 3);
    cb(ud, &display->registry, 6, "wl_subcompositor", 1);
    cb(ud, &display->registry, 7, "wl_data_device_manager", 3);
  }
  return fex_wl_roundtrip(display->handle);
}

int fex_wl_display_dispatch(wl_display* display) {
  if (!display) {
    return -1;
  }
  FexWlEventRing ring{};
  ring.capacity = FEX_WL_EVENT_RING_CAPACITY;
  const int32_t count = fex::wl::PollDisplayEvents(
      display, &ring, FEX_WL_EVENT_RING_CAPACITY);

  bool should_sync_clip = false;
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    if (!g_data_devices.empty()) {
      if (count > 0 || (g_idle_polls_since_clip_sync % 16u) == 0u) {
        should_sync_clip = true;
        g_idle_polls_since_clip_sync = 1u;
      } else {
        ++g_idle_polls_since_clip_sync;
      }
    }
  }
  if (should_sync_clip && SyncHostClipboard()) {
    NotifyDataDevicesClipboardChanged();
  }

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
  if (iface == "wl_output") return &registry->display->output;
  if (iface == "wl_subcompositor") return &registry->display->subcompositor;
  if (iface == "wl_data_device_manager") return &registry->display->data_device_manager;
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
#if defined(__wasm__)
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    g_wasm_surfaces.push_back(surf);
  }
#endif
  return surf;
}

void fex_wl_surface_attach(wl_surface* surface, wl_buffer* buffer, int32_t x, int32_t y) {
  (void)x;
  (void)y;
  if (!surface) {
    return;
  }
  if (!buffer) {
    surface->has_attached = false;
    return;
  }
  if (!buffer->pool || !buffer->pool->mapped || buffer->offset < 0 ||
      static_cast<size_t>(buffer->offset) > buffer->pool->size) {
    return;
  }
  const uint8_t* pixels = buffer->pool->mapped + buffer->offset;
  fex::wl::SetSurfaceAttachedPixels(surface, pixels, buffer->width, buffer->height, buffer->stride,
                                    buffer->format);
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
#if defined(__wasm__)
  if (surface->has_attached && surface->attached_w > 0 && surface->attached_h > 0) {
    const uint32_t w = surface->attached_w;
    const uint32_t h = surface->attached_h;
    const uint32_t stride = surface->attached_stride;
    surface->disp_pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
    if (surface->attached_format == WL_SHM_FORMAT_ARGB8888 && stride == w * 4u) {
      std::memcpy(surface->disp_pixels.data(), surface->attached_pixels.data(),
                  static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
    } else {
      for (uint32_t row = 0; row < h; ++row) {
        const uint8_t* src_row =
            surface->attached_pixels.data() + static_cast<size_t>(row) * static_cast<size_t>(stride);
        uint32_t* dst_row = surface->disp_pixels.data() + static_cast<size_t>(row) * static_cast<size_t>(w);
        for (uint32_t col = 0; col < w; ++col) {
          dst_row[col] = ConvertWlPixelToARGB8888(surface->attached_format, src_row + col * 4u);
        }
      }
    }
    if (surface->disp_handle > 0 && (surface->disp_w != w || surface->disp_h != h)) {
      fex_disp_surface_destroy(surface->disp_handle);
      surface->disp_handle = 0;
    }
    if (surface->disp_handle <= 0) {
      surface->disp_handle = fex_disp_surface_create(
          w, h, FEX_DISP_FORMAT_ARGB8888,
          static_cast<uint64_t>(reinterpret_cast<uintptr_t>(surface->disp_pixels.data())), w * 4u);
      surface->disp_w = w;
      surface->disp_h = h;
    }
    if (surface->disp_handle > 0) {
      fex_disp_surface_present(surface->disp_handle, 0, 0, w, h, 0);
      std::lock_guard<std::mutex> lock(g_wl_mutex);
      surface->commit_seq = ++g_wasm_commit_seq;
    }
  }
#endif
  fex_wl_commit_surface(surface->surface_id);
}

void fex_wl_surface_destroy(wl_surface* surface) {
  if (!surface) {
    return;
  }
  if (surface->display) {
    auto& tls = surface->display->toplevels;
    for (auto* tl : tls) {
      if (tl && tl->xdg_surf && tl->xdg_surf->surface == surface) {
        tl->xdg_surf->surface = nullptr;
      }
    }
    tls.erase(std::remove_if(tls.begin(), tls.end(), [](const xdg_toplevel* tl) {
                return !tl || !tl->xdg_surf || !tl->xdg_surf->surface;
              }),
              tls.end());
  }
#if defined(__wasm__)
  if (surface->disp_handle > 0) {
    fex_disp_surface_destroy(surface->disp_handle);
    surface->disp_handle = 0;
  }
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    g_wasm_surfaces.erase(std::remove(g_wasm_surfaces.begin(), g_wasm_surfaces.end(), surface),
                          g_wasm_surfaces.end());
  }
#endif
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

void* fex_wl_shm_pool_get_data(wl_shm_pool* pool) {
  return fex::wl::GetShmPoolData(pool);
}

static void ReleaseHostShmPool(wl_shm_pool* pool) {
  if (!pool) {
    return;
  }
  bool should_free = false;
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    if (pool->refcount > 0) {
      --pool->refcount;
    }
    should_free = (pool->refcount == 0);
  }
  if (should_free) {
    if (pool->is_mmap && pool->mapped) {
      ::munmap(pool->mapped, pool->size);
    }
    delete pool;
  }
}

wl_buffer* fex_wl_shm_pool_create_buffer(wl_shm_pool* pool, int32_t offset, int32_t width,
                                         int32_t height, int32_t stride, uint32_t format) {
  if (!pool || offset < 0 || width <= 0 || height <= 0 || stride <= 0 ||
      static_cast<uint64_t>(stride) < static_cast<uint64_t>(width) * 4u) {
    return nullptr;
  }
  const size_t h = static_cast<size_t>(height);
  const size_t s = static_cast<size_t>(stride);
  const size_t off = static_cast<size_t>(offset);
  if (h > std::numeric_limits<size_t>::max() / s) {
    return nullptr;
  }
  const size_t byte_size = h * s;
  if (off > pool->size || byte_size > pool->size - off) {
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    ++pool->refcount;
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
  ReleaseHostShmPool(pool);
}

void fex_wl_buffer_destroy(wl_buffer* buffer) {
  if (!buffer) {
    return;
  }
  ReleaseHostShmPool(buffer->pool);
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
  xdg_surf->surface->has_toplevel = true;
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

struct wl_subsurface {
  wl_surface* surface = nullptr;
  wl_surface* parent = nullptr;
  int32_t x = 0;
  int32_t y = 0;
  bool sync = true;
  uint32_t z_order = 0;
};

struct wl_data_source {
  std::vector<std::string> mime_types;
  std::string clipboard_text;
};

struct wl_data_device {
  wl_seat* seat = nullptr;
  wl_data_source* selection = nullptr;
  uint32_t selection_serial = 0;
  void (**listener)(void) = nullptr;
  void* data = nullptr;
};

struct wl_data_offer {
  std::vector<std::string> mime_types;
};

static std::atomic<uint32_t> g_next_subsurface_z{1};

static bool SyncHostClipboard() noexcept {
  static constexpr size_t kClipBufSize = 65536;
  std::lock_guard<std::mutex> lock(g_wl_mutex);
  if (g_clipboard_scratch.size() < kClipBufSize) {
    g_clipboard_scratch.resize(kClipBufSize);
  }
  const int32_t n = fex_disp_clipboard_get(
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(g_clipboard_scratch.data())),
      static_cast<uint32_t>(kClipBufSize - 1));
  if (n <= 0) {
    return false;
  }
  const size_t len = std::min<size_t>(static_cast<size_t>(n), kClipBufSize - 1);
  if (g_wl_clipboard_text.size() == len &&
      std::memcmp(g_wl_clipboard_text.data(), g_clipboard_scratch.data(), len) == 0) {
    return false;
  }
  g_wl_clipboard_text.assign(g_clipboard_scratch.data(), len);
  return true;
}

static void NotifyDataDevicesClipboardChanged() noexcept {
  std::vector<wl_data_device*> devs;
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    devs = g_data_devices;
  }
  for (wl_data_device* dev : devs) {
    if (!dev || !dev->listener) continue;
    auto* offer = new wl_data_offer();
    offer->mime_types.emplace_back("text/plain;charset=utf-8");
    offer->mime_types.emplace_back("UTF8_STRING");
    if (dev->listener[0]) {
      using OfferFn = void (*)(void*, wl_data_device*, wl_data_offer*);
      reinterpret_cast<OfferFn>(dev->listener[0])(dev->data, dev, offer);
    }
    if (dev->listener[5]) {
      using SelFn = void (*)(void*, wl_data_device*, wl_data_offer*);
      reinterpret_cast<SelFn>(dev->listener[5])(dev->data, dev, offer);
    }
  }
}

wl_subsurface* fex_wl_subcompositor_get_subsurface(wl_subcompositor* subcompositor,
                                                   wl_surface* surface, wl_surface* parent) {
  (void)subcompositor;
  if (!surface || !parent) {
    return nullptr;
  }
  auto* sub = new wl_subsurface();
  sub->surface = surface;
  sub->parent = parent;
  sub->z_order = g_next_subsurface_z.fetch_add(1, std::memory_order_relaxed);
  return sub;
}

void fex_wl_subsurface_set_position(wl_subsurface* subsurface, int32_t x, int32_t y) {
  if (!subsurface) return;
  subsurface->x = x;
  subsurface->y = y;
}

void fex_wl_subsurface_place_above(wl_subsurface* subsurface, wl_surface* sibling) {
  (void)sibling;
  if (!subsurface) return;
  subsurface->z_order = g_next_subsurface_z++;
}

void fex_wl_subsurface_place_below(wl_subsurface* subsurface, wl_surface* sibling) {
  (void)sibling;
  if (!subsurface) return;
  subsurface->z_order = 0;
}

void fex_wl_subsurface_set_sync(wl_subsurface* subsurface) {
  if (subsurface) subsurface->sync = true;
}

void fex_wl_subsurface_set_desync(wl_subsurface* subsurface) {
  if (subsurface) subsurface->sync = false;
}

void fex_wl_subsurface_destroy(wl_subsurface* subsurface) {
  delete subsurface;
}

wl_data_source* fex_wl_data_device_manager_create_data_source(wl_data_device_manager* mgr) {
  (void)mgr;
  return new wl_data_source();
}

wl_data_device* fex_wl_data_device_manager_get_data_device(wl_data_device_manager* mgr,
                                                             wl_seat* seat) {
  (void)mgr;
  auto* dev = new wl_data_device();
  dev->seat = seat;
  std::lock_guard<std::mutex> lock(g_wl_mutex);
  g_data_devices.push_back(dev);
  return dev;
}

int fex_wl_data_device_add_listener(wl_data_device* device, void (**listener)(void), void* data) {
  if (!device || !listener) return -1;
  device->listener = listener;
  device->data = data;
  std::lock_guard<std::mutex> lock(g_wl_mutex);
  g_idle_polls_since_clip_sync = 0;
  return 0;
}

void fex_wl_data_source_offer(wl_data_source* source, const char* mime_type) {
  if (!source || !mime_type) return;
  static constexpr char kClipPrefix[] = "__fex_clipboard_utf8__:";
  static constexpr size_t kClipPrefixLen = sizeof(kClipPrefix) - 1;
  if (std::strncmp(mime_type, kClipPrefix, kClipPrefixLen) == 0) {
    source->clipboard_text.assign(mime_type + kClipPrefixLen);
    return;
  }
  source->mime_types.emplace_back(mime_type);
}

void fex_wl_data_source_destroy(wl_data_source* source) {
  delete source;
}

void fex_wl_clipboard_set_text(const char* text, uint32_t len) {
  std::string copy;
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    if (text && len > 0) {
      g_wl_clipboard_text.assign(text, len);
    } else {
      g_wl_clipboard_text.clear();
    }
    copy = g_wl_clipboard_text;
  }
  (void)fex_disp_clipboard_set(
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(copy.data())),
      static_cast<uint32_t>(copy.size()));
}

uint32_t fex_wl_clipboard_get_text(char* out_buf, uint32_t max_len) {
  (void)SyncHostClipboard();
  std::lock_guard<std::mutex> lock(g_wl_mutex);
  const uint32_t len = static_cast<uint32_t>(g_wl_clipboard_text.size());
  if (out_buf && max_len > 0) {
    const uint32_t copy_len = std::min<uint32_t>(len, max_len - 1u);
    if (copy_len > 0) {
      std::memcpy(out_buf, g_wl_clipboard_text.data(), copy_len);
    }
    out_buf[copy_len] = '\0';
  }
  return len;
}

void fex_wl_data_device_set_selection(wl_data_device* device, wl_data_source* source,
                                      uint32_t serial) {
  if (!device) return;
  device->selection = source;
  device->selection_serial = serial;
  std::string copy;
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    if (source && !source->clipboard_text.empty()) {
      g_wl_clipboard_text = source->clipboard_text;
    }
    copy = g_wl_clipboard_text;
  }
  (void)fex_disp_clipboard_set(
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(copy.data())),
      static_cast<uint32_t>(copy.size()));
}

void fex_wl_data_offer_receive(wl_data_offer* offer, const char* mime_type, int32_t fd) {
  (void)offer;
  (void)mime_type;
  if (fd < 0) {
    return;
  }
  (void)SyncHostClipboard();
  std::string text;
  {
    std::lock_guard<std::mutex> lock(g_wl_mutex);
    text = g_wl_clipboard_text;
  }
  size_t off = 0;
  while (off < text.size()) {
    errno = 0;
    const ssize_t n = ::write(fd, text.data() + off, text.size() - off);
    if (n > 0) {
      off += static_cast<size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      break;
    }
  }
  ::close(fd);
}

void fex_wl_data_offer_destroy(wl_data_offer* offer) {
  delete offer;
}

struct xdg_positioner {
  xdg_wm_base* wm_base = nullptr;
  int32_t width = 0;
  int32_t height = 0;
  int32_t anchor_x = 0;
  int32_t anchor_y = 0;
  int32_t anchor_w = 0;
  int32_t anchor_h = 0;
  uint32_t anchor = 0;
  uint32_t gravity = 0;
  int32_t offset_x = 0;
  int32_t offset_y = 0;
};

struct xdg_popup {
  xdg_surface* xdg_surf = nullptr;
  xdg_surface* parent = nullptr;
  int32_t x = 0;
  int32_t y = 0;
  int32_t width = 1;
  int32_t height = 1;
};

xdg_positioner* fex_xdg_wm_base_create_positioner(xdg_wm_base* wm_base) {
  auto* pos = new xdg_positioner();
  pos->wm_base = wm_base;
  return pos;
}

void fex_xdg_positioner_set_size(xdg_positioner* positioner, int32_t width, int32_t height) {
  if (!positioner) return;
  positioner->width = width;
  positioner->height = height;
}

void fex_xdg_positioner_set_anchor_rect(xdg_positioner* positioner, int32_t x, int32_t y,
                                        int32_t width, int32_t height) {
  if (!positioner) return;
  positioner->anchor_x = x;
  positioner->anchor_y = y;
  positioner->anchor_w = width;
  positioner->anchor_h = height;
}

void fex_xdg_positioner_set_anchor(xdg_positioner* positioner, uint32_t anchor) {
  if (positioner) positioner->anchor = anchor;
}

void fex_xdg_positioner_set_gravity(xdg_positioner* positioner, uint32_t gravity) {
  if (positioner) positioner->gravity = gravity;
}

void fex_xdg_positioner_set_offset(xdg_positioner* positioner, int32_t x, int32_t y) {
  if (!positioner) return;
  positioner->offset_x = x;
  positioner->offset_y = y;
}

void fex_xdg_positioner_destroy(xdg_positioner* positioner) {
  delete positioner;
}

xdg_popup* fex_xdg_surface_get_popup(xdg_surface* xdg_surf, xdg_surface* parent,
                                     xdg_positioner* positioner) {
  if (!xdg_surf) return nullptr;
  auto* popup = new xdg_popup();
  popup->xdg_surf = xdg_surf;
  popup->parent = parent;
  if (positioner) {
    popup->x = positioner->anchor_x + positioner->offset_x;
    popup->y = positioner->anchor_y + positioner->offset_y;
    popup->width = positioner->width > 0 ? positioner->width : 1;
    popup->height = positioner->height > 0 ? positioner->height : 1;
  }
  return popup;
}

void fex_xdg_popup_destroy(xdg_popup* popup) {
  delete popup;
}

} // extern "C"
