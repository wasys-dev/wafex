// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {

bool TryHandleGuiBridgeSyscall(FEXCore::Core::CpuStateFrame* Frame) noexcept;

#if !defined(__wasm__)
struct GuiBridgeHostDispatch {
  int32_t (*disp_surface_create)(uint32_t width, uint32_t height, uint32_t format,
                                 uint64_t shm_ptr, uint32_t stride_bytes, void* userdata);
  int32_t (*disp_surface_destroy)(int32_t handle, void* userdata);
  int32_t (*disp_surface_present)(int32_t handle, uint32_t x, uint32_t y,
                                  uint32_t w, uint32_t h, uint32_t flags, void* userdata);
  int32_t (*disp_poll_events)(int32_t handle, uint64_t ring_ptr, uint32_t max_events, void* userdata);
  int32_t (*gpu_context_create)(int32_t disp_handle, uint64_t cmd_ring_ptr, uint32_t cmd_ring_bytes,
                                uint64_t staging_ptr, uint32_t staging_bytes, void* userdata);
  int32_t (*gpu_context_destroy)(int32_t ctx_handle, void* userdata);
  int32_t (*gpu_submit)(int32_t ctx_handle, uint32_t write_offset, uint32_t flags, void* userdata);
  void* userdata;
};

void SetGuiBridgeHostDispatch(const GuiBridgeHostDispatch* Dispatch) noexcept;
#endif

} // namespace FEX::HLE
