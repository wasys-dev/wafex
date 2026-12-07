// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|wayland-client
$end_info$
*/

#include "WaylandBridgeRuntime.h"
#include "common/Host.h"
#include "FEXWasm/ThunkArguments.h"

#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>

#include "thunkgen_host_libwayland-client.inl"

namespace {

struct FreeDeleter {
  void operator()(void* p) const noexcept { std::free(p); }
};

template <typename T>
using HostBuf = std::unique_ptr<T[], FreeDeleter>;

template <typename T>
HostBuf<T> AllocHostBuf(size_t count) noexcept {
  if (count == 0) {
    return {};
  }
  return HostBuf<T>{static_cast<T*>(std::calloc(count, sizeof(T)))};
}

bool ReadGuestCString(const char* guest_str, char* out_buf, size_t capacity,
                      const char** out_ptr) noexcept {
  if (!guest_str) {
    *out_ptr = nullptr;
    return true;
  }
  size_t len = 0;
  const auto res = FEXWasmReadThunkString(
      out_buf, reinterpret_cast<uint64_t>(guest_str), capacity, &len);
  if (res == FEXWasmThunkStringReadResult::GuestFault) {
    return false;
  }
  *out_ptr = (res == FEXWasmThunkStringReadResult::Success) ? out_buf : "";
  return true;
}

} // namespace

static wl_display* fexfn_impl_libwayland_client_fex_wl_display_connect(const char* name) {
  char name_buf[256] = {};
  const char* host_name = nullptr;
  if (!ReadGuestCString(name, name_buf, sizeof(name_buf), &host_name)) {
    return nullptr;
  }
  return ::fex_wl_display_connect(host_name);
}

static void fexfn_impl_libwayland_client_fex_wl_display_disconnect(wl_display* display) {
  ::fex_wl_display_disconnect(display);
}

static int fexfn_impl_libwayland_client_fex_wl_display_dispatch(wl_display* display) {
  return ::fex_wl_display_dispatch(display);
}

static int fexfn_impl_libwayland_client_fex_wl_display_roundtrip(wl_display* display) {
  return ::fex_wl_display_roundtrip(display);
}

static wl_registry* fexfn_impl_libwayland_client_fex_wl_display_get_registry(wl_display* display) {
  return ::fex_wl_display_get_registry(display);
}

static int fexfn_impl_libwayland_client_fex_wl_registry_add_listener(
    wl_registry* registry, const wl_registry_listener* listener, void* data) {
  (void)listener;
  (void)data;
  return registry ? 0 : -1;
}

static void* fexfn_impl_libwayland_client_fex_wl_registry_bind(wl_registry* registry,
                                                               uint32_t name,
                                                               const wl_interface* interface,
                                                               uint32_t version) {
  if (!registry || !interface) {
    return nullptr;
  }
  wl_interface local_iface{};
  if (!FEXWasmReadThunkArguments(&local_iface, reinterpret_cast<uint64_t>(interface),
                                 sizeof(local_iface))) {
    return nullptr;
  }
  char iface_name_buf[128] = {};
  const char* host_iface_name = nullptr;
  if (!ReadGuestCString(local_iface.name, iface_name_buf, sizeof(iface_name_buf),
                        &host_iface_name) ||
      !host_iface_name) {
    return nullptr;
  }
  const wl_interface host_iface{host_iface_name, local_iface.version};
  return ::fex_wl_registry_bind(registry, name, &host_iface, version);
}

static wl_surface* fexfn_impl_libwayland_client_fex_wl_compositor_create_surface(
    wl_compositor* compositor) {
  return ::fex_wl_compositor_create_surface(compositor);
}

static void fexfn_impl_libwayland_client_fex_wl_surface_attach(wl_surface* surface,
                                                               wl_buffer* buffer, int32_t x,
                                                               int32_t y) {
  ::fex_wl_surface_attach(surface, buffer, x, y);
}

static void fexfn_impl_libwayland_client_fex_wl_surface_damage(wl_surface* surface, int32_t x,
                                                               int32_t y, int32_t width,
                                                               int32_t height) {
  ::fex_wl_surface_damage(surface, x, y, width, height);
}

static void fexfn_impl_libwayland_client_fex_wl_surface_commit(wl_surface* surface) {
  ::fex_wl_surface_commit(surface);
}

