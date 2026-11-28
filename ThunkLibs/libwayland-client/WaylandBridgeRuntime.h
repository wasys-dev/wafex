// SPDX-License-Identifier: MIT
#pragma once

#include "FEXWasm/WaylandBridgeABI.h"
#include "WaylandThinABI.h"

#ifdef __cplusplus
extern "C" {
#endif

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
