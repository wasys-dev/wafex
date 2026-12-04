// SPDX-License-Identifier: MIT
#pragma once

#include "FEXWasm/WaylandBridgeABI.h"
#include "WaylandThinABI.h"

#ifdef __cplusplus
extern "C" {
#endif

struct wl_subcompositor;
struct wl_subsurface;
struct wl_data_device_manager;
struct wl_data_device;
struct wl_data_source;
struct wl_data_offer;
struct xdg_positioner;
struct xdg_popup;

xdg_positioner* fex_xdg_wm_base_create_positioner(xdg_wm_base* wm_base);
void fex_xdg_positioner_set_size(xdg_positioner* positioner, int32_t width, int32_t height);
void fex_xdg_positioner_set_anchor_rect(xdg_positioner* positioner, int32_t x, int32_t y,
                                        int32_t width, int32_t height);
void fex_xdg_positioner_set_anchor(xdg_positioner* positioner, uint32_t anchor);
void fex_xdg_positioner_set_gravity(xdg_positioner* positioner, uint32_t gravity);
void fex_xdg_positioner_set_offset(xdg_positioner* positioner, int32_t x, int32_t y);
void fex_xdg_positioner_destroy(xdg_positioner* positioner);
xdg_popup* fex_xdg_surface_get_popup(xdg_surface* xdg_surf, xdg_surface* parent,
                                     xdg_positioner* positioner);
void fex_xdg_popup_destroy(xdg_popup* popup);

wl_subsurface* fex_wl_subcompositor_get_subsurface(wl_subcompositor* subcompositor,
                                                   wl_surface* surface, wl_surface* parent);
void fex_wl_subsurface_set_position(wl_subsurface* subsurface, int32_t x, int32_t y);
void fex_wl_subsurface_place_above(wl_subsurface* subsurface, wl_surface* sibling);
void fex_wl_subsurface_place_below(wl_subsurface* subsurface, wl_surface* sibling);
void fex_wl_subsurface_set_sync(wl_subsurface* subsurface);
void fex_wl_subsurface_set_desync(wl_subsurface* subsurface);
void fex_wl_subsurface_destroy(wl_subsurface* subsurface);

wl_data_source* fex_wl_data_device_manager_create_data_source(wl_data_device_manager* mgr);
wl_data_device* fex_wl_data_device_manager_get_data_device(wl_data_device_manager* mgr,
                                                             wl_seat* seat);
void fex_wl_data_source_offer(wl_data_source* source, const char* mime_type);
void fex_wl_data_source_destroy(wl_data_source* source);
void fex_wl_data_device_set_selection(wl_data_device* device, wl_data_source* source,
                                      uint32_t serial);
int fex_wl_data_device_add_listener(wl_data_device* device, void (**listener)(void), void* data);
void fex_wl_data_offer_receive(wl_data_offer* offer, const char* mime_type, int32_t fd);
void fex_wl_data_offer_destroy(wl_data_offer* offer);
void fex_wl_clipboard_set_text(const char* text, uint32_t len);
uint32_t fex_wl_clipboard_get_text(char* out_buf, uint32_t max_len);

int FEXWasmWaylandUploadSurfacePixels(wl_surface* surface, uint64_t src_pixels_guest_addr,
                                      int32_t width, int32_t height, int32_t stride,
                                      uint32_t format);
int FEXWasmWaylandPollEvents(wl_display* display, uint64_t out_ring_guest_addr,
                             uint32_t max_events);

#ifdef __cplusplus
}
#endif

namespace fex::wl {

struct InputStats {
  uint64_t poll_calls = 0;
  uint64_t events_polled = 0;
  uint64_t events_translated = 0;
};

void ResetWaylandBridgeForTesting() noexcept;
InputStats GetInputStats() noexcept;
void* GetShmPoolData(wl_shm_pool* pool) noexcept;
int32_t GetSurfaceId(const wl_surface* surface) noexcept;
int SetSurfaceAttachedPixels(wl_surface* surface, const void* pixels, int32_t width,
                             int32_t height, int32_t stride, uint32_t format) noexcept;
int PollDisplayEvents(wl_display* display, FexWlEventRing* out_ring,
                      uint32_t max_events) noexcept;

} // namespace fex::wl