static void fexfn_impl_libwayland_client_fex_wl_surface_destroy(wl_surface* surface) {
  ::fex_wl_surface_destroy(surface);
}

static wl_shm_pool* fexfn_impl_libwayland_client_fex_wl_shm_create_pool(wl_shm* shm, int32_t fd,
                                                                        int32_t size) {
  return ::fex_wl_shm_create_pool(shm, fd, size);
}

static void* fexfn_impl_libwayland_client_fex_wl_shm_pool_get_data(wl_shm_pool* pool) {
  return ::fex_wl_shm_pool_get_data(pool);
}

static wl_buffer* fexfn_impl_libwayland_client_fex_wl_shm_pool_create_buffer(
    wl_shm_pool* pool, int32_t offset, int32_t width, int32_t height, int32_t stride,
    uint32_t format) {
  return ::fex_wl_shm_pool_create_buffer(pool, offset, width, height, stride, format);
}

static void fexfn_impl_libwayland_client_fex_wl_shm_pool_destroy(wl_shm_pool* pool) {
  ::fex_wl_shm_pool_destroy(pool);
}

static void fexfn_impl_libwayland_client_fex_wl_buffer_destroy(wl_buffer* buffer) {
  ::fex_wl_buffer_destroy(buffer);
}

static xdg_surface* fexfn_impl_libwayland_client_fex_xdg_wm_base_get_xdg_surface(
    xdg_wm_base* wm_base, wl_surface* surface) {
  return ::fex_xdg_wm_base_get_xdg_surface(wm_base, surface);
}

static xdg_toplevel* fexfn_impl_libwayland_client_fex_xdg_surface_get_toplevel(
    xdg_surface* xdg_surf) {
  return ::fex_xdg_surface_get_toplevel(xdg_surf);
}

static void fexfn_impl_libwayland_client_fex_xdg_toplevel_set_title(xdg_toplevel* toplevel,
                                                                    const char* title) {
  char title_buf[512] = {};
  const char* host_title = nullptr;
  if (!ReadGuestCString(title, title_buf, sizeof(title_buf), &host_title)) {
    return;
  }
  ::fex_xdg_toplevel_set_title(toplevel, host_title);
}

static int fexfn_impl_libwayland_client_fex_xdg_toplevel_add_listener(
    xdg_toplevel* toplevel, const xdg_toplevel_listener* listener, void* data) {
  (void)listener;
  (void)data;
  return toplevel ? 0 : -1;
}

static wl_keyboard* fexfn_impl_libwayland_client_fex_wl_seat_get_keyboard(wl_seat* seat) {
  return ::fex_wl_seat_get_keyboard(seat);
}

static wl_pointer* fexfn_impl_libwayland_client_fex_wl_seat_get_pointer(wl_seat* seat) {
  return ::fex_wl_seat_get_pointer(seat);
}

static int fexfn_impl_libwayland_client_fex_wl_keyboard_add_listener(
    wl_keyboard* keyboard, const wl_keyboard_listener* listener, void* data) {
  (void)listener;
  (void)data;
  return keyboard ? 0 : -1;
}

static int fexfn_impl_libwayland_client_fex_wl_pointer_add_listener(
    wl_pointer* pointer, const wl_pointer_listener* listener, void* data) {
  (void)listener;
  (void)data;
  return pointer ? 0 : -1;
}

static int fexfn_impl_libwayland_client_FEXWasmWaylandUploadSurfacePixels(
    wl_surface* surface, uint64_t src_pixels_guest_addr, int32_t width, int32_t height,
    int32_t stride, uint32_t format) {
  if (!surface || !src_pixels_guest_addr || width <= 0 || height <= 0 || stride <= 0 ||
      static_cast<uint64_t>(stride) < static_cast<uint64_t>(width) * 4u ||
      static_cast<size_t>(height) > std::numeric_limits<size_t>::max() / static_cast<size_t>(stride)) {
    return -1;
  }
  const size_t total_bytes = static_cast<size_t>(height) * static_cast<size_t>(stride);
  uint8_t stack_pixels[4096];
  HostBuf<uint8_t> heap_pixels;
  uint8_t* dst_pixels = stack_pixels;
  if (total_bytes > sizeof(stack_pixels)) {
    heap_pixels = AllocHostBuf<uint8_t>(total_bytes);
    dst_pixels = heap_pixels.get();
  }
  if (!dst_pixels ||
      !FEXWasmReadThunkArguments(dst_pixels, src_pixels_guest_addr, total_bytes)) {
    return -1;
  }
  return fex::wl::SetSurfaceAttachedPixels(surface, dst_pixels, width, height, stride,
                                           format);
}

