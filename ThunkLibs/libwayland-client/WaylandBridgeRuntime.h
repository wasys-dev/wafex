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
void fex_wl_data_offer_receive(wl_data_offer* offer, const char* mime_type, int32_t fd);
void fex_wl_data_offer_destroy(wl_data_offer* offer);

int FEXWasmWaylandUploadSurfacePixels(wl_surface* surface, uint64_t src_pixels_guest_addr,
                                      int32_t width, int32_t height, int32_t stride,
                                      uint32_t format);
int FEXWasmWaylandPollEvents(wl_display* display, uint64_t out_ring_guest_addr,
                             uint32_t max_events);

#ifdef __cplusplus
}
#endif

namespace fex::wl {

void ResetWaylandBridgeForTesting() noexcept;
void* GetShmPoolData(wl_shm_pool* pool) noexcept;
int32_t GetSurfaceId(const wl_surface* surface) noexcept;
int SetSurfaceAttachedPixels(wl_surface* surface, const void* pixels, int32_t width,
                             int32_t height, int32_t stride, uint32_t format) noexcept;
int PollDisplayEvents(wl_display* display, FexWlEventRing* out_ring,
                      uint32_t max_events) noexcept;

} // namespace fex::wl
