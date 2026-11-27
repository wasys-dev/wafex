// SPDX-License-Identifier: MIT
#pragma once

#include "FEXWasm/WaylandBridgeABI.h"
#include "WaylandThinABI.h"

namespace fex::wl {

void ResetWaylandBridgeForTesting() noexcept;
void* GetShmPoolData(wl_shm_pool* pool) noexcept;
int32_t GetSurfaceId(const wl_surface* surface) noexcept;

} // namespace fex::wl