static int fexfn_impl_libwayland_client_FEXWasmWaylandPollEvents(wl_display* display,
                                                                 uint64_t out_ring_guest_addr,
                                                                 uint32_t max_events) {
  if (!display || !out_ring_guest_addr || max_events == 0) {
    return 0;
  }
  FexWlEventRing local_ring{};
  const int count = fex::wl::PollDisplayEvents(display, &local_ring, max_events);
  if (count > 0 &&
      !FEXWasmWriteThunkResult(out_ring_guest_addr, &local_ring, sizeof(local_ring))) {
    return -1;
  }
  return count;
}

static wl_subsurface* fexfn_impl_libwayland_client_fex_wl_subcompositor_get_subsurface(
    wl_subcompositor* sc, wl_surface* surf, wl_surface* parent) {
  return ::fex_wl_subcompositor_get_subsurface(sc, surf, parent);
}
static void fexfn_impl_libwayland_client_fex_wl_subsurface_set_position(
    wl_subsurface* sub, int32_t x, int32_t y) {
  ::fex_wl_subsurface_set_position(sub, x, y);
}
static void fexfn_impl_libwayland_client_fex_wl_subsurface_place_above(
    wl_subsurface* sub, wl_surface* sibling) {
  ::fex_wl_subsurface_place_above(sub, sibling);
}
static void fexfn_impl_libwayland_client_fex_wl_subsurface_place_below(
    wl_subsurface* sub, wl_surface* sibling) {
  ::fex_wl_subsurface_place_below(sub, sibling);
}
static void fexfn_impl_libwayland_client_fex_wl_subsurface_set_sync(wl_subsurface* sub) {
  ::fex_wl_subsurface_set_sync(sub);
}
static void fexfn_impl_libwayland_client_fex_wl_subsurface_set_desync(wl_subsurface* sub) {
  ::fex_wl_subsurface_set_desync(sub);
}
static void fexfn_impl_libwayland_client_fex_wl_subsurface_destroy(wl_subsurface* sub) {
  ::fex_wl_subsurface_destroy(sub);
}
static wl_data_source* fexfn_impl_libwayland_client_fex_wl_data_device_manager_create_data_source(
    wl_data_device_manager* mgr) {
  return ::fex_wl_data_device_manager_create_data_source(mgr);
}
static wl_data_device* fexfn_impl_libwayland_client_fex_wl_data_device_manager_get_data_device(
    wl_data_device_manager* mgr, wl_seat* seat) {
  return ::fex_wl_data_device_manager_get_data_device(mgr, seat);
}
static void fexfn_impl_libwayland_client_fex_wl_data_source_offer(
    wl_data_source* src, const char* mime_type) {
  if (!mime_type) return;
  char buf[256] = {};
  size_t out_len = 0;
  if (FEXWasmReadThunkString(buf, reinterpret_cast<uint64_t>(mime_type), sizeof(buf), &out_len) ==
      FEXWasmThunkStringReadResult::GuestFault) {
    return;
  }
  ::fex_wl_data_source_offer(src, buf);
}
static void fexfn_impl_libwayland_client_fex_wl_data_source_destroy(wl_data_source* src) {
  ::fex_wl_data_source_destroy(src);
}
static void fexfn_impl_libwayland_client_fex_wl_data_device_set_selection(
    wl_data_device* dev, wl_data_source* src, uint32_t serial) {
  ::fex_wl_data_device_set_selection(dev, src, serial);
}
static void fexfn_impl_libwayland_client_fex_wl_data_offer_receive(
    wl_data_offer* offer, const char* mime_type, int32_t fd) {
  if (!mime_type) return;
  char buf[256] = {};
  size_t out_len = 0;
  if (FEXWasmReadThunkString(buf, reinterpret_cast<uint64_t>(mime_type), sizeof(buf), &out_len) ==
      FEXWasmThunkStringReadResult::GuestFault) {
    return;
  }
  ::fex_wl_data_offer_receive(offer, buf, fd);
}
static void fexfn_impl_libwayland_client_fex_wl_data_offer_destroy(wl_data_offer* offer) {
  ::fex_wl_data_offer_destroy(offer);
}
static void fexfn_impl_libwayland_client_fex_wl_clipboard_set_text(
    const char* text, uint32_t len) {
  if (!text || len == 0) {
    ::fex_wl_clipboard_set_text(nullptr, 0);
    return;
  }
  const uint32_t clamped = len > 65536u ? 65536u : len;
  char stack_buf[1024];
  HostBuf<char> heap_buf;
  char* dst_buf = stack_buf;
  if (clamped + 1u > sizeof(stack_buf)) {
    heap_buf = AllocHostBuf<char>(clamped + 1u);
    dst_buf = heap_buf.get();
  }
  if (!dst_buf) {
    return;
  }
  if (!FEXWasmReadThunkArguments(dst_buf, reinterpret_cast<uint64_t>(text), clamped)) {
    return;
  }
  dst_buf[clamped] = '\0';
  ::fex_wl_clipboard_set_text(dst_buf, clamped);
}
static uint32_t fexfn_impl_libwayland_client_fex_wl_clipboard_get_text(
    char* out_buf, uint32_t max_len) {
  if (!out_buf || max_len == 0) {
    return ::fex_wl_clipboard_get_text(nullptr, 0);
  }
  const uint32_t clamped = max_len > 65536u ? 65536u : max_len;
  char stack_buf[1024];
  HostBuf<char> heap_buf;
  char* dst_buf = stack_buf;
  if (clamped > sizeof(stack_buf)) {
    heap_buf = AllocHostBuf<char>(clamped);
    dst_buf = heap_buf.get();
  }
  if (!dst_buf) {
    return 0;
  }
  const uint32_t total_len = ::fex_wl_clipboard_get_text(dst_buf, clamped);
  const uint32_t write_len = total_len < (clamped - 1u) ? (total_len + 1u) : clamped;
  if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(out_buf), dst_buf, write_len)) {
    return 0;
  }
  return total_len;
}
static xdg_positioner* fexfn_impl_libwayland_client_fex_xdg_wm_base_create_positioner(
    xdg_wm_base* wm_base) {
  return ::fex_xdg_wm_base_create_positioner(wm_base);
}
static void fexfn_impl_libwayland_client_fex_xdg_positioner_set_size(
    xdg_positioner* positioner, int32_t width, int32_t height) {
  ::fex_xdg_positioner_set_size(positioner, width, height);
}
static void fexfn_impl_libwayland_client_fex_xdg_positioner_set_anchor_rect(
    xdg_positioner* positioner, int32_t x, int32_t y, int32_t width, int32_t height) {
  ::fex_xdg_positioner_set_anchor_rect(positioner, x, y, width, height);
}
static void fexfn_impl_libwayland_client_fex_xdg_positioner_set_anchor(
    xdg_positioner* positioner, uint32_t anchor) {
  ::fex_xdg_positioner_set_anchor(positioner, anchor);
}
static void fexfn_impl_libwayland_client_fex_xdg_positioner_set_gravity(
    xdg_positioner* positioner, uint32_t gravity) {
  ::fex_xdg_positioner_set_gravity(positioner, gravity);
}
static void fexfn_impl_libwayland_client_fex_xdg_positioner_set_offset(
    xdg_positioner* positioner, int32_t x, int32_t y) {
  ::fex_xdg_positioner_set_offset(positioner, x, y);
}
static void fexfn_impl_libwayland_client_fex_xdg_positioner_destroy(xdg_positioner* positioner) {
  ::fex_xdg_positioner_destroy(positioner);
}
static xdg_popup* fexfn_impl_libwayland_client_fex_xdg_surface_get_popup(
    xdg_surface* xdg_surf, xdg_surface* parent, xdg_positioner* positioner) {
  return ::fex_xdg_surface_get_popup(xdg_surf, parent, positioner);
}
static void fexfn_impl_libwayland_client_fex_xdg_popup_destroy(xdg_popup* popup) {
  ::fex_xdg_popup_destroy(popup);
}

extern "C" __attribute__((visibility("default"))) ExportEntry* fexthunks_exports_libwayland_client() {
  return exports;
}
