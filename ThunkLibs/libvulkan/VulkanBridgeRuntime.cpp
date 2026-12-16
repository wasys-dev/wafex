// SPDX-License-Identifier: MIT
#include "VulkanBridgeRuntime.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace {

std::mutex g_vk_mutex;

#if !defined(__wasm__)
FexGpuHostDispatch g_vk_gpu_dispatch{};
#endif

constexpr uint32_t AlignUp8(uint32_t v) noexcept {
  return (v + 7u) & ~7u;
}

bool HostVkDebugEnabled() {
  static std::atomic<int> enabled{-1};
  int val = enabled.load(std::memory_order_acquire);
  if (val < 0) {
    const char* v = std::getenv("FEX_VK_DEBUG");
    val = (v && v[0] == '1' && v[1] == '\0') ? 1 : 0;
    enabled.store(val, std::memory_order_release);
  }
  return val != 0;
}

void WriteHostVkDebug(const char* buf, int n, size_t cap) {
  if (n > 0) {
    const size_t len = static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1;
    [[maybe_unused]] const auto written = ::write(STDERR_FILENO, buf, len);
  }
}

} // namespace

#if defined(__wasm__)
#ifndef WAFEX_GPU_IMPORT_MODULE
#define WAFEX_GPU_IMPORT_MODULE "wasm_gpu_v1"
#endif

extern "C" {

__attribute__((import_module(WAFEX_GPU_IMPORT_MODULE), import_name("buffer_readback")))
int32_t fex_gpu_buffer_readback(int32_t ctx_handle, uint32_t buffer_id, uint64_t offset,
                                uint64_t dst_ptr, uint32_t size_bytes);

} // extern "C"
#else
extern "C" {

__attribute__((weak))
int32_t fex_gpu_buffer_readback(int32_t ctx_handle, uint32_t buffer_id, uint64_t offset,
                                uint64_t dst_ptr, uint32_t size_bytes) {
  (void)ctx_handle;
  (void)buffer_id;
  (void)offset;
  (void)dst_ptr;
  (void)size_bytes;
  return -38;
}

} // extern "C"
#endif

#if !defined(__wasm__)
extern "C" {

void fex_gpu_set_host_dispatch(const FexGpuHostDispatch* dispatch) {
  std::lock_guard<std::mutex> lock(g_vk_mutex);
  if (dispatch) {
    g_vk_gpu_dispatch = *dispatch;
  } else {
    g_vk_gpu_dispatch = FexGpuHostDispatch{};
  }
}

__attribute__((weak))
int32_t fex_gpu_context_create(int32_t disp_handle, uint64_t cmd_ring_ptr,
                               uint32_t cmd_ring_bytes, uint64_t staging_ptr,
                               uint32_t staging_bytes) {
  FexGpuHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_vk_mutex);
    dispatch = g_vk_gpu_dispatch;
  }
  if (dispatch.context_create) {
    return dispatch.context_create(disp_handle, cmd_ring_ptr, cmd_ring_bytes,
                                   staging_ptr, staging_bytes, dispatch.userdata);
  }
  static std::atomic<int32_t> next_ctx{1};
  return next_ctx.fetch_add(1, std::memory_order_relaxed);
}

__attribute__((weak))
int32_t fex_gpu_context_destroy(int32_t ctx_handle) {
  FexGpuHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_vk_mutex);
    dispatch = g_vk_gpu_dispatch;
  }
  if (dispatch.context_destroy) {
    return dispatch.context_destroy(ctx_handle, dispatch.userdata);
  }
  return 0;
}

__attribute__((weak))
int32_t fex_gpu_submit(int32_t ctx_handle, uint32_t write_offset, uint32_t flags) {
  FexGpuHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_vk_mutex);
    dispatch = g_vk_gpu_dispatch;
  }
  if (dispatch.submit) {
    return dispatch.submit(ctx_handle, write_offset, flags, dispatch.userdata);
  }
  return 0;
}

} // extern "C"
#endif

struct VkInstance_T {
  uint32_t id = 0;
  uint32_t api_version = 0;
  VkPhysicalDevice physical_device = nullptr;
};

struct VkPhysicalDevice_T {
  VkInstance instance = nullptr;
};

struct VkQueue_T {
  uint32_t id = 1;
  VkDevice device = nullptr;
};

struct VkDevice_T {
  struct ReplayRecord {
    std::vector<uint8_t> packet;
    std::vector<uint8_t> staging_data;
  };

  uint32_t id = 0;
  int32_t ctx_handle = 0;
  VkInstance instance = nullptr;
  VkQueue_T default_queue{};
  std::recursive_mutex mu;
  std::mutex fence_wait_mu;
  std::condition_variable fence_wait_cv;
  std::atomic<bool> destroying{false};
  std::atomic<uint32_t> active_fence_waiters{0};
  std::atomic<uint32_t> gpu_written_count{0};
  std::vector<uint8_t> ring_storage;
  std::vector<uint8_t> staging_storage;
  uint32_t staging_offset = 0;
  std::atomic<uint32_t> next_resource_id{1};
  bool submitted_once = false;
  bool replaying = false;
  std::vector<ReplayRecord> replay_records;
  std::unordered_map<uint32_t, std::vector<FexGpuVkCmdCreateBindGroup>> bind_group_replay;
  std::vector<VkDeviceMemory_T*> mapped_memories;
  std::unordered_map<uint32_t, VkBuffer_T*> buffers_by_id;
  std::unordered_map<uint32_t, VkImage_T*> images_by_id;
  std::vector<FexVkReadbackSyncRange> pending_guest_sync_ranges;
  std::vector<std::pair<VkDeviceSize, VkDeviceSize>> upload_dirty_runs;
  std::vector<std::pair<size_t, size_t>> upload_buffer_run_ranges;

  FexGpuCmdRingHeader* Header() noexcept {
    return reinterpret_cast<FexGpuCmdRingHeader*>(ring_storage.data());
  }

  uint8_t* RingData() noexcept {
    return ring_storage.data() + sizeof(FexGpuCmdRingHeader);
  }

  static bool IsReplayCommandType(uint16_t type) noexcept {
    switch (type) {
      case FEX_GPU_VK_CMD_CREATE_DEVICE:
      case FEX_GPU_VK_CMD_CREATE_SWAPCHAIN:
      case FEX_GPU_VK_CMD_CREATE_BUFFER:
      case FEX_GPU_VK_CMD_CREATE_IMAGE:
      case FEX_GPU_VK_CMD_CREATE_IMAGE_EXT:
      case FEX_GPU_VK_CMD_CREATE_IMAGE_VIEW:
      case FEX_GPU_VK_CMD_CREATE_IMAGE_VIEW_EXT:
      case FEX_GPU_VK_CMD_CREATE_SAMPLER:
      case FEX_GPU_VK_CMD_CREATE_SHADER_MODULE:
      case FEX_GPU_VK_CMD_SET_VERTEX_LAYOUT:
      case FEX_GPU_VK_CMD_CREATE_GRAPHICS_PIPELINE:
      case FEX_GPU_VK_CMD_CREATE_COMPUTE_PIPELINE:
      case FEX_GPU_VK_CMD_CREATE_BIND_GROUP:
      case FEX_GPU_VK_CMD_CREATE_PIPELINE_LAYOUT:
        return true;
      default:
        return false;
    }
  }

  int32_t SubmitLocked(uint32_t flags) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    auto* hdr = Header();
    if (!hdr || ctx_handle <= 0) {
      return -1;
    }
    ++hdr->submit_seq;
    int32_t rc = fex_gpu_submit(ctx_handle, hdr->write_offset, flags);
    if (rc == -9) {
      const int32_t old_ctx = ctx_handle;
      const int32_t new_ctx = fex_gpu_context_create(
          1, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ring_storage.data())),
          static_cast<uint32_t>(ring_storage.size()),
          static_cast<uint64_t>(reinterpret_cast<uintptr_t>(staging_storage.data())),
          static_cast<uint32_t>(staging_storage.size()));
      if (new_ctx > 0) {
        ctx_handle = new_ctx;
        if (HostVkDebugEnabled()) {
          static std::atomic<uint32_t> rebind_count{0};
          const uint32_t idx = rebind_count.fetch_add(1u, std::memory_order_relaxed);
          if (idx < 16u) {
            char buf[160];
            const int n = std::snprintf(
                buf, sizeof(buf),
                "[fex-vk-host] vkSubmit rebind #%u dev=%u old_ctx=%d new_ctx=%d replay=%zu\n",
                idx + 1u, id, old_ctx, new_ctx,
                replay_records.size() + bind_group_replay.size());
            WriteHostVkDebug(buf, n, sizeof(buf));
          }
        }
        if (submitted_once && (!replay_records.empty() || !bind_group_replay.empty())) {
          const uint32_t cap = hdr->data_bytes;
          std::vector<uint8_t> saved_ring;
          if (hdr->write_offset >= hdr->read_offset) {
            const uint32_t len = hdr->write_offset - hdr->read_offset;
            saved_ring.assign(RingData() + hdr->read_offset, RingData() + hdr->read_offset + len);
          } else {
            const uint32_t tail = cap - hdr->read_offset;
            saved_ring.reserve(tail + hdr->write_offset);
            saved_ring.insert(saved_ring.end(), RingData() + hdr->read_offset, RingData() + cap);
            saved_ring.insert(saved_ring.end(), RingData(), RingData() + hdr->write_offset);
          }
          std::vector<uint8_t> saved_staging(staging_storage.begin(),
                                             staging_storage.begin() + staging_offset);

          hdr->read_offset = 0u;
          hdr->write_offset = 0u;
          staging_offset = 0u;
          replaying = true;
          for (const auto& rec : replay_records) {
            std::vector<uint8_t> pkt = rec.packet;
            if (!rec.staging_data.empty()) {
              const uint32_t new_off =
                  AllocStaging(rec.staging_data.data(), static_cast<uint32_t>(rec.staging_data.size()));
              if (new_off != UINT32_MAX) {
                const auto* rhdr = reinterpret_cast<const FexGpuCmdHeader*>(pkt.data());
                if (rhdr->type == FEX_GPU_VK_CMD_CREATE_SHADER_MODULE &&
                    pkt.size() >= sizeof(FexGpuVkCmdCreateShaderModule)) {
                  auto* sp = reinterpret_cast<FexGpuVkCmdCreateShaderModule*>(pkt.data());
                  sp->staging_offset = new_off;
                } else if (rhdr->type == FEX_GPU_VK_CMD_SET_VERTEX_LAYOUT &&
                           pkt.size() >= sizeof(FexGpuVkCmdSetVertexLayout)) {
                  auto* vp = reinterpret_cast<FexGpuVkCmdSetVertexLayout*>(pkt.data());
                  vp->staging_offset = new_off;
                } else if (rhdr->type == FEX_GPU_VK_CMD_SET_SPEC_CONSTANTS &&
                           pkt.size() >= sizeof(FexGpuVkCmdSetSpecConstants)) {
                  auto* scp = reinterpret_cast<FexGpuVkCmdSetSpecConstants*>(pkt.data());
                  scp->staging_offset = new_off;
                }
              }
            }
            (void)EnqueueRaw(pkt.data(), static_cast<uint32_t>(pkt.size()));
          }
          for (const auto& [bg_id, entries] : bind_group_replay) {
            (void)bg_id;
            for (const auto& bg_pkt : entries) {
              (void)EnqueueRaw(&bg_pkt, static_cast<uint32_t>(sizeof(bg_pkt)));
            }
          }
          replaying = false;
          if (hdr->write_offset != 0u) {
            ++hdr->submit_seq;
            (void)fex_gpu_submit(ctx_handle, hdr->write_offset, FEX_GPU_SUBMIT_SYNC);
          }
          hdr->read_offset = 0u;
          hdr->write_offset = 0u;
          staging_offset = 0u;
          if (!saved_staging.empty()) {
            std::memcpy(staging_storage.data(), saved_staging.data(), saved_staging.size());
            staging_offset = static_cast<uint32_t>(saved_staging.size());
          }
          if (!saved_ring.empty() && saved_ring.size() < cap) {
            std::memcpy(RingData(), saved_ring.data(), saved_ring.size());
            hdr->write_offset = static_cast<uint32_t>(saved_ring.size());
          }
        }
        ++hdr->submit_seq;
        rc = fex_gpu_submit(ctx_handle, hdr->write_offset, flags);
      }
    }
    if (rc >= 0) {
      hdr->read_offset = hdr->write_offset;
      submitted_once = true;
    }
    return rc;
  }

  bool EnqueueRaw(const void* packet, uint32_t size_bytes) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    auto* hdr = Header();
    if (!hdr || size_bytes < sizeof(FexGpuCmdHeader) || (size_bytes % FEX_GPU_CMD_ALIGN) != 0u) {
      return false;
    }
    const uint32_t cap = hdr->data_bytes;
    if (size_bytes >= cap) {
      return false;
    }

    auto has_space = [&](uint32_t r, uint32_t w) -> bool {
      if (w >= r) {
        const uint32_t tail = cap - w;
        if (size_bytes <= tail) {
          return !(w + size_bytes == cap && r == 0u);
        }
        return r > size_bytes;
      }
      return (r - w) > size_bytes;
    };

    if (!has_space(hdr->read_offset, hdr->write_offset)) {
      if (SubmitLocked(FEX_GPU_SUBMIT_SYNC) < 0) {
        return false;
      }
    }

    const uint32_t w = hdr->write_offset;
    const uint32_t tail = cap - w;
    if (size_bytes > tail) {
      FexGpuCmdHeader nop{FEX_GPU_CMD_NOP, 0, tail};
      std::memcpy(RingData() + w, &nop, sizeof(nop));
      if (tail > sizeof(nop)) {
        std::memset(RingData() + w + sizeof(nop), 0, tail - sizeof(nop));
      }
      hdr->write_offset = 0u;
    }

    const uint32_t dst_off = hdr->write_offset;
    std::memcpy(RingData() + dst_off, packet, size_bytes);
    hdr->write_offset = (dst_off + size_bytes) % cap;

    if (!replaying) {
      const auto* chdr = static_cast<const FexGpuCmdHeader*>(packet);
      if (IsReplayCommandType(chdr->type)) {
        const auto* bytes = static_cast<const uint8_t*>(packet);
        if (chdr->type == FEX_GPU_VK_CMD_CREATE_BIND_GROUP &&
            size_bytes >= sizeof(FexGpuVkCmdCreateBindGroup)) {
          FexGpuVkCmdCreateBindGroup bg_copy{};
          std::memcpy(&bg_copy, packet, sizeof(bg_copy));
          auto& entries = bind_group_replay[bg_copy.bind_group_id];
          bool replaced = false;
          for (auto& existing : entries) {
            if (existing.binding == bg_copy.binding) {
              existing = bg_copy;
              replaced = true;
              break;
            }
          }
          if (!replaced) {
            entries.push_back(bg_copy);
          }
          return true;
        }
        ReplayRecord rec;
        rec.packet.assign(bytes, bytes + size_bytes);
        if (chdr->type == FEX_GPU_VK_CMD_CREATE_SHADER_MODULE &&
            size_bytes >= sizeof(FexGpuVkCmdCreateShaderModule)) {
          const auto* sp = static_cast<const FexGpuVkCmdCreateShaderModule*>(packet);
          if (sp->code_size_bytes > 0u &&
              static_cast<size_t>(sp->staging_offset) + sp->code_size_bytes <= staging_storage.size()) {
            rec.staging_data.assign(staging_storage.data() + sp->staging_offset,
                                    staging_storage.data() + sp->staging_offset + sp->code_size_bytes);
          }
        } else if (chdr->type == FEX_GPU_VK_CMD_SET_VERTEX_LAYOUT &&
                   size_bytes >= sizeof(FexGpuVkCmdSetVertexLayout)) {
          const auto* vp = static_cast<const FexGpuVkCmdSetVertexLayout*>(packet);
          if (vp->data_bytes > 0u &&
              static_cast<size_t>(vp->staging_offset) + vp->data_bytes <= staging_storage.size()) {
            rec.staging_data.assign(staging_storage.data() + vp->staging_offset,
                                    staging_storage.data() + vp->staging_offset + vp->data_bytes);
          }
        }
        replay_records.push_back(std::move(rec));
      }
    }
    return true;
  }

  template <typename T>
  bool Enqueue(uint16_t type, T pkt, uint16_t flags = 0) {
    static_assert(sizeof(T) >= sizeof(FexGpuCmdHeader) && (sizeof(T) % FEX_GPU_CMD_ALIGN) == 0);
    pkt.hdr.type = type;
    pkt.hdr.flags = flags;
    pkt.hdr.size_bytes = static_cast<uint32_t>(sizeof(T));
    return EnqueueRaw(&pkt, static_cast<uint32_t>(sizeof(T)));
  }

  uint32_t AllocStaging(const void* data, uint32_t bytes) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    const uint32_t aligned = AlignUp8(bytes == 0u ? 8u : bytes);
    if (aligned > staging_storage.size()) {
      return UINT32_MAX;
    }
    if (staging_offset + aligned > staging_storage.size()) {
      if (SubmitLocked(FEX_GPU_SUBMIT_SYNC) < 0) {
        return UINT32_MAX;
      }
      staging_offset = 0u;
    }
    const uint32_t off = staging_offset;
    if (data && bytes > 0u) {
      std::memcpy(staging_storage.data() + off, data, bytes);
    }
    staging_offset += aligned;
    return off;
  }

  void IncrementGpuWrittenCount() noexcept {
    gpu_written_count.fetch_add(1u, std::memory_order_release);
  }

  void DecrementGpuWrittenCount() noexcept {
    uint32_t cur = gpu_written_count.load(std::memory_order_relaxed);
    while (cur > 0u &&
           !gpu_written_count.compare_exchange_weak(cur, cur - 1u, std::memory_order_acq_rel,
                                                    std::memory_order_relaxed)) {
    }
  }

  void PruneReplayRecords(uint32_t resource_id, uint16_t type0, uint16_t type1 = 0u,
                          uint16_t type2 = 0u) {
    if (resource_id == 0u) {
      return;
    }
    std::lock_guard<std::recursive_mutex> lk(mu);
    replay_records.erase(
        std::remove_if(replay_records.begin(), replay_records.end(),
                       [&](const ReplayRecord& rec) {
                         if (rec.packet.size() < sizeof(FexGpuCmdHeader) + sizeof(uint32_t)) {
                           return false;
                         }
                         const auto* hdr =
                             reinterpret_cast<const FexGpuCmdHeader*>(rec.packet.data());
                         if (hdr->type != type0 && hdr->type != type1 && hdr->type != type2) {
                           return false;
                         }
                         uint32_t id_val = 0u;
                         std::memcpy(&id_val, rec.packet.data() + sizeof(FexGpuCmdHeader),
                                     sizeof(uint32_t));
                         return id_val == resource_id;
                       }),
        replay_records.end());
  }

  void PruneBufferBindGroupReplay(uint32_t buffer_id) {
    if (buffer_id == 0u) return;
    constexpr uint16_t kImageBindingFlags =
        FEX_GPU_VK_BIND_GROUP_FLAG_COMBINED_IMAGE_SAMPLER |
        FEX_GPU_VK_BIND_GROUP_FLAG_SAMPLER_ONLY |
        FEX_GPU_VK_BIND_GROUP_FLAG_SAMPLED_IMAGE_ONLY |
        FEX_GPU_VK_BIND_GROUP_FLAG_STORAGE_IMAGE;
    for (auto it = bind_group_replay.begin(); it != bind_group_replay.end();) {
      auto& entries = it->second;
      entries.erase(std::remove_if(entries.begin(), entries.end(), [=](const auto& entry) {
                      return (entry.hdr.flags & kImageBindingFlags) == 0u &&
                             entry.buffer_id == buffer_id;
                    }),
                    entries.end());
      if (entries.empty()) {
        it = bind_group_replay.erase(it);
      } else {
        ++it;
      }
    }
  }

  void PruneImageViewBindGroupReplay(uint32_t view_id) {
    if (view_id == 0u) return;
    constexpr uint16_t kImageBindingFlags =
        FEX_GPU_VK_BIND_GROUP_FLAG_COMBINED_IMAGE_SAMPLER |
        FEX_GPU_VK_BIND_GROUP_FLAG_SAMPLED_IMAGE_ONLY |
        FEX_GPU_VK_BIND_GROUP_FLAG_STORAGE_IMAGE;
    for (auto it = bind_group_replay.begin(); it != bind_group_replay.end();) {
      auto& entries = it->second;
      entries.erase(std::remove_if(entries.begin(), entries.end(), [=](const auto& entry) {
                      return (entry.hdr.flags & kImageBindingFlags) != 0u &&
                             entry.buffer_id == view_id;
                    }),
                    entries.end());
      if (entries.empty()) {
        it = bind_group_replay.erase(it);
      } else {
        ++it;
      }
    }
  }

  void PruneReplayImageViews(uint32_t image_id) {
    if (image_id == 0u) return;
    std::lock_guard<std::recursive_mutex> lk(mu);
    std::vector<uint32_t> image_view_ids;
    replay_records.erase(
        std::remove_if(replay_records.begin(), replay_records.end(), [&](const ReplayRecord& rec) {
          if (rec.packet.size() < sizeof(FexGpuCmdHeader) + 2u * sizeof(uint32_t)) return false;
          const auto* hdr = reinterpret_cast<const FexGpuCmdHeader*>(rec.packet.data());
          if (hdr->type != FEX_GPU_VK_CMD_CREATE_IMAGE_VIEW &&
              hdr->type != FEX_GPU_VK_CMD_CREATE_IMAGE_VIEW_EXT) {
            return false;
          }
          uint32_t referenced_image_id = 0u;
          std::memcpy(&referenced_image_id,
                      rec.packet.data() + sizeof(FexGpuCmdHeader) + sizeof(uint32_t),
                      sizeof(referenced_image_id));
          if (referenced_image_id != image_id) return false;
          uint32_t view_id = 0u;
          std::memcpy(&view_id, rec.packet.data() + sizeof(FexGpuCmdHeader), sizeof(view_id));
          image_view_ids.push_back(view_id);
          return true;
        }),
        replay_records.end());
    for (uint32_t view_id : image_view_ids) {
      PruneImageViewBindGroupReplay(view_id);
    }
  }
};

struct VkSwapchainKHR_T {
  uint32_t id = 0;
  int32_t disp_handle = 1;
  uint32_t next_image = 0;
  uint32_t image_count = 2;
  std::vector<VkImage> images;
};

struct VkSurfaceKHR_T {
  uint32_t id = 0;
};

struct VkImage_T {
  uint32_t id = 0;
  uint32_t width = 1;
  uint32_t height = 1;
  uint32_t format = 0;
  VkDeviceMemory bound_memory = nullptr;
  VkDeviceSize bound_offset = 0;
  bool gpu_written = false;
  bool counted_gpu_written = false;
  bool swapchain_owned = false;
  uint32_t readback_buffer_id = 0;
};

struct VkImageView_T {
  uint32_t id = 0;
  VkImage image = nullptr;
  uint32_t format = 0;
  uint32_t aspect_mask = 0;
};

struct VkSampler_T {
  uint32_t id = 0;
};

struct VkShaderModule_T {
  uint32_t id = 0;
};

struct VkBuffer_T {
  uint32_t id = 0;
  VkDeviceSize size = 0;
  VkFlags usage = 0;
  VkDeviceMemory bound_memory = nullptr;
  VkDeviceSize bound_offset = 0;
  bool gpu_written = false;
  bool counted_gpu_written = false;
  uint64_t gpu_write_begin = UINT64_MAX;
  uint64_t gpu_write_end = 0;

  bool MarkGpuWrittenRange(VkDeviceSize off, VkDeviceSize len) noexcept {
    if (size == 0u || off >= size || len == 0u) {
      return false;
    }
    const uint64_t avail = static_cast<uint64_t>(size - off);
    const uint64_t clamped =
        (len == VK_WHOLE_SIZE || static_cast<uint64_t>(len) > avail) ? avail : static_cast<uint64_t>(len);
    if (clamped == 0u) {
      return false;
    }
    const uint64_t lo = static_cast<uint64_t>(off);
    const uint64_t hi = lo + clamped;
    const bool was_written = gpu_written;
    gpu_written = true;
    gpu_write_begin = std::min(gpu_write_begin, lo);
    gpu_write_end = std::max(gpu_write_end, hi);
    return !was_written;
  }

  bool ClearGpuWritten() noexcept {
    const bool was_written = gpu_written;
    gpu_written = false;
    gpu_write_begin = UINT64_MAX;
    gpu_write_end = 0u;
    return was_written;
  }
};

inline void MarkBufferGpuWritten(VkDevice_T* dev, VkBuffer_T* buf, VkDeviceSize off,
                                 VkDeviceSize len) noexcept;
inline void ClearBufferGpuWritten(VkDevice_T* dev, VkBuffer_T* buf) noexcept;

// Demand-paged zero-initialized buffer for large VkDeviceMemory allocations
// so multi-megabyte DXVK heaps do not eagerly fault untouched guest pages.
struct LazyZeroBuffer {
  static constexpr size_t kMmapThreshold = 64u * 1024u;
  uint8_t* mmap_ptr = nullptr;
  size_t mmap_size = 0;
  std::vector<uint8_t> vec;

  LazyZeroBuffer() = default;
  ~LazyZeroBuffer() { reset(); }
  LazyZeroBuffer(const LazyZeroBuffer&) = delete;
  LazyZeroBuffer& operator=(const LazyZeroBuffer&) = delete;

  void reset() {
    if (mmap_ptr) {
      ::munmap(mmap_ptr, mmap_size);
      mmap_ptr = nullptr;
      mmap_size = 0;
    }
    vec.clear();
  }

  void assign(size_t count, uint8_t value) {
    reset();
    if (count == 0) {
      return;
    }
    if (value == 0u && count >= kMmapThreshold) {
      void* p = ::mmap(nullptr, count, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (p != MAP_FAILED) {
        mmap_ptr = static_cast<uint8_t*>(p);
        mmap_size = count;
        return;
      }
    }
    vec.assign(count, value);
  }

  bool empty() const noexcept { return size() == 0; }
  size_t size() const noexcept { return mmap_ptr ? mmap_size : vec.size(); }
  uint8_t* data() noexcept { return mmap_ptr ? mmap_ptr : vec.data(); }
  const uint8_t* data() const noexcept { return mmap_ptr ? mmap_ptr : vec.data(); }
};

struct VkDeviceMemory_T {
  struct BoundBuffer {
    VkBuffer buffer = nullptr;
    VkDeviceSize offset = 0;
    bool uploaded_nonzero = false;
  };
  LazyZeroBuffer data;
  bool mapped = false;
  bool has_written_data = false;
  std::vector<BoundBuffer> bound_buffers;
  VkBuffer bound_buffer = nullptr;
  VkDeviceSize bound_offset = 0;
  VkImage bound_image = nullptr;
  VkDeviceSize bound_image_offset = 0;
};

inline void MarkBufferGpuWritten(VkDevice_T* dev, VkBuffer_T* buf, VkDeviceSize off,
                                 VkDeviceSize len) noexcept {
  if (buf && buf->MarkGpuWrittenRange(off, len) && dev) {
    if (!buf->counted_gpu_written && buf->bound_memory && buf->bound_memory->mapped) {
      buf->counted_gpu_written = true;
      dev->IncrementGpuWrittenCount();
    }
  }
}

inline void ClearBufferGpuWritten(VkDevice_T* dev, VkBuffer_T* buf) noexcept {
  if (buf && buf->ClearGpuWritten() && dev && buf->counted_gpu_written) {
    buf->counted_gpu_written = false;
    dev->DecrementGpuWrittenCount();
  }
}

struct VkPipelineCache_T {
  uint32_t id = 0;
};

struct VkRenderPass_T {
  uint32_t id = 0;
  bool load_color = false;
};

struct VkFramebuffer_T {
  uint32_t id = 0;
  uint32_t color_image_id = 0;
  uint32_t color_count = 0;
  uint32_t color_image_ids[4] = {};
  uint32_t depth_image_id = 0;
};

struct VkFence_T {
  uint32_t id = 0;
  VkDevice_T* dev = nullptr;
  std::atomic<bool> signaled{false};
};

static void SignalFence(VkFence fence) {
  if (!fence) {
    return;
  }
  if (fence->dev) {
    std::lock_guard<std::mutex> lk(fence->dev->fence_wait_mu);
    fence->signaled.store(true, std::memory_order_release);
    fence->dev->fence_wait_cv.notify_all();
  } else {
    fence->signaled.store(true, std::memory_order_release);
  }
}

struct VkSemaphore_T {
  uint32_t id = 0;
  uint32_t type = VK_SEMAPHORE_TYPE_BINARY;
  std::atomic<uint64_t> value{0};
  std::mutex mu;
  std::condition_variable cv;
};

struct VkPipelineLayout_T {
  uint32_t id = 0;
  uint32_t set_layout_count = 0;
  uint32_t set_layout_ids[4] = {};
};

struct VkDescriptorSetLayout_T {
  uint32_t id = 0;
};

struct VkDescriptorUpdateTemplate_T {
  std::vector<VkDescriptorUpdateTemplateEntry> entries;
};

struct VkQueryPool_T {
  uint32_t id = 0;
  uint32_t query_type = 0;
  uint32_t query_count = 0;
  std::vector<uint64_t> values;
  std::vector<uint8_t> available;
};

struct VkSamplerYcbcrConversion_T {
  uint32_t id = 0;
};

struct VkDescriptorPool_T {
  uint32_t id = 0;
  std::vector<VkDescriptorSet> allocated_sets;
};

struct VkDescriptorSet_T {
  uint32_t id = 0;
  uint32_t layout_id = 0;
};

struct VkPipeline_T {
  uint32_t id = 0;
};

struct VkCommandPool_T {
  uint32_t queue_family = 0;
};

struct VkCommandBuffer_T {
  struct DeferredStagingPatch {
    size_t recorded_offset = 0;
    uint32_t staging_field_offset = 0;
    std::vector<uint8_t> bytes;
  };
  struct PendingBufferGpuWrite {
    uint32_t buffer_id = 0;
    VkDeviceSize offset = 0;
    VkDeviceSize size = 0;
    bool require_mapped = false;
  };

  VkDevice device = nullptr;
  bool recording = false;
  std::vector<uint8_t> recorded;
  std::vector<DeferredStagingPatch> deferred_staging;
  std::vector<PendingBufferGpuWrite> recorded_buffer_writes;
  std::vector<uint32_t> recorded_image_writes;

  template <typename T>
  size_t Record(uint16_t type, T pkt, uint16_t flags = 0) {
    static_assert(sizeof(T) >= sizeof(FexGpuCmdHeader) && (sizeof(T) % FEX_GPU_CMD_ALIGN) == 0);
    pkt.hdr.type = type;
    pkt.hdr.flags = flags;
    pkt.hdr.size_bytes = static_cast<uint32_t>(sizeof(T));
    const size_t old_sz = recorded.size();
    recorded.resize(old_sz + sizeof(T));
    std::memcpy(recorded.data() + old_sz, &pkt, sizeof(T));
    return old_sz;
  }
};

namespace {
uint32_t g_next_instance_id = 1;
uint32_t g_next_device_id = 1;
} // namespace

namespace fex::vk {
void ResetVulkanBridgeForTesting() noexcept {
  std::lock_guard<std::mutex> lock(g_vk_mutex);
  g_next_instance_id = 1;
  g_next_device_id = 1;
#if !defined(__wasm__)
  g_vk_gpu_dispatch = FexGpuHostDispatch{};
#endif
}
} // namespace fex::vk

extern "C" {

VkResult fex_vkCreateInstance(const VkInstanceCreateInfo* pCreateInfo, const void* pAllocator,
                              VkInstance* pInstance) {
  (void)pAllocator;
  if (!pInstance) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* inst = new VkInstance_T();
  {
    std::lock_guard<std::mutex> lock(g_vk_mutex);
    inst->id = g_next_instance_id++;
  }
  inst->api_version = (pCreateInfo && pCreateInfo->pApplicationInfo)
                          ? pCreateInfo->pApplicationInfo->apiVersion
                          : VK_MAKE_API_VERSION(0, 1, 3, 0);
  inst->physical_device = new VkPhysicalDevice_T{inst};
  *pInstance = inst;
  return VK_SUCCESS;
}

void fex_vkDestroyInstance(VkInstance instance, const void* pAllocator) {
  (void)pAllocator;
  if (!instance) {
    return;
  }
  delete instance->physical_device;
  delete instance;
}

VkResult fex_vkEnumeratePhysicalDevices(VkInstance instance, uint32_t* pPhysicalDeviceCount,
                                        VkPhysicalDevice* pPhysicalDevices) {
  if (!instance || !pPhysicalDeviceCount) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (!pPhysicalDevices) {
    *pPhysicalDeviceCount = 1;
    return VK_SUCCESS;
  }
  if (*pPhysicalDeviceCount >= 1) {
    pPhysicalDevices[0] = instance->physical_device;
    *pPhysicalDeviceCount = 1;
  }
  return VK_SUCCESS;
}

VkResult fex_vkEnumeratePhysicalDeviceGroups(VkInstance instance, uint32_t* pPhysicalDeviceGroupCount,
                                             VkPhysicalDeviceGroupProperties* pPhysicalDeviceGroupProperties) {
  if (!instance || !pPhysicalDeviceGroupCount) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (!pPhysicalDeviceGroupProperties) {
    *pPhysicalDeviceGroupCount = 1;
    return VK_SUCCESS;
  }
  if (*pPhysicalDeviceGroupCount == 0) {
    return VK_INCOMPLETE;
  }
  void* saved_next = pPhysicalDeviceGroupProperties[0].pNext;
  std::memset(&pPhysicalDeviceGroupProperties[0], 0, sizeof(VkPhysicalDeviceGroupProperties));
  pPhysicalDeviceGroupProperties[0].sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES;
  pPhysicalDeviceGroupProperties[0].pNext = saved_next;
  pPhysicalDeviceGroupProperties[0].physicalDeviceCount = 1;
  pPhysicalDeviceGroupProperties[0].physicalDevices[0] = instance->physical_device;
  pPhysicalDeviceGroupProperties[0].subsetAllocation = VK_FALSE;
  *pPhysicalDeviceGroupCount = 1;
  return VK_SUCCESS;
}

void fex_vkGetPhysicalDeviceProperties(VkPhysicalDevice physicalDevice,
                                       VkPhysicalDeviceProperties* pProperties) {
  (void)physicalDevice;
  if (!pProperties) {
    return;
  }
  std::memset(pProperties, 0, sizeof(*pProperties));
  pProperties->apiVersion = VK_MAKE_API_VERSION(0, 1, 3, 0);
  pProperties->driverVersion = 1;
  pProperties->vendorID = 0x10DEu;
  pProperties->deviceID = 0xFE86u;
  pProperties->deviceType = 2; // DISCRETE_GPU
  std::memcpy(pProperties->deviceName, "FEX WebGPU Bridge ICD", 22);
  auto put_u32 = [&](size_t off, uint32_t v) {
    std::memcpy(pProperties->limits.raw + off, &v, sizeof(v));
  };
  auto put_i32 = [&](size_t off, int32_t v) {
    std::memcpy(pProperties->limits.raw + off, &v, sizeof(v));
  };
  auto put_u64 = [&](size_t off, uint64_t v) {
    std::memcpy(pProperties->limits.raw + off, &v, sizeof(v));
  };
  auto put_f32 = [&](size_t off, float v) {
    std::memcpy(pProperties->limits.raw + off, &v, sizeof(v));
  };
  put_u32(0, 16384u);      // maxImageDimension1D
  put_u32(4, 16384u);      // maxImageDimension2D
  put_u32(8, 2048u);       // maxImageDimension3D
  put_u32(12, 16384u);     // maxImageDimensionCube
  put_u32(16, 2048u);      // maxImageArrayLayers
  put_u32(20, 134217728u); // maxTexelBufferElements (D3D10/11 requires >= 1<<27)
  put_u32(24, 65536u);     // maxUniformBufferRange
  put_u32(28, 134217728u); // maxStorageBufferRange
  put_u32(32, 128u);       // maxPushConstantsSize
  put_u32(36, 4096u);      // maxMemoryAllocationCount
  put_u32(40, 4096u);      // maxSamplerAllocationCount
  put_u64(48, 256ull);     // bufferImageGranularity
  put_u32(64, 8u);         // maxBoundDescriptorSets
  put_u32(68, 16u);        // maxPerStageDescriptorSamplers
  put_u32(72, 15u);        // maxPerStageDescriptorUniformBuffers
  put_u32(76, 64u);        // maxPerStageDescriptorStorageBuffers
  put_u32(80, 128u);       // maxPerStageDescriptorSampledImages
  put_u32(84, 64u);        // maxPerStageDescriptorStorageImages
  put_u32(88, 4u);         // maxPerStageDescriptorInputAttachments
  put_u32(92, 256u);       // maxPerStageResources
  put_u32(96, 64u);        // maxDescriptorSetSamplers
  put_u32(100, 64u);       // maxDescriptorSetUniformBuffers
  put_u32(104, 8u);        // maxDescriptorSetUniformBuffersDynamic
  put_u32(108, 128u);      // maxDescriptorSetStorageBuffers
  put_u32(112, 4u);        // maxDescriptorSetStorageBuffersDynamic
  put_u32(116, 512u);      // maxDescriptorSetSampledImages
  put_u32(120, 128u);      // maxDescriptorSetStorageImages
  put_u32(124, 4u);        // maxDescriptorSetInputAttachments
  put_u32(128, 32u);       // maxVertexInputAttributes
  put_u32(132, 32u);       // maxVertexInputBindings
  put_u32(136, 2047u);     // maxVertexInputAttributeOffset
  put_u32(140, 2048u);     // maxVertexInputBindingStride
  put_u32(144, 128u);      // maxVertexOutputComponents
  put_u32(148, 64u);       // maxTessellationGenerationLevel
  put_u32(152, 32u);       // maxTessellationPatchSize
  put_u32(156, 128u);      // maxTessellationControlPerVertexInputComponents
  put_u32(160, 128u);      // maxTessellationControlPerVertexOutputComponents
  put_u32(164, 120u);      // maxTessellationControlPerPatchOutputComponents
  put_u32(168, 4096u);     // maxTessellationControlTotalOutputComponents
  put_u32(172, 128u);      // maxTessellationEvaluationInputComponents
  put_u32(176, 128u);      // maxTessellationEvaluationOutputComponents
  put_u32(180, 32u);       // maxGeometryShaderInvocations
  put_u32(184, 128u);      // maxGeometryInputComponents
  put_u32(188, 128u);      // maxGeometryOutputComponents
  put_u32(192, 1024u);     // maxGeometryOutputVertices
  put_u32(196, 1024u);     // maxGeometryTotalOutputComponents
  put_u32(200, 128u);      // maxFragmentInputComponents
  put_u32(204, 8u);        // maxFragmentOutputAttachments
  put_u32(208, 1u);        // maxFragmentDualSrcAttachments
  put_u32(212, 72u);       // maxFragmentCombinedOutputResources
  put_u32(216, 32768u);    // maxComputeSharedMemorySize (D3D11 CS 5.0 requires 32 KiB)
  put_u32(220, 65535u);    // maxComputeWorkGroupCount[0]
  put_u32(224, 65535u);    // maxComputeWorkGroupCount[1]
  put_u32(228, 65535u);    // maxComputeWorkGroupCount[2]
  put_u32(232, 1024u);     // maxComputeWorkGroupInvocations
  put_u32(236, 1024u);     // maxComputeWorkGroupSize[0]
  put_u32(240, 1024u);     // maxComputeWorkGroupSize[1]
  put_u32(244, 64u);       // maxComputeWorkGroupSize[2]
  put_u32(248, 8u);        // subPixelPrecisionBits
  put_u32(252, 8u);        // subTexelPrecisionBits
  put_u32(256, 8u);        // mipmapPrecisionBits
  put_u32(260, 0xFFFFFFFFu); // maxDrawIndexedIndexValue
  put_u32(264, 65535u);    // maxDrawIndirectCount
  put_f32(268, 16.0f);     // maxSamplerLodBias
  put_f32(272, 16.0f);     // maxSamplerAnisotropy
  put_u32(276, 16u);       // maxViewports
  put_u32(280, 16384u);    // maxViewportDimensions[0]
  put_u32(284, 16384u);    // maxViewportDimensions[1]
  put_f32(288, -32768.0f); // viewportBoundsRange[0]
  put_f32(292, 32767.0f);  // viewportBoundsRange[1]
  put_u32(296, 8u);        // viewportSubPixelBits
  put_u64(304, 64ull);     // minMemoryMapAlignment
  put_u64(312, 256ull);    // minTexelBufferOffsetAlignment
  put_u64(320, 256ull);    // minUniformBufferOffsetAlignment
  put_u64(328, 256ull);    // minStorageBufferOffsetAlignment
  put_i32(336, -8);        // minTexelOffset
  put_u32(340, 7u);        // maxTexelOffset
  put_i32(344, -32);       // minTexelGatherOffset
  put_u32(348, 31u);       // maxTexelGatherOffset
  put_f32(352, -0.5f);     // minInterpolationOffset
  put_f32(356, 0.5f);      // maxInterpolationOffset
  put_u32(360, 4u);        // subPixelInterpolationOffsetBits
  put_u32(364, 16384u);    // maxFramebufferWidth
  put_u32(368, 16384u);    // maxFramebufferHeight
  put_u32(372, 2048u);     // maxFramebufferLayers
  put_u32(376, 0xFu);      // framebufferColorSampleCounts (1|2|4|8)
  put_u32(380, 0xFu);      // framebufferDepthSampleCounts
  put_u32(384, 0xFu);      // framebufferStencilSampleCounts
  put_u32(388, 0xFu);      // framebufferNoAttachmentsSampleCounts
  put_u32(392, 8u);        // maxColorAttachments
  put_u32(396, 0xFu);      // sampledImageColorSampleCounts
  put_u32(400, 0xFu);      // sampledImageIntegerSampleCounts
  put_u32(404, 0xFu);      // sampledImageDepthSampleCounts
  put_u32(408, 0xFu);      // sampledImageStencilSampleCounts
  put_u32(412, 0xFu);      // storageImageSampleCounts
  put_u32(416, 1u);        // maxSampleMaskWords
  put_u32(420, VK_TRUE);   // timestampComputeAndGraphics
  put_f32(424, 1.0f);      // timestampPeriod
  put_u32(428, 8u);        // maxClipDistances
  put_u32(432, 8u);        // maxCullDistances
  put_u32(436, 8u);        // maxCombinedClipAndCullDistances
  put_f32(444, 1.0f);      // pointSizeRange[0]
  put_f32(448, 64.0f);     // pointSizeRange[1]
  put_f32(452, 1.0f);      // lineWidthRange[0]
  put_f32(456, 1.0f);      // lineWidthRange[1]
  put_f32(460, 1.0f);      // pointSizeGranularity
  put_f32(464, 1.0f);      // lineWidthGranularity
  put_u32(472, VK_TRUE);   // standardSampleLocations
  put_u64(496, 256ull);    // nonCoherentAtomSize
}

void fex_vkGetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice physicalDevice,
                                                 uint32_t* pQueueFamilyPropertyCount,
                                                 VkQueueFamilyProperties* pQueueFamilyProperties) {
  (void)physicalDevice;
  if (!pQueueFamilyPropertyCount) {
    return;
  }
  if (!pQueueFamilyProperties) {
    *pQueueFamilyPropertyCount = 1;
    return;
  }
  if (*pQueueFamilyPropertyCount >= 1) {
    pQueueFamilyProperties[0].queueFlags =
        VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
    pQueueFamilyProperties[0].queueCount = 1;
    pQueueFamilyProperties[0].timestampValidBits = 64;
    pQueueFamilyProperties[0].minImageTransferGranularity[0] = 1;
    pQueueFamilyProperties[0].minImageTransferGranularity[1] = 1;
    pQueueFamilyProperties[0].minImageTransferGranularity[2] = 1;
    *pQueueFamilyPropertyCount = 1;
  }
}

void fex_vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice physicalDevice,
                                             VkPhysicalDeviceMemoryProperties* pMemoryProperties) {
  (void)physicalDevice;
  if (!pMemoryProperties) {
    return;
  }
  std::memset(pMemoryProperties, 0, sizeof(*pMemoryProperties));
  pMemoryProperties->memoryTypeCount = 2;
  pMemoryProperties->memoryTypes[0] = {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0};
  pMemoryProperties->memoryTypes[1] = {
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0};
  pMemoryProperties->memoryHeapCount = 1;
  pMemoryProperties->memoryHeaps[0] = {256ull * 1024ull * 1024ull, 1};
}

VkResult fex_vkCreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo,
                            const void* pAllocator, VkDevice* pDevice) {
  (void)pCreateInfo;
  (void)pAllocator;
  if (!physicalDevice || !pDevice) {
    if (pDevice) {
      *pDevice = nullptr;
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* dev = new VkDevice_T();
  {
    std::lock_guard<std::mutex> lock(g_vk_mutex);
    dev->id = g_next_device_id++;
  }
  dev->instance = physicalDevice->instance;
  dev->default_queue.id = 1;
  dev->default_queue.device = dev;

  constexpr uint32_t kRingDataBytes = 512u * 1024u;
  constexpr uint32_t kStagingBytes = 16u * 1024u * 1024u;
  dev->ring_storage.assign(sizeof(FexGpuCmdRingHeader) + kRingDataBytes, 0u);
  dev->staging_storage.assign(kStagingBytes, 0u);

  auto* hdr = dev->Header();
  hdr->magic = FEX_GPU_RING_MAGIC;
  hdr->version = FEX_GPU_ABI_VERSION;
  hdr->data_offset = static_cast<uint32_t>(sizeof(FexGpuCmdRingHeader));
  hdr->data_bytes = kRingDataBytes;

  dev->ctx_handle = fex_gpu_context_create(
      1,
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dev->ring_storage.data())),
      static_cast<uint32_t>(dev->ring_storage.size()),
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dev->staging_storage.data())),
      static_cast<uint32_t>(dev->staging_storage.size()));
  if (dev->ctx_handle <= 0) {
    if (HostVkDebugEnabled()) {
      char buf[128];
      const int n = std::snprintf(buf, sizeof(buf),
                                  "[fex-vk-host] vkCreateDevice failed ctx_handle=%lld\n",
                                  static_cast<long long>(dev->ctx_handle));
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
    *pDevice = nullptr;
    delete dev;
    return VK_ERROR_INITIALIZATION_FAILED;
  }

  FexGpuVkCmdCreateDevice pkt{};
  pkt.device_id = dev->id;
  pkt.instance_id = dev->instance ? dev->instance->id : 0u;
  dev->Enqueue(FEX_GPU_VK_CMD_CREATE_DEVICE, pkt);

  *pDevice = dev;
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> dev_count{0};
    const uint32_t idx = dev_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 32u) {
      char buf[128];
      const int n = std::snprintf(buf, sizeof(buf),
                                  "[fex-vk-host] vkCreateDevice #%u id=%u ctx=%lld\n",
                                  idx + 1u, dev->id, static_cast<long long>(dev->ctx_handle));
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  return VK_SUCCESS;
}

void fex_vkDestroyDevice(VkDevice device, const void* pAllocator) {
  (void)pAllocator;
  if (!device) {
    return;
  }
  {
    std::unique_lock<std::mutex> lk(device->fence_wait_mu);
    device->destroying.store(true, std::memory_order_release);
    device->fence_wait_cv.notify_all();
    device->fence_wait_cv.wait(
        lk, [&] { return device->active_fence_waiters.load(std::memory_order_acquire) == 0u; });
  }
  if (device->ctx_handle > 0) {
    fex_gpu_context_destroy(device->ctx_handle);
  }
  delete device;
}

void fex_vkGetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex,
                          VkQueue* pQueue) {
  (void)queueFamilyIndex;
  (void)queueIndex;
  if (pQueue) {
    *pQueue = device ? &device->default_queue : nullptr;
  }
}

VkResult fex_vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
                                  const void* pAllocator, VkSwapchainKHR* pSwapchain) {
  (void)pAllocator;
  if (!device || !pCreateInfo || !pSwapchain) {
    if (pSwapchain) {
      *pSwapchain = nullptr;
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  std::lock_guard<std::recursive_mutex> lk(device->mu);
  auto* sc = new VkSwapchainKHR_T();
  sc->id = device->next_resource_id++;
  sc->disp_handle = 1;
  sc->image_count = std::clamp<uint32_t>(pCreateInfo->minImageCount, 2u, 4u);
  const uint32_t raw_w = pCreateInfo->imageExtent.width;
  const uint32_t raw_h = pCreateInfo->imageExtent.height;
  const uint32_t width = (raw_w && raw_w != 0xFFFFFFFFu) ? raw_w : 256u;
  const uint32_t height = (raw_h && raw_h != 0xFFFFFFFFu) ? raw_h : 256u;
  for (uint32_t i = 0; i < sc->image_count; ++i) {
    auto* img = new VkImage_T();
    img->id = device->next_resource_id++;
    img->swapchain_owned = true;
    img->width = width;
    img->height = height;
    img->format = pCreateInfo->imageFormat;
    sc->images.push_back(img);
  }

  FexGpuVkCmdCreateSwapchain pkt{};
  pkt.swapchain_id = sc->id;
  pkt.disp_handle = sc->disp_handle;
  pkt.width = width;
  pkt.height = height;
  pkt.format = pCreateInfo->imageFormat;
  pkt.image_count = sc->image_count;
  device->Enqueue(FEX_GPU_VK_CMD_CREATE_SWAPCHAIN, pkt);

  *pSwapchain = sc;
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> sc_count{0};
    const uint32_t idx = sc_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[160];
      const int n = std::snprintf(
          buf, sizeof(buf),
          "[fex-vk-host] vkCreateSwapchainKHR #%u id=%u %ux%u fmt=%u images=%u\n",
          idx + 1u, sc->id, width, height, pCreateInfo->imageFormat, sc->image_count);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  return VK_SUCCESS;
}

VkResult fex_vkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout,
                                   VkSemaphore semaphore, VkFence fence, uint32_t* pImageIndex) {
  (void)timeout;
  if (!device || !swapchain || swapchain->image_count == 0u || !pImageIndex) {
    if (pImageIndex) {
      *pImageIndex = 0u;
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  *pImageIndex = swapchain->next_image;
  swapchain->next_image = (swapchain->next_image + 1u) % swapchain->image_count;
  if (semaphore) {
    semaphore->value.store(1ull, std::memory_order_release);
    std::lock_guard<std::mutex> lk(semaphore->mu);
    semaphore->cv.notify_all();
  }
  if (fence) {
    SignalFence(fence);
  }
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> acq_count{0};
    const uint32_t call_idx = acq_count.fetch_add(1u, std::memory_order_relaxed);
    if (call_idx < 4u) {
      char buf[128];
      const int n = std::snprintf(
          buf, sizeof(buf),
          "[fex-vk-host] vkAcquireNextImageKHR #%u sc=%u img=%u\n",
          call_idx + 1u, swapchain->id, *pImageIndex);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  return VK_SUCCESS;
}

VkResult fex_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo) {
  if (!queue || !queue->device || !pPresentInfo || pPresentInfo->swapchainCount == 0u ||
      !pPresentInfo->pSwapchains) {
    if (HostVkDebugEnabled()) {
      char buf[160];
      const int n = std::snprintf(
          buf, sizeof(buf),
          "[fex-vk-host] vkQueuePresentKHR error: queue=%p dev=%p info=%p count=%u\n",
          static_cast<void*>(queue),
          queue ? static_cast<void*>(queue->device) : nullptr,
          static_cast<const void*>(pPresentInfo),
          pPresentInfo ? pPresentInfo->swapchainCount : 0u);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkSwapchainKHR sc = pPresentInfo->pSwapchains[0];
  if (!sc) {
    if (pPresentInfo->pResults) {
      for (uint32_t i = 0; i < pPresentInfo->swapchainCount; ++i) {
        pPresentInfo->pResults[i] = VK_ERROR_INITIALIZATION_FAILED;
      }
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  std::lock_guard<std::recursive_mutex> lk(queue->device->mu);
  const uint32_t img_idx = pPresentInfo->pImageIndices ? pPresentInfo->pImageIndices[0] : 0u;
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> present_count{0};
    const uint32_t idx = present_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[160];
      const int n = std::snprintf(
          buf, sizeof(buf),
          "[fex-vk-host] vkQueuePresentKHR #%u sc=%u img=%u count=%u\n",
          idx + 1u, sc ? sc->id : 0u, img_idx, pPresentInfo->swapchainCount);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  FexGpuVkCmdQueuePresent pkt{};
  pkt.swapchain_id = sc ? sc->id : 0u;
  pkt.image_index = img_idx;
  pkt.disp_handle = sc ? sc->disp_handle : 1;
  queue->device->Enqueue(FEX_GPU_VK_CMD_QUEUE_PRESENT, pkt);
  const int32_t rc = queue->device->SubmitLocked(FEX_GPU_SUBMIT_PRESENT);
  if (rc < 0) {
    if (HostVkDebugEnabled()) {
      char buf[128];
      const int n = std::snprintf(buf, sizeof(buf),
                                  "[fex-vk-host] vkQueuePresentKHR submit failed rc=%d sc=%u\n",
                                  rc, sc->id);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
    if (pPresentInfo->pResults) {
      for (uint32_t i = 0; i < pPresentInfo->swapchainCount; ++i) {
        pPresentInfo->pResults[i] = VK_ERROR_INITIALIZATION_FAILED;
      }
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (pPresentInfo->pResults) {
    for (uint32_t i = 0; i < pPresentInfo->swapchainCount; ++i) {
      pPresentInfo->pResults[i] = VK_SUCCESS;
    }
  }
  return VK_SUCCESS;
}

VkResult fex_vkCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo* pCreateInfo,
                                  const void* pAllocator, VkShaderModule* pShaderModule) {
  (void)pAllocator;
  if (!device || !pCreateInfo || !pShaderModule || !pCreateInfo->pCode || pCreateInfo->codeSize == 0 ||
      (pCreateInfo->codeSize & 3u) != 0u || pCreateInfo->codeSize > UINT32_MAX) {
    if (HostVkDebugEnabled()) {
      char buf[128];
      const int n = std::snprintf(
          buf, sizeof(buf),
          "[fex-vk-host] vkCreateShaderModule error dev=%p info=%p size=%zu\n",
          static_cast<void*>(device), static_cast<const void*>(pCreateInfo),
          pCreateInfo ? pCreateInfo->codeSize : 0u);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  std::lock_guard<std::recursive_mutex> lk(device->mu);
  const uint32_t off =
      device->AllocStaging(pCreateInfo->pCode, static_cast<uint32_t>(pCreateInfo->codeSize));
  if (off == UINT32_MAX) {
    if (HostVkDebugEnabled()) {
      char buf[128];
      const int n = std::snprintf(buf, sizeof(buf),
                                  "[fex-vk-host] vkCreateShaderModule OOM size=%zu\n",
                                  pCreateInfo->codeSize);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  auto* mod = new VkShaderModule_T();
  mod->id = device->next_resource_id++;
  FexGpuVkCmdCreateShaderModule pkt{};
  pkt.shader_id = mod->id;
  pkt.device_id = device->id;
  pkt.staging_offset = off;
  pkt.code_size_bytes = static_cast<uint32_t>(pCreateInfo->codeSize);
  device->Enqueue(FEX_GPU_VK_CMD_CREATE_SHADER_MODULE, pkt);
  *pShaderModule = mod;
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> shader_count{0};
    const uint32_t idx = shader_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[128];
      const int n = std::snprintf(buf, sizeof(buf),
                                  "[fex-vk-host] vkCreateShaderModule #%u id=%u bytes=%zu\n",
                                  idx + 1u, mod->id, pCreateInfo->codeSize);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  return VK_SUCCESS;
}

void fex_vkDestroyShaderModule(VkDevice device, VkShaderModule shaderModule,
                               const void* pAllocator) {
  (void)pAllocator;
  if (!shaderModule) {
    return;
  }
  if (device) {
    device->PruneReplayRecords(shaderModule->id, FEX_GPU_VK_CMD_CREATE_SHADER_MODULE);
    FexGpuVkCmdDestroyShaderModule pkt{};
    pkt.shader_id = shaderModule->id;
    pkt.device_id = device->id;
    device->Enqueue(FEX_GPU_VK_CMD_DESTROY_SHADER_MODULE, pkt);
  }
  delete shaderModule;
}

VkResult fex_vkCreateBuffer(VkDevice device, const VkBufferCreateInfo* pCreateInfo,
                            const void* pAllocator, VkBuffer* pBuffer) {
  (void)pAllocator;
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> cb_count{0};
    const uint32_t idx = cb_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[128];
      const int n = std::snprintf(
          buf, sizeof(buf), "[fex-vk-host] vkCreateBuffer #%u entry size=%llu usage=0x%x\n",
          idx + 1u, static_cast<unsigned long long>(pCreateInfo ? pCreateInfo->size : 0ull),
          pCreateInfo ? pCreateInfo->usage : 0u);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  if (!device || !pCreateInfo || !pBuffer) {
    if (HostVkDebugEnabled()) {
      char buf[128];
      const int n = std::snprintf(buf, sizeof(buf),
                                  "[fex-vk-host] vkCreateBuffer error dev=%p info=%p out=%p\n",
                                  static_cast<void*>(device), static_cast<const void*>(pCreateInfo),
                                  static_cast<const void*>(pBuffer));
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  std::lock_guard<std::recursive_mutex> lk(device->mu);
  auto* buf = new VkBuffer_T();
  buf->id = device->next_resource_id++;
  buf->size = pCreateInfo->size;
  buf->usage = pCreateInfo->usage;
  device->buffers_by_id[buf->id] = buf;
  FexGpuVkCmdCreateBuffer pkt{};
  pkt.buffer_id = buf->id;
  pkt.device_id = device->id;
  pkt.size_bytes = buf->size;
  pkt.usage = buf->usage;
  device->Enqueue(FEX_GPU_VK_CMD_CREATE_BUFFER, pkt);
  *pBuffer = buf;
  return VK_SUCCESS;
}

VkResult fex_vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo* pAllocateInfo,
                              const void* pAllocator, VkDeviceMemory* pMemory) {
  (void)pAllocator;
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> am_count{0};
    const uint32_t idx = am_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[128];
      const int n = std::snprintf(
          buf, sizeof(buf), "[fex-vk-host] vkAllocateMemory #%u entry size=%llu memType=%u\n",
          idx + 1u,
          static_cast<unsigned long long>(pAllocateInfo ? pAllocateInfo->allocationSize : 0ull),
          pAllocateInfo ? pAllocateInfo->memoryTypeIndex : 0u);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  if (!device || !pAllocateInfo || !pMemory || pAllocateInfo->allocationSize == 0u ||
      pAllocateInfo->allocationSize > std::numeric_limits<size_t>::max()) {
    if (pMemory) {
      *pMemory = nullptr;
    }
    if (HostVkDebugEnabled()) {
      char buf[128];
      const int n = std::snprintf(buf, sizeof(buf),
                                  "[fex-vk-host] vkAllocateMemory error dev=%p info=%p out=%p\n",
                                  static_cast<const void*>(device),
                                  static_cast<const void*>(pAllocateInfo),
                                  static_cast<const void*>(pMemory));
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* mem = new VkDeviceMemory_T();
  mem->data.assign(static_cast<size_t>(pAllocateInfo->allocationSize), 0u);
  *pMemory = mem;
  return VK_SUCCESS;
}

namespace {

void SyncMemoryReadbackRange(VkDevice device, VkDeviceMemory memory,
                             VkDeviceSize mem_offset, VkDeviceSize mem_size,
                             bool force_readback = false) {
  if (!device || device->ctx_handle <= 0 || !memory || !memory->mapped || memory->data.empty() ||
      mem_offset >= memory->data.size()) {
    return;
  }
  const VkDeviceSize mem_avail = static_cast<VkDeviceSize>(memory->data.size()) - mem_offset;
  const VkDeviceSize mem_end =
      (mem_size == VK_WHOLE_SIZE || mem_size > mem_avail)
          ? static_cast<VkDeviceSize>(memory->data.size())
          : (mem_offset + mem_size);
  if (mem_end <= mem_offset) {
    return;
  }
  for (auto& binding : memory->bound_buffers) {
    VkBuffer buf = binding.buffer;
    if (!buf || buf->id == 0 || buf->size == 0 || (!force_readback && !buf->gpu_written) ||
        binding.offset >= memory->data.size()) {
      continue;
    }
    const uint64_t read_lo = force_readback ? 0ull : buf->gpu_write_begin;
    const uint64_t read_hi =
        force_readback ? static_cast<uint64_t>(buf->size)
                       : std::min<uint64_t>(static_cast<uint64_t>(buf->size), buf->gpu_write_end);
    if (read_hi <= read_lo) {
      if (!force_readback) {
        ClearBufferGpuWritten(device, buf);
      }
      continue;
    }
    const VkDeviceSize mem_data_sz = static_cast<VkDeviceSize>(memory->data.size());
    if (binding.offset + read_lo >= mem_data_sz) {
      continue;
    }
    const VkDeviceSize range_avail = mem_data_sz - (binding.offset + read_lo);
    const VkDeviceSize range_len =
        std::min<VkDeviceSize>(static_cast<VkDeviceSize>(read_hi - read_lo), range_avail);
    const VkDeviceSize range_start = binding.offset + read_lo;
    const VkDeviceSize range_end = range_start + range_len;
    const VkDeviceSize start = std::max(mem_offset, range_start);
    const VkDeviceSize end = std::min(mem_end, range_end);
    if (end <= start) {
      continue;
    }
    const uint64_t buf_off = static_cast<uint64_t>(start - binding.offset);
    const uint32_t sz = static_cast<uint32_t>(end - start);
    const uint64_t dst_ptr =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(memory->data.data() + start));
    const int32_t rb_rc = fex_gpu_buffer_readback(device->ctx_handle, buf->id, buf_off, dst_ptr, sz);
    if (rb_rc >= 0) {
      device->pending_guest_sync_ranges.push_back(
          FexVkReadbackSyncRange{memory, start, end - start});
      binding.uploaded_nonzero = true;
    }
    if (!force_readback && start <= range_start && end >= range_end) {
      ClearBufferGpuWritten(device, buf);
    }
  }
  VkImage img = memory->bound_image;
  if (img && img->id != 0 && (force_readback || img->gpu_written) &&
      memory->bound_image_offset < memory->data.size()) {
    const VkDeviceSize img_bytes =
        static_cast<VkDeviceSize>(std::max<uint32_t>(1u, img->width)) *
        static_cast<VkDeviceSize>(std::max<uint32_t>(1u, img->height)) * 4ull;
    const VkDeviceSize img_avail = static_cast<VkDeviceSize>(memory->data.size()) - memory->bound_image_offset;
    const VkDeviceSize img_end =
        (img_bytes > img_avail)
            ? static_cast<VkDeviceSize>(memory->data.size())
            : (memory->bound_image_offset + img_bytes);
    const VkDeviceSize start = std::max(mem_offset, memory->bound_image_offset);
    const VkDeviceSize end = std::min(mem_end, img_end);
    if (end > start) {
      if (img->readback_buffer_id == 0u) {
        img->readback_buffer_id = device->next_resource_id++;
        FexGpuVkCmdCreateBuffer cb{};
        cb.buffer_id = img->readback_buffer_id;
        cb.device_id = device->id;
        cb.size_bytes = img_bytes;
        cb.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        device->Enqueue(FEX_GPU_VK_CMD_CREATE_BUFFER, cb);
      }
      FexGpuVkCmdCopyImageToBuffer cp{};
      cp.src_image_id = img->id;
      cp.dst_buffer_id = img->readback_buffer_id;
      cp.dst_offset = 0u;
      cp.bytes_per_row = std::max<uint32_t>(1u, img->width) * 4u;
      cp.width = std::max<uint32_t>(1u, img->width);
      cp.height = std::max<uint32_t>(1u, img->height);
      cp.mip_level = 0u;
      cp.array_layer = 0u;
      device->Enqueue(FEX_GPU_VK_CMD_COPY_IMAGE_TO_BUFFER, cp);
      if (device->SubmitLocked(FEX_GPU_SUBMIT_SYNC) >= 0) {
        const uint64_t img_off = static_cast<uint64_t>(start - memory->bound_image_offset);
        const uint32_t sz = static_cast<uint32_t>(end - start);
        const uint64_t dst_ptr =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(memory->data.data() + start));
        const int32_t rb_rc = fex_gpu_buffer_readback(device->ctx_handle, img->readback_buffer_id, img_off, dst_ptr, sz);
        if (rb_rc >= 0) {
          device->pending_guest_sync_ranges.push_back(
              FexVkReadbackSyncRange{memory, start, end - start});
        }
        if (!force_readback && start <= memory->bound_image_offset && end >= img_end) {
          if (img->gpu_written) {
            img->gpu_written = false;
            if (img->counted_gpu_written) {
              img->counted_gpu_written = false;
              device->DecrementGpuWrittenCount();
            }
          }
        }
      }
    }
  }
}

void SyncDeviceCoherentReadbacks(VkDevice device) {
  if (!device || device->ctx_handle <= 0 ||
      device->gpu_written_count.load(std::memory_order_acquire) == 0u) {
    return;
  }
  std::lock_guard<std::recursive_mutex> lk(device->mu);
  for (VkDeviceMemory memory : device->mapped_memories) {
    if (memory && memory->mapped && !memory->data.empty()) {
      SyncMemoryReadbackRange(device, memory, 0, static_cast<VkDeviceSize>(memory->data.size()));
    }
  }
}

} // namespace

VkResult fex_vkMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset,
                         VkDeviceSize size, VkFlags flags, void** ppData) {
  if (!device || !memory || !ppData || size == 0u || offset >= memory->data.size() ||
      (size != VK_WHOLE_SIZE && size > static_cast<VkDeviceSize>(memory->data.size()) - offset)) {
    if (ppData) {
      *ppData = nullptr;
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if ((flags & 0x80000000u) != 0u) {
    if (device) {
      std::lock_guard<std::recursive_mutex> lk(device->mu);
      SyncMemoryReadbackRange(device, memory, offset, size, true);
    }
    *ppData = memory->data.data() + offset;
    return VK_SUCCESS;
  }
  if (device) {
    std::lock_guard<std::recursive_mutex> lk(device->mu);
    memory->mapped = true;
    memory->has_written_data = true;
    if (std::find(device->mapped_memories.begin(), device->mapped_memories.end(), memory) ==
        device->mapped_memories.end()) {
      device->mapped_memories.push_back(memory);
    }
    SyncMemoryReadbackRange(device, memory, offset, size);
    for (const auto& binding : memory->bound_buffers) {
      if (binding.buffer && binding.buffer->gpu_written && !binding.buffer->counted_gpu_written) {
        binding.buffer->counted_gpu_written = true;
        device->IncrementGpuWrittenCount();
      }
    }
    if (memory->bound_image && memory->bound_image->gpu_written &&
        !memory->bound_image->counted_gpu_written) {
      memory->bound_image->counted_gpu_written = true;
      device->IncrementGpuWrittenCount();
    }
  } else {
    memory->mapped = true;
    memory->has_written_data = true;
  }
  *ppData = memory->data.data() + offset;
  return VK_SUCCESS;
}

void fex_vkUnmapMemory(VkDevice device, VkDeviceMemory memory) {
  if (device && memory) {
    std::lock_guard<std::recursive_mutex> lk(device->mu);
    for (const auto& binding : memory->bound_buffers) {
      if (binding.buffer && binding.buffer->counted_gpu_written) {
        binding.buffer->counted_gpu_written = false;
        device->DecrementGpuWrittenCount();
      }
    }
    if (memory->bound_image && memory->bound_image->counted_gpu_written) {
      memory->bound_image->counted_gpu_written = false;
      device->DecrementGpuWrittenCount();
    }
    auto& mm = device->mapped_memories;
    mm.erase(std::remove(mm.begin(), mm.end(), memory), mm.end());
    memory->mapped = false;
  } else if (memory) {
    memory->mapped = false;
  }
}

namespace {

// Upload any portion of `[mem_offset, mem_offset + mem_size)` overlapping bound buffers.
VkResult EnqueueBufferSliceChunked(VkDevice device, VkBuffer buf, VkDeviceMemory memory,
                                   VkDeviceSize start, VkDeviceSize end, VkDeviceSize buf_mem_off) {
  const size_t chunk_max = std::max<size_t>(64u * 1024u, device->staging_storage.size() / 2u);
  VkDeviceSize pos = start;
  while (pos < end) {
    const VkDeviceSize chunk_sz = std::min<VkDeviceSize>(end - pos, chunk_max);
    const uint32_t off =
        device->AllocStaging(memory->data.data() + pos, static_cast<uint32_t>(chunk_sz));
    if (off == UINT32_MAX) {
      return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    FexGpuVkCmdUploadStaging pkt{};
    pkt.buffer_id = buf->id;
    pkt.staging_offset = off;
    pkt.dst_offset = pos - buf_mem_off;
    pkt.size_bytes = chunk_sz;
    device->Enqueue(FEX_GPU_VK_CMD_UPLOAD_STAGING, pkt);
    pos += chunk_sz;
  }
  return VK_SUCCESS;
}

VkResult EnqueueMappedBufferUploads(VkDevice device, VkDeviceMemory memory,
                                    VkDeviceSize mem_offset, VkDeviceSize mem_size) {
  if (!device || !memory || mem_size == 0 || mem_offset >= memory->data.size()) {
    return VK_SUCCESS;
  }
  const VkDeviceSize mem_end =
      std::min<VkDeviceSize>(memory->data.size(), mem_offset + mem_size);
  for (auto& binding : memory->bound_buffers) {
    VkBuffer buf = binding.buffer;
    if (!buf || buf->size == 0) {
      continue;
    }
    const VkDeviceSize buf_end =
        std::min<VkDeviceSize>(memory->data.size(), binding.offset + buf->size);
    const VkDeviceSize start = std::max(mem_offset, binding.offset);
    const VkDeviceSize end = std::min(mem_end, buf_end);
    if (end <= start) {
      continue;
    }
    const VkResult rc =
        EnqueueBufferSliceChunked(device, buf, memory, start, end, binding.offset);
    if (rc != VK_SUCCESS) {
      return rc;
    }
    binding.uploaded_nonzero = true;
  }
  return VK_SUCCESS;
}

VkResult EnqueueImageUploadChunked(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset,
                                   VkDeviceSize sz) {
  if (!memory->bound_image || sz == 0) {
    return VK_SUCCESS;
  }
  const size_t chunk_max = std::max<size_t>(64u * 1024u, device->staging_storage.size() / 2u);
  VkDeviceSize pos = 0;
  while (pos < sz) {
    const VkDeviceSize chunk_sz = std::min<VkDeviceSize>(sz - pos, chunk_max);
    const uint32_t off = device->AllocStaging(memory->data.data() + offset + pos,
                                              static_cast<uint32_t>(chunk_sz));
    if (off == UINT32_MAX) {
      return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    FexGpuVkCmdUploadImageStaging ipkt{};
    ipkt.image_id = memory->bound_image->id;
    ipkt.staging_offset = off;
    ipkt.data_bytes = static_cast<uint32_t>(chunk_sz);
    ipkt.width = memory->bound_image->width;
    ipkt.height = memory->bound_image->height;
    ipkt.bytes_per_row = memory->bound_image->width * 4u;
    device->Enqueue(FEX_GPU_VK_CMD_UPLOAD_IMAGE_STAGING, ipkt);
    pos += chunk_sz;
  }
  return VK_SUCCESS;
}

bool HasNonZeroBytes(const uint8_t* ptr, VkDeviceSize sz) noexcept {
  VkDeviceSize i = 0;
  for (; i + sizeof(uint64_t) <= sz; i += sizeof(uint64_t)) {
    uint64_t word = 0;
    std::memcpy(&word, ptr + i, sizeof(word));
    if (word != 0ull) {
      return true;
    }
  }
  for (; i < sz; ++i) {
    if (ptr[i] != 0u) {
      return true;
    }
  }
  return false;
}

} // namespace

VkResult fex_vkFlushMappedMemoryRanges(VkDevice device, uint32_t memoryRangeCount,
                                       const VkMappedMemoryRange* pMemoryRanges) {
  if (!device || (!pMemoryRanges && memoryRangeCount > 0)) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  std::lock_guard<std::recursive_mutex> lk(device->mu);
  for (uint32_t i = 0; i < memoryRangeCount; ++i) {
    const auto& r = pMemoryRanges[i];
    if (!r.memory || r.offset > r.memory->data.size()) {
      continue;
    }
    r.memory->has_written_data = true;
    const VkDeviceSize avail = r.memory->data.size() - r.offset;
    const VkDeviceSize sz = (r.size == VK_WHOLE_SIZE) ? avail : std::min(avail, r.size);
    const VkResult buf_rc = EnqueueMappedBufferUploads(device, r.memory, r.offset, sz);
    if (buf_rc != VK_SUCCESS) {
      return buf_rc;
    }
    const VkResult img_rc = EnqueueImageUploadChunked(device, r.memory, r.offset, sz);
    if (img_rc != VK_SUCCESS) {
      return img_rc;
    }
  }
  return VK_SUCCESS;
}

VkResult fex_vkUploadMappedRange(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset,
                                 VkDeviceSize size, const void* srcData) {
  if (!device || !memory || offset > memory->data.size()) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  std::lock_guard<std::recursive_mutex> lk(device->mu);
  const VkDeviceSize avail = memory->data.size() - offset;
  const VkDeviceSize sz = (size == VK_WHOLE_SIZE) ? avail : std::min(avail, size);
  if (sz == 0) {
    return VK_SUCCESS;
  }
  if (!srcData) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (memory->bound_buffers.empty() && !memory->bound_image) {
    return VK_SUCCESS;
  }
  const auto* src_bytes = static_cast<const uint8_t*>(srcData);
  const VkDeviceSize mem_end = offset + sz;
  constexpr VkDeviceSize kDirtyPageBytes = 4096ull;
  auto& dirty_runs = device->upload_dirty_runs;
  auto& buffer_run_ranges = device->upload_buffer_run_ranges;
  dirty_runs.clear();
  buffer_run_ranges.resize(memory->bound_buffers.size());
  for (size_t i = 0; i < memory->bound_buffers.size(); ++i) {
    const size_t run_begin = dirty_runs.size();
    const auto& binding = memory->bound_buffers[i];
    if (!binding.buffer || binding.buffer->size == 0 || binding.offset >= memory->data.size()) {
      buffer_run_ranges[i] = {run_begin, run_begin};
      continue;
    }
    const VkDeviceSize buf_avail = static_cast<VkDeviceSize>(memory->data.size()) - binding.offset;
    const VkDeviceSize buf_end =
        (binding.buffer->size > buf_avail)
            ? static_cast<VkDeviceSize>(memory->data.size())
            : (binding.offset + binding.buffer->size);
    const VkDeviceSize start = std::max(offset, binding.offset);
    const VkDeviceSize end = std::min(mem_end, buf_end);
    if (end <= start) {
      buffer_run_ranges[i] = {run_begin, run_begin};
      continue;
    }
    for (VkDeviceSize p = start; p < end; p += kDirtyPageBytes) {
      const VkDeviceSize p_end = std::min(end, p + kDirtyPageBytes);
      const size_t chunk_sz = static_cast<size_t>(p_end - p);
      const uint8_t* src_ptr = src_bytes + (p - offset);
      const bool dirty =
          (std::memcmp(memory->data.data() + p, src_ptr, chunk_sz) != 0) ||
          (!binding.uploaded_nonzero && HasNonZeroBytes(src_ptr, chunk_sz));
      if (!dirty) {
        continue;
      }
      if (dirty_runs.size() > run_begin && dirty_runs.back().second == p) {
        dirty_runs.back().second = p_end;
      } else {
        dirty_runs.emplace_back(p, p_end);
      }
    }
    buffer_run_ranges[i] = {run_begin, dirty_runs.size()};
  }
  if (memory->bound_image) {
    std::memcpy(memory->data.data() + offset, srcData, static_cast<size_t>(sz));
    memory->has_written_data = true;
  } else {
    for (const auto& run : dirty_runs) {
      std::memcpy(memory->data.data() + run.first, src_bytes + (run.first - offset),
                  static_cast<size_t>(run.second - run.first));
      memory->has_written_data = true;
    }
  }
  for (size_t i = 0; i < memory->bound_buffers.size(); ++i) {
    const auto [run_begin, run_end] = buffer_run_ranges[i];
    if (run_begin == run_end) {
      continue;
    }
    auto& binding = memory->bound_buffers[i];
    for (size_t r = run_begin; r < run_end; ++r) {
      const auto& run = dirty_runs[r];
      const VkResult rc = EnqueueBufferSliceChunked(device, binding.buffer, memory, run.first,
                                                    run.second, binding.offset);
      if (rc != VK_SUCCESS) {
        return rc;
      }
    }
    binding.uploaded_nonzero = true;
  }
  return memory->bound_image ? EnqueueImageUploadChunked(device, memory, offset, sz) : VK_SUCCESS;
}

bool fex_vkMemoryHasBindings(VkDevice device, VkDeviceMemory memory) {
  if (!memory) {
    return false;
  }
  std::unique_lock<std::recursive_mutex> lk;
  if (device) {
    lk = std::unique_lock<std::recursive_mutex>(device->mu);
  }
  return !memory->bound_buffers.empty() || memory->bound_image != nullptr;
}

VkResult fex_vkUploadMappedRangeAlreadyDiffed(VkDevice device, VkDeviceMemory memory,
                                              VkDeviceSize offset, VkDeviceSize size) {
  if (!device || !memory || offset > memory->data.size()) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  std::lock_guard<std::recursive_mutex> lk(device->mu);
  const VkDeviceSize avail = memory->data.size() - offset;
  const VkDeviceSize sz = (size == VK_WHOLE_SIZE) ? avail : std::min(avail, size);
  if (sz == 0 || (memory->bound_buffers.empty() && !memory->bound_image)) {
    return VK_SUCCESS;
  }
  memory->has_written_data = true;
  const VkDeviceSize mem_end = offset + sz;
  for (auto& binding : memory->bound_buffers) {
    if (!binding.buffer || binding.buffer->size == 0 || binding.offset >= memory->data.size()) {
      continue;
    }
    const VkDeviceSize buf_avail = static_cast<VkDeviceSize>(memory->data.size()) - binding.offset;
    const VkDeviceSize buf_end =
        (binding.buffer->size > buf_avail)
            ? static_cast<VkDeviceSize>(memory->data.size())
            : (binding.offset + binding.buffer->size);
    const VkDeviceSize start = std::max(offset, binding.offset);
    const VkDeviceSize end = std::min(mem_end, buf_end);
    if (end > start) {
      const VkResult rc = EnqueueBufferSliceChunked(device, binding.buffer, memory, start, end,
                                                    binding.offset);
      if (rc != VK_SUCCESS) {
        return rc;
      }
      binding.uploaded_nonzero = true;
    }
  }
  return memory->bound_image ? EnqueueImageUploadChunked(device, memory, offset, sz) : VK_SUCCESS;
}

VkResult fex_vkBindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory,
                                VkDeviceSize memoryOffset) {
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> bb_count{0};
    const uint32_t idx = bb_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[128];
      const int n = std::snprintf(
          buf, sizeof(buf), "[fex-vk-host] vkBindBufferMemory #%u entry buf=%p mem=%p off=%llu\n",
          idx + 1u, static_cast<void*>(buffer), static_cast<void*>(memory),
          static_cast<unsigned long long>(memoryOffset));
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  if (!buffer || !memory || memoryOffset > memory->data.size()) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  std::unique_lock<std::recursive_mutex> lk;
  if (device) {
    lk = std::unique_lock<std::recursive_mutex>(device->mu);
  }
  if (buffer->bound_memory && buffer->bound_memory != memory) {
    auto& prev = buffer->bound_memory->bound_buffers;
    prev.erase(std::remove_if(prev.begin(), prev.end(),
                              [buffer](const VkDeviceMemory_T::BoundBuffer& b) {
                                return b.buffer == buffer;
                              }),
               prev.end());
  }
  buffer->bound_memory = memory;
  buffer->bound_offset = memoryOffset;
  size_t bind_idx = memory->bound_buffers.size();
  for (size_t i = 0; i < memory->bound_buffers.size(); ++i) {
    if (memory->bound_buffers[i].buffer == buffer) {
      memory->bound_buffers[i].offset = memoryOffset;
      memory->bound_buffers[i].uploaded_nonzero = false;
      bind_idx = i;
      break;
    }
  }
  if (bind_idx == memory->bound_buffers.size()) {
    memory->bound_buffers.push_back({buffer, memoryOffset, false});
  }
  memory->bound_buffer = buffer;
  memory->bound_offset = memoryOffset;
  if (device && memory->has_written_data && buffer->size > 0) {
    const VkDeviceSize avail = memory->data.size() - memoryOffset;
    const VkDeviceSize upload_sz = std::min(avail, buffer->size);
    if (upload_sz > 0 && HasNonZeroBytes(memory->data.data() + memoryOffset, upload_sz)) {
      const VkResult rc = EnqueueBufferSliceChunked(device, buffer, memory, memoryOffset,
                                                    memoryOffset + upload_sz, memoryOffset);
      if (rc == VK_SUCCESS) {
        memory->bound_buffers[bind_idx].uploaded_nonzero = true;
      }
      return rc;
    }
  }
  return VK_SUCCESS;
}

VkResult fex_vkCreateDescriptorSetLayout(VkDevice device,
                                          const VkDescriptorSetLayoutCreateInfo* pCreateInfo,
                                          const void* pAllocator,
                                          VkDescriptorSetLayout* pSetLayout) {
  (void)pAllocator;
  if (!device || !pCreateInfo || !pSetLayout) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* layout = new VkDescriptorSetLayout_T();
  layout->id = device->next_resource_id++;
  *pSetLayout = layout;
  return VK_SUCCESS;
}

void fex_vkDestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout descriptorSetLayout,
                                      const void* pAllocator) {
  (void)device;
  (void)pAllocator;
  delete descriptorSetLayout;
}

VkResult fex_vkCreateDescriptorPool(VkDevice device,
                                    const VkDescriptorPoolCreateInfo* pCreateInfo,
                                    const void* pAllocator,
                                    VkDescriptorPool* pDescriptorPool) {
  (void)pAllocator;
  if (!device || !pCreateInfo || !pDescriptorPool ||
      (pCreateInfo->poolSizeCount > 0u && !pCreateInfo->pPoolSizes)) {
    if (pDescriptorPool) {
      *pDescriptorPool = nullptr;
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* pool = new VkDescriptorPool_T();
  pool->id = device->next_resource_id++;
  *pDescriptorPool = pool;
  return VK_SUCCESS;
}

namespace {
void FreeDescriptorPoolSets(VkDevice device, VkDescriptorPool descriptorPool) {
  if (!descriptorPool) {
    return;
  }
  std::unique_lock<std::recursive_mutex> lk;
  if (device) {
    lk = std::unique_lock<std::recursive_mutex>(device->mu);
  }
  for (VkDescriptorSet ds : descriptorPool->allocated_sets) {
    if (ds) {
      if (device) {
        device->bind_group_replay.erase(ds->id);
      }
      delete ds;
    }
  }
  descriptorPool->allocated_sets.clear();
}
} // namespace

void fex_vkDestroyDescriptorPool(VkDevice device, VkDescriptorPool descriptorPool,
                                 const void* pAllocator) {
  (void)pAllocator;
  FreeDescriptorPoolSets(device, descriptorPool);
  delete descriptorPool;
}

VkResult fex_vkAllocateDescriptorSets(VkDevice device,
                                      const VkDescriptorSetAllocateInfo* pAllocateInfo,
                                      VkDescriptorSet* pDescriptorSets) {
  if (!device || !pAllocateInfo ||
      (pAllocateInfo->descriptorSetCount > 0u && !pDescriptorSets)) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (pAllocateInfo->descriptorSetCount == 0u) {
    return VK_SUCCESS;
  }
  for (uint32_t i = 0; i < pAllocateInfo->descriptorSetCount; ++i) {
    auto* ds = new VkDescriptorSet_T();
    ds->id = device->next_resource_id++;
    ds->layout_id = (pAllocateInfo->pSetLayouts && pAllocateInfo->pSetLayouts[i])
                        ? pAllocateInfo->pSetLayouts[i]->id
                        : 0u;
    if (pAllocateInfo->descriptorPool) {
      pAllocateInfo->descriptorPool->allocated_sets.push_back(ds);
    }
    pDescriptorSets[i] = ds;
  }
  return VK_SUCCESS;
}

void fex_vkUpdateDescriptorSets(VkDevice device, uint32_t descriptorWriteCount,
                                const VkWriteDescriptorSet* pDescriptorWrites,
                                uint32_t descriptorCopyCount, const void* pDescriptorCopies) {
  (void)descriptorCopyCount;
  (void)pDescriptorCopies;
  if (!device || (!pDescriptorWrites && descriptorWriteCount > 0)) {
    return;
  }
  for (uint32_t i = 0; i < descriptorWriteCount; ++i) {
    const auto& w = pDescriptorWrites[i];
    if (!w.dstSet || w.descriptorCount == 0u) {
      continue;
    }
    const uint32_t count = w.descriptorCount;
    if ((w.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
         w.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
         w.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
         w.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) &&
        w.pBufferInfo) {
      uint16_t flags = 0u;
      if (w.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
          w.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
        flags |= FEX_GPU_VK_BIND_GROUP_FLAG_STORAGE_BUFFER;
      }
      for (uint32_t d = 0; d < count; ++d) {
        if ((flags & FEX_GPU_VK_BIND_GROUP_FLAG_STORAGE_BUFFER) != 0u &&
            w.pBufferInfo[d].buffer) {
          MarkBufferGpuWritten(device, w.pBufferInfo[d].buffer, w.pBufferInfo[d].offset,
                               w.pBufferInfo[d].range);
        }
        FexGpuVkCmdCreateBindGroup pkt{};
        pkt.bind_group_id = w.dstSet->id;
        pkt.layout_id = w.dstSet->layout_id;
        pkt.binding = w.dstBinding + d;
        pkt.buffer_id = w.pBufferInfo[d].buffer ? w.pBufferInfo[d].buffer->id : 0u;
        pkt.offset = w.pBufferInfo[d].offset;
        pkt.range = w.pBufferInfo[d].range;
        device->Enqueue(FEX_GPU_VK_CMD_CREATE_BIND_GROUP, pkt, flags);
      }
    } else if (w.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && w.pImageInfo) {
      for (uint32_t d = 0; d < count; ++d) {
        FexGpuVkCmdCreateBindGroup pkt{};
        pkt.bind_group_id = w.dstSet->id;
        pkt.layout_id = w.dstSet->layout_id;
        pkt.binding = w.dstBinding + d;
        pkt.buffer_id = w.pImageInfo[d].imageView ? w.pImageInfo[d].imageView->id : 0u;
        pkt.offset = static_cast<uint64_t>(w.pImageInfo[d].sampler ? w.pImageInfo[d].sampler->id : 0u);
        pkt.range = 0ull;
        device->Enqueue(FEX_GPU_VK_CMD_CREATE_BIND_GROUP, pkt,
                        FEX_GPU_VK_BIND_GROUP_FLAG_COMBINED_IMAGE_SAMPLER);
      }
    } else if (w.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER && w.pImageInfo) {
      for (uint32_t d = 0; d < count; ++d) {
        FexGpuVkCmdCreateBindGroup pkt{};
        pkt.bind_group_id = w.dstSet->id;
        pkt.layout_id = w.dstSet->layout_id;
        pkt.binding = w.dstBinding + d;
        pkt.buffer_id = 0u;
        pkt.offset = static_cast<uint64_t>(w.pImageInfo[d].sampler ? w.pImageInfo[d].sampler->id : 0u);
        pkt.range = 0ull;
        device->Enqueue(FEX_GPU_VK_CMD_CREATE_BIND_GROUP, pkt,
                        FEX_GPU_VK_BIND_GROUP_FLAG_SAMPLER_ONLY);
      }
    } else if ((w.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                w.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) &&
               w.pImageInfo) {
      const uint16_t flag = (w.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                                ? FEX_GPU_VK_BIND_GROUP_FLAG_STORAGE_IMAGE
                                : FEX_GPU_VK_BIND_GROUP_FLAG_SAMPLED_IMAGE_ONLY;
      for (uint32_t d = 0; d < count; ++d) {
        FexGpuVkCmdCreateBindGroup pkt{};
        pkt.bind_group_id = w.dstSet->id;
        pkt.layout_id = w.dstSet->layout_id;
        pkt.binding = w.dstBinding + d;
        pkt.buffer_id = w.pImageInfo[d].imageView ? w.pImageInfo[d].imageView->id : 0u;
        pkt.offset = 0ull;
        pkt.range = 0ull;
        device->Enqueue(FEX_GPU_VK_CMD_CREATE_BIND_GROUP, pkt, flag);
      }
    }
  }
}

VkResult fex_vkCreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo* pCreateInfo,
                                    const void* pAllocator, VkPipelineLayout* pPipelineLayout) {
  (void)pAllocator;
  if (!device || !pCreateInfo || !pPipelineLayout) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* layout = new VkPipelineLayout_T();
  layout->id = device->next_resource_id++;
  layout->set_layout_count = std::min<uint32_t>(pCreateInfo->setLayoutCount, 4u);
  for (uint32_t i = 0; i < layout->set_layout_count; ++i) {
    layout->set_layout_ids[i] =
        (pCreateInfo->pSetLayouts && pCreateInfo->pSetLayouts[i])
            ? pCreateInfo->pSetLayouts[i]->id
            : 0u;
  }
  FexGpuVkCmdCreatePipelineLayout pkt{};
  pkt.layout_id = layout->id;
  pkt.device_id = device->id;
  pkt.set_layout_count = pCreateInfo->setLayoutCount;
  pkt.set_layout0 = layout->set_layout_ids[0];
  device->Enqueue(FEX_GPU_VK_CMD_CREATE_PIPELINE_LAYOUT, pkt);
  *pPipelineLayout = layout;
  return VK_SUCCESS;
}

namespace {

void EmitSpecConstants(VkDevice device, uint32_t pipeline_id,
                       const VkPipelineShaderStageCreateInfo* stages, uint32_t stage_count) {
  if (!device || !stages || stage_count == 0u) {
    return;
  }
  std::vector<uint32_t> payload;
  uint32_t entry_count = 0u;
  for (uint32_t s = 0; s < stage_count; ++s) {
    const auto* spec = stages[s].pSpecializationInfo;
    if (!spec || spec->mapEntryCount == 0u || !spec->pMapEntries || spec->dataSize == 0u ||
        !spec->pData) {
      continue;
    }
    const auto* bytes = static_cast<const uint8_t*>(spec->pData);
    for (uint32_t e = 0; e < spec->mapEntryCount; ++e) {
      const auto& me = spec->pMapEntries[e];
      if (me.size == 0u || me.offset > spec->dataSize || me.size > spec->dataSize - me.offset) {
        continue;
      }
      uint32_t val = 0u;
      const size_t copy_sz = std::min<size_t>(me.size, sizeof(val));
      std::memcpy(&val, bytes + me.offset, copy_sz);
      payload.push_back(stages[s].stage);
      payload.push_back(me.constantID);
      payload.push_back(static_cast<uint32_t>(me.size));
      payload.push_back(val);
      ++entry_count;
    }
  }
  if (entry_count == 0u) {
    return;
  }
  const uint32_t data_bytes = static_cast<uint32_t>(payload.size() * sizeof(uint32_t));
  const uint32_t st_off = device->AllocStaging(payload.data(), data_bytes);
  if (st_off == UINT32_MAX) {
    return;
  }
  FexGpuVkCmdSetSpecConstants spkt{};
  spkt.pipeline_id = pipeline_id;
  spkt.staging_offset = st_off;
  spkt.entry_count = entry_count;
  spkt.data_bytes = data_bytes;
  device->Enqueue(FEX_GPU_VK_CMD_SET_SPEC_CONSTANTS, spkt);
}

} // namespace

VkResult fex_vkCreateGraphicsPipelines(VkDevice device, void* pipelineCache,
                                       uint32_t createInfoCount,
                                       const VkGraphicsPipelineCreateInfo* pCreateInfos,
                                       const void* pAllocator, VkPipeline* pPipelines) {
  (void)pipelineCache;
  (void)pAllocator;
  if (!device || (createInfoCount > 0u && (!pCreateInfos || !pPipelines))) {
    if (pPipelines && createInfoCount > 0u) {
      std::memset(pPipelines, 0, static_cast<size_t>(createInfoCount) * sizeof(VkPipeline));
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (createInfoCount == 0u) {
    return VK_SUCCESS;
  }
  for (uint32_t i = 0; i < createInfoCount; ++i) {
    if (const auto* vi = pCreateInfos[i].pVertexInputState) {
      const uint32_t b_cnt = vi->pVertexBindingDescriptions ? vi->vertexBindingDescriptionCount : 0u;
      const uint32_t a_cnt = vi->pVertexAttributeDescriptions ? vi->vertexAttributeDescriptionCount : 0u;
      if (b_cnt > UINT16_MAX || a_cnt > UINT16_MAX) {
        std::memset(pPipelines, 0, static_cast<size_t>(createInfoCount) * sizeof(VkPipeline));
        return VK_ERROR_INITIALIZATION_FAILED;
      }
    }
  }
  for (uint32_t i = 0; i < createInfoCount; ++i) {
    auto* pipe = new VkPipeline_T();
    pipe->id = device->next_resource_id++;
    FexGpuVkCmdCreateGraphicsPipeline pkt{};
    pkt.pipeline_id = pipe->id;
    pkt.layout_id = pCreateInfos[i].layout ? pCreateInfos[i].layout->id : 0u;
    for (uint32_t s = 0; pCreateInfos[i].pStages && s < pCreateInfos[i].stageCount; ++s) {
      const auto& st = pCreateInfos[i].pStages[s];
      if (st.stage == VK_SHADER_STAGE_VERTEX_BIT && st.module) {
        pkt.vs_shader_id = st.module->id;
      } else if (st.stage == VK_SHADER_STAGE_FRAGMENT_BIT && st.module) {
        pkt.fs_shader_id = st.module->id;
      }
    }
    bool separate_loc1_binding = false;
    bool separate_loc1_same_stride = false;
    if (const auto* vi = pCreateInfos[i].pVertexInputState) {
      if (vi->vertexBindingDescriptionCount > 0 && vi->pVertexBindingDescriptions) {
        pkt.vertex_stride = vi->pVertexBindingDescriptions[0].stride;
        if (vi->vertexBindingDescriptionCount >= 2u) {
          separate_loc1_binding = true;
          separate_loc1_same_stride =
              (vi->pVertexBindingDescriptions[1].stride == pkt.vertex_stride);
        }
      }
      if (vi->vertexAttributeDescriptionCount > 0 && vi->pVertexAttributeDescriptions) {
        for (uint32_t a = 0; a < vi->vertexAttributeDescriptionCount; ++a) {
          const auto& attr = vi->pVertexAttributeDescriptions[a];
          if (attr.location == 1 && attr.binding != 0u) {
            separate_loc1_binding = true;
          }
          if (attr.location == 0 && attr.format == VK_FORMAT_R32G32B32_SFLOAT) {
            pkt.attrib_mask |= 1u;
          } else if (attr.location == 1 && attr.format == VK_FORMAT_R32G32B32_SFLOAT) {
            pkt.attrib_mask |= 2u;
          } else if (attr.location == 1 && attr.format == VK_FORMAT_R32G32_SFLOAT) {
            pkt.attrib_mask |= 4u;
          } else if (attr.location == 1 && attr.format == VK_FORMAT_R32G32B32A32_SFLOAT) {
            pkt.attrib_mask |= 8u;
          } else if (attr.location == 2 && attr.format == VK_FORMAT_R32G32_SFLOAT) {
            pkt.attrib_mask |= 16u;
          }
        }
      }
      const uint32_t b_cnt = vi->pVertexBindingDescriptions ? vi->vertexBindingDescriptionCount : 0u;
      const uint32_t a_cnt = vi->pVertexAttributeDescriptions ? vi->vertexAttributeDescriptionCount : 0u;
      if (b_cnt > 0u || a_cnt > 0u) {
        const uint32_t payload_bytes = b_cnt * 12u + a_cnt * 16u;
        std::vector<uint8_t> layout_buf(payload_bytes, 0u);
        uint32_t pos = 0u;
        for (uint32_t b = 0; b < b_cnt; ++b) {
          const auto& vb = vi->pVertexBindingDescriptions[b];
          const uint32_t rec[3] = {vb.binding, vb.stride, vb.inputRate};
          std::memcpy(layout_buf.data() + pos, rec, 12u);
          pos += 12u;
        }
        for (uint32_t a = 0; a < a_cnt; ++a) {
          const auto& va = vi->pVertexAttributeDescriptions[a];
          const uint32_t rec[4] = {va.location, va.binding, va.format, va.offset};
          std::memcpy(layout_buf.data() + pos, rec, 16u);
          pos += 16u;
        }
        const uint32_t st_off = device->AllocStaging(layout_buf.data(), payload_bytes);
        if (st_off != UINT32_MAX) {
          FexGpuVkCmdSetVertexLayout lpkt{};
          lpkt.pipeline_id = pipe->id;
          lpkt.staging_offset = st_off;
          lpkt.binding_count = static_cast<uint16_t>(b_cnt);
          lpkt.attrib_count = static_cast<uint16_t>(a_cnt);
          lpkt.data_bytes = payload_bytes;
          device->Enqueue(FEX_GPU_VK_CMD_SET_VERTEX_LAYOUT, lpkt);
        }
      }
    }
    uint16_t pipe_flags = separate_loc1_binding ? 0x10u : 0u;
    if (separate_loc1_same_stride) {
      pipe_flags |= 0x20u;
    }
    if (const auto* cb = pCreateInfos[i].pColorBlendState) {
      for (uint32_t a = 0; a < cb->attachmentCount && cb->pAttachments; ++a) {
        if (cb->pAttachments[a].blendEnable) {
          pipe_flags |= 1u;
          break;
        }
      }
      if (cb->attachmentCount > 0u && cb->pAttachments) {
        const auto& att = cb->pAttachments[0];
        pkt.blend_state =
            (att.srcColorBlendFactor & 0x1Fu) |
            ((att.dstColorBlendFactor & 0x1Fu) << 5u) |
            ((att.colorBlendOp & 0x7u) << 10u) |
            ((att.srcAlphaBlendFactor & 0x1Fu) << 13u) |
            ((att.dstAlphaBlendFactor & 0x1Fu) << 18u) |
            ((att.alphaBlendOp & 0x7u) << 23u) |
            ((att.colorWriteMask & 0xFu) << 26u) |
            (1u << 30u) |
            ((att.blendEnable ? 1u : 0u) << 31u);
      }
    }
    if (const auto* ia = pCreateInfos[i].pInputAssemblyState) {
      uint16_t topo_bits = 0u;
      if (ia->topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP) {
        topo_bits = 1u;
      } else if (ia->topology == VK_PRIMITIVE_TOPOLOGY_LINE_LIST) {
        topo_bits = 2u;
      }
      pipe_flags |= static_cast<uint16_t>(topo_bits << 1u);
      pkt.raster_ms_state |= (ia->topology & 0xFFu) | (1u << 17u);
    }
    if (pCreateInfos[i].pMultisampleState) {
      struct FexVkMultisampleStateCreateInfo {
        uint32_t sType;
        const void* pNext;
        VkFlags flags;
        uint32_t rasterizationSamples;
        VkBool32 sampleShadingEnable;
        float minSampleShading;
        const uint32_t* pSampleMask;
        VkBool32 alphaToCoverageEnable;
        VkBool32 alphaToOneEnable;
      };
      const auto* ms =
          static_cast<const FexVkMultisampleStateCreateInfo*>(pCreateInfos[i].pMultisampleState);
      pkt.raster_ms_state |=
          ((ms->rasterizationSamples & 0xFFu) << 8u) |
          ((ms->alphaToCoverageEnable ? 1u : 0u) << 16u);
    }
    if (const auto* ds = pCreateInfos[i].pDepthStencilState) {
      pkt.depth_enable = ds->depthTestEnable ? 1u : 0u;
      pkt.depth_stencil_state =
          (ds->depthWriteEnable ? 1u : 0u) |
          ((ds->depthCompareOp & 0x7u) << 1u) |
          ((ds->stencilTestEnable ? 1u : 0u) << 4u) |
          (1u << 5u) |
          ((ds->front.compareMask & 0xFFu) << 8u) |
          ((ds->front.writeMask & 0xFFu) << 16u);
      auto pack_stencil = [](const VkStencilOpState& s) -> uint32_t {
        return (s.failOp & 0xFu) |
               ((s.passOp & 0xFu) << 4u) |
               ((s.depthFailOp & 0xFu) << 8u) |
               ((s.compareOp & 0xFu) << 12u);
      };
      pkt.stencil_front = pack_stencil(ds->front);
      pkt.stencil_back = pack_stencil(ds->back);
    }
    if (const auto* rs = pCreateInfos[i].pRasterizationState) {
      if ((rs->cullMode & VK_CULL_MODE_BACK_BIT) != 0u) {
        pkt.cull_mode = 2u;
      } else if ((rs->cullMode & VK_CULL_MODE_FRONT_BIT) != 0u) {
        pkt.cull_mode = 1u;
      } else {
        pkt.cull_mode = 0u;
      }
      if (rs->frontFace == VK_FRONT_FACE_CLOCKWISE) {
        pipe_flags |= 8u;
      }
    }
    EmitSpecConstants(device, pipe->id, pCreateInfos[i].pStages, pCreateInfos[i].stageCount);
    device->Enqueue(FEX_GPU_VK_CMD_CREATE_GRAPHICS_PIPELINE, pkt, pipe_flags);
    pPipelines[i] = pipe;
  }
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> gfx_pipe_count{0};
    const uint32_t idx = gfx_pipe_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[128];
      const int n = std::snprintf(
          buf, sizeof(buf),
          "[fex-vk-host] vkCreateGraphicsPipelines #%u count=%u first_id=%u\n",
          idx + 1u, createInfoCount, createInfoCount > 0u ? pPipelines[0]->id : 0u);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  return VK_SUCCESS;
}

VkResult fex_vkCreateComputePipelines(VkDevice device, void* pipelineCache,
                                      uint32_t createInfoCount,
                                      const VkComputePipelineCreateInfo* pCreateInfos,
                                      const void* pAllocator, VkPipeline* pPipelines) {
  (void)pipelineCache;
  (void)pAllocator;
  if (!device || !pCreateInfos || !pPipelines) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  for (uint32_t i = 0; i < createInfoCount; ++i) {
    auto* pipe = new VkPipeline_T();
    pipe->id = device->next_resource_id++;
    FexGpuVkCmdCreateComputePipeline pkt{};
    pkt.pipeline_id = pipe->id;
    pkt.layout_id = pCreateInfos[i].layout ? pCreateInfos[i].layout->id : 0u;
    pkt.cs_shader_id = pCreateInfos[i].stage.module ? pCreateInfos[i].stage.module->id : 0u;
    EmitSpecConstants(device, pipe->id, &pCreateInfos[i].stage, 1u);
    device->Enqueue(FEX_GPU_VK_CMD_CREATE_COMPUTE_PIPELINE, pkt);
    pPipelines[i] = pipe;
  }
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> comp_pipe_count{0};
    const uint32_t idx = comp_pipe_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[128];
      const int n = std::snprintf(
          buf, sizeof(buf),
          "[fex-vk-host] vkCreateComputePipelines #%u count=%u first_id=%u\n",
          idx + 1u, createInfoCount, createInfoCount > 0u ? pPipelines[0]->id : 0u);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  return VK_SUCCESS;
}

VkResult fex_vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo* pCreateInfo,
                                 const void* pAllocator, VkCommandPool* pCommandPool) {
  (void)pAllocator;
  if (!device || !pCreateInfo || !pCommandPool) {
    if (pCommandPool) {
      *pCommandPool = nullptr;
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  *pCommandPool = new VkCommandPool_T{pCreateInfo->queueFamilyIndex};
  return VK_SUCCESS;
}

VkResult fex_vkAllocateCommandBuffers(VkDevice device,
                                      const VkCommandBufferAllocateInfo* pAllocateInfo,
                                      VkCommandBuffer* pCommandBuffers) {
  if (!device || !pAllocateInfo || !pCommandBuffers) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  for (uint32_t i = 0; i < pAllocateInfo->commandBufferCount; ++i) {
    auto* cb = new VkCommandBuffer_T();
    cb->device = device;
    pCommandBuffers[i] = cb;
  }
  return VK_SUCCESS;
}

VkResult fex_vkBeginCommandBuffer(VkCommandBuffer commandBuffer,
                                  const VkCommandBufferBeginInfo* pBeginInfo) {
  (void)pBeginInfo;
  if (!commandBuffer) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  commandBuffer->recorded.clear();
  commandBuffer->deferred_staging.clear();
  commandBuffer->recorded_buffer_writes.clear();
  commandBuffer->recorded_image_writes.clear();
  commandBuffer->recording = true;
  return VK_SUCCESS;
}

void fex_vkCmdBindPipeline(VkCommandBuffer commandBuffer, uint32_t pipelineBindPoint,
                           VkPipeline pipeline) {
  if (!commandBuffer || !commandBuffer->recording) {
    return;
  }
  FexGpuVkCmdBindPipeline pkt{};
  pkt.bind_point = pipelineBindPoint;
  pkt.pipeline_id = pipeline ? pipeline->id : 0u;
  commandBuffer->Record(FEX_GPU_VK_CMD_BIND_PIPELINE, pkt);
}

void fex_vkCmdBindDescriptorSets(VkCommandBuffer commandBuffer, uint32_t pipelineBindPoint,
                                 VkPipelineLayout layout, uint32_t firstSet,
                                 uint32_t descriptorSetCount,
                                 const VkDescriptorSet* pDescriptorSets,
                                 uint32_t dynamicOffsetCount, const uint32_t* pDynamicOffsets) {
  (void)layout;
  if (!commandBuffer || !commandBuffer->recording || !pDescriptorSets ||
      firstSet >= 4u || descriptorSetCount == 0u) {
    return;
  }
  const uint32_t max_count =
      (descriptorSetCount < (4u - firstSet)) ? descriptorSetCount : (4u - firstSet);
  for (uint32_t i = 0; i < max_count; ++i) {
    const uint32_t set_idx = firstSet + i;
    FexGpuVkCmdBindBindGroup pkt{};
    pkt.bind_point = pipelineBindPoint;
    pkt.set_index = set_idx;
    pkt.bind_group_id = pDescriptorSets[i] ? pDescriptorSets[i]->id : 0u;
    uint16_t flags = 0u;
    if (i < dynamicOffsetCount && pDynamicOffsets) {
      pkt.dynamic_offset = pDynamicOffsets[i];
      flags = FEX_GPU_VK_BIND_GROUP_FLAG_DYNAMIC_OFFSET;
    }
    commandBuffer->Record(FEX_GPU_VK_CMD_BIND_BIND_GROUP, pkt, flags);
  }
}

void fex_vkCmdBeginRenderPass(VkCommandBuffer commandBuffer,
                              const VkRenderPassBeginInfo* pRenderPassBegin, uint32_t contents) {
  (void)contents;
  if (!commandBuffer || !commandBuffer->recording || !pRenderPassBegin) {
    return;
  }
  const auto* fb = pRenderPassBegin->framebuffer;
  const bool load_color = pRenderPassBegin->renderPass && pRenderPassBegin->renderPass->load_color;
  if (fb && fb->color_count > 1u) {
    FexGpuVkCmdBeginRenderPassMrt pkt{};
    pkt.color_count = fb->color_count <= 4u ? fb->color_count : 4u;
    for (uint32_t i = 0; i < 4u; ++i) {
      pkt.color_image_ids[i] = fb->color_image_ids[i];
    }
    pkt.depth_image_id = fb->depth_image_id;
    pkt.width = pRenderPassBegin->renderArea.extent.width;
    pkt.height = pRenderPassBegin->renderArea.extent.height;
    if (pRenderPassBegin->clearValueCount > 0 && pRenderPassBegin->pClearValues) {
      const auto& c = pRenderPassBegin->pClearValues[0].color.float32;
      pkt.clear_r = c[0];
      pkt.clear_g = c[1];
      pkt.clear_b = c[2];
      pkt.clear_a = c[3];
    }
    uint16_t flags = 0u;
    if (load_color) {
      flags |= FEX_GPU_VK_RENDER_PASS_MRT_FLAG_LOAD_COLOR;
    }
    if (fb->depth_image_id != 0u) {
      flags |= FEX_GPU_VK_RENDER_PASS_MRT_FLAG_HAS_DEPTH;
    }
    commandBuffer->Record(FEX_GPU_VK_CMD_BEGIN_RENDER_PASS_MRT, pkt, flags);
    return;
  }
  FexGpuVkCmdBeginRenderPass pkt{};
  pkt.width = pRenderPassBegin->renderArea.extent.width;
  pkt.height = pRenderPassBegin->renderArea.extent.height;
  uint16_t flags = 0u;
  if (fb && fb->color_image_id != 0u) {
    pkt.framebuffer_id = fb->color_image_id;
    flags |= FEX_GPU_VK_RENDER_PASS_FLAG_OFFSCREEN;
  }
  if (load_color) {
    flags |= FEX_GPU_VK_RENDER_PASS_FLAG_LOAD_COLOR;
  }
  if (pRenderPassBegin->clearValueCount > 0 && pRenderPassBegin->pClearValues) {
    const auto& c = pRenderPassBegin->pClearValues[0].color.float32;
    pkt.clear_r = c[0];
    pkt.clear_g = c[1];
    pkt.clear_b = c[2];
    pkt.clear_a = c[3];
  }
  commandBuffer->Record(FEX_GPU_VK_CMD_BEGIN_RENDER_PASS, pkt, flags);
}

void fex_vkCmdBindVertexBuffers(VkCommandBuffer commandBuffer, uint32_t firstBinding,
                                uint32_t bindingCount, const VkBuffer* pBuffers,
                                const VkDeviceSize* pOffsets) {
  constexpr uint32_t kMaxVertexBindings = 32u;
  if (!commandBuffer || !commandBuffer->recording || !pBuffers ||
      bindingCount == 0u || firstBinding >= kMaxVertexBindings) {
    return;
  }
  const uint32_t max_count =
      (bindingCount < (kMaxVertexBindings - firstBinding)) ? bindingCount : (kMaxVertexBindings - firstBinding);
  for (uint32_t i = 0; i < max_count; ++i) {
    FexGpuVkCmdBindVertexBuffers pkt{};
    pkt.first_binding = firstBinding + i;
    pkt.binding_count = 1u;
    pkt.buffer_id = pBuffers[i] ? pBuffers[i]->id : 0u;
    pkt.offset = pOffsets ? pOffsets[i] : 0u;
    commandBuffer->Record(FEX_GPU_VK_CMD_BIND_VERTEX_BUFFERS, pkt);
  }
}

void fex_vkCmdBindIndexBuffer(VkCommandBuffer commandBuffer, VkBuffer buffer,
                              VkDeviceSize offset, uint32_t indexType) {
  if (!commandBuffer || !commandBuffer->recording) {
    return;
  }
  FexGpuVkCmdBindIndexBuffer pkt{};
  pkt.buffer_id = buffer ? buffer->id : 0u;
  pkt.index_type = indexType;
  pkt.offset = offset;
  commandBuffer->Record(FEX_GPU_VK_CMD_BIND_INDEX_BUFFER, pkt);
}

static void fex_vkCmdBindIndexBuffer2(VkCommandBuffer commandBuffer, VkBuffer buffer,
                                      VkDeviceSize offset, VkDeviceSize size, uint32_t indexType) {
  (void)size;
  fex_vkCmdBindIndexBuffer(commandBuffer, buffer, offset, indexType);
}

void fex_vkCmdDraw(VkCommandBuffer commandBuffer, uint32_t vertexCount, uint32_t instanceCount,
                   uint32_t firstVertex, uint32_t firstInstance) {
  if (!commandBuffer || !commandBuffer->recording) {
    return;
  }
  FexGpuVkCmdDraw pkt{};
  pkt.vertex_count = vertexCount;
  pkt.instance_count = instanceCount;
  pkt.first_vertex = firstVertex;
  pkt.first_instance = firstInstance;
  commandBuffer->Record(FEX_GPU_VK_CMD_DRAW, pkt);
}

void fex_vkCmdDrawIndexed(VkCommandBuffer commandBuffer, uint32_t indexCount,
                          uint32_t instanceCount, uint32_t firstIndex,
                          int32_t vertexOffset, uint32_t firstInstance) {
  if (!commandBuffer || !commandBuffer->recording) {
    return;
  }
  FexGpuVkCmdDrawIndexed pkt{};
  pkt.index_count = indexCount;
  pkt.instance_count = instanceCount;
  pkt.first_index = firstIndex;
  pkt.vertex_offset = vertexOffset;
  pkt.first_instance = firstInstance;
  commandBuffer->Record(FEX_GPU_VK_CMD_DRAW_INDEXED, pkt);
}

void fex_vkCmdDispatch(VkCommandBuffer commandBuffer, uint32_t groupCountX,
                       uint32_t groupCountY, uint32_t groupCountZ) {
  if (!commandBuffer || !commandBuffer->recording) {
    return;
  }
  FexGpuVkCmdDispatch pkt{};
  pkt.group_count_x = groupCountX;
  pkt.group_count_y = groupCountY;
  pkt.group_count_z = groupCountZ;
  commandBuffer->Record(FEX_GPU_VK_CMD_DISPATCH, pkt);
}

void fex_vkCmdEndRenderPass(VkCommandBuffer commandBuffer) {
  if (!commandBuffer || !commandBuffer->recording) {
    return;
  }
  FexGpuVkCmdEndRenderPass pkt{};
  commandBuffer->Record(FEX_GPU_VK_CMD_END_RENDER_PASS, pkt);
}

VkResult fex_vkEndCommandBuffer(VkCommandBuffer commandBuffer) {
  if (!commandBuffer) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  commandBuffer->recording = false;
  return VK_SUCCESS;
}

VkResult fex_vkQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                           VkFence fence) {
  if (!queue || !queue->device || (submitCount > 0u && !pSubmits)) {
    if (HostVkDebugEnabled()) {
      char buf[128];
      const int n = std::snprintf(buf, sizeof(buf),
                                  "[fex-vk-host] vkQueueSubmit error queue=%p dev=%p\n",
                                  static_cast<void*>(queue),
                                  queue ? static_cast<void*>(queue->device) : nullptr);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* dev = queue->device;
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> qs_entry_count{0};
    const uint32_t idx = qs_entry_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[128];
      const int n = std::snprintf(
          buf, sizeof(buf), "[fex-vk-host] vkQueueSubmit #%u entry submitCount=%u fence=%p\n",
          idx + 1u, submitCount, static_cast<void*>(fence));
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  auto find_timeline_info = [](const void* pNext) -> const VkTimelineSemaphoreSubmitInfo* {
    struct BaseHdr {
      uint32_t sType;
      const void* pNext;
    };
    const void* cur = pNext;
    while (cur) {
      const auto* hdr = static_cast<const BaseHdr*>(cur);
      if (hdr->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) {
        return static_cast<const VkTimelineSemaphoreSubmitInfo*>(cur);
      }
      cur = hdr->pNext;
    }
    return nullptr;
  };
  // Wait on timeline semaphores BEFORE locking dev->mu so concurrent vkQueueSubmit
  // calls on the same device can still acquire dev->mu and signal those semaphores.
  for (uint32_t s = 0; s < submitCount; ++s) {
    const auto& sub = pSubmits[s];
    if (const auto* ts = find_timeline_info(sub.pNext)) {
      if (sub.waitSemaphoreCount > 0 && sub.pWaitSemaphores && ts->pWaitSemaphoreValues) {
        const uint32_t n = std::min(sub.waitSemaphoreCount, ts->waitSemaphoreValueCount);
        for (uint32_t w = 0; w < n; ++w) {
          VkSemaphore sem = sub.pWaitSemaphores[w];
          if (sem && sem->type == VK_SEMAPHORE_TYPE_TIMELINE) {
            const uint64_t target = ts->pWaitSemaphoreValues[w];
            std::unique_lock<std::mutex> sem_lk(sem->mu);
            sem->cv.wait(sem_lk,
                         [&] { return sem->value.load(std::memory_order_acquire) >= target; });
          }
        }
      }
    }
  }
  std::lock_guard<std::recursive_mutex> lk(dev->mu);
  uint32_t total_cmdbufs = 0;
  for (uint32_t s = 0; s < submitCount; ++s) {
    const auto& sub = pSubmits[s];
    if (!sub.pCommandBuffers) {
      continue;
    }
    for (uint32_t c = 0; c < sub.commandBufferCount; ++c) {
      VkCommandBuffer cb = sub.pCommandBuffers[c];
      if (!cb) {
        continue;
      }
      ++total_cmdbufs;
      size_t patch_idx = 0;
      size_t off = 0;
      while (off + sizeof(FexGpuCmdHeader) <= cb->recorded.size()) {
        FexGpuCmdHeader hdr{};
        std::memcpy(&hdr, cb->recorded.data() + off, sizeof(hdr));
        if (hdr.size_bytes < sizeof(FexGpuCmdHeader) || hdr.size_bytes > cb->recorded.size() - off) {
          break;
        }
        if (patch_idx < cb->deferred_staging.size() &&
            cb->deferred_staging[patch_idx].recorded_offset == off &&
            hdr.size_bytes <= 64u) {
          const auto& patch = cb->deferred_staging[patch_idx++];
          uint8_t local_pkt[64]{};
          std::memcpy(local_pkt, cb->recorded.data() + off, hdr.size_bytes);
          const uint32_t st_off = dev->AllocStaging(patch.bytes.data(), static_cast<uint32_t>(patch.bytes.size()));
          if (st_off != UINT32_MAX &&
              patch.staging_field_offset + sizeof(uint32_t) <= hdr.size_bytes) {
            std::memcpy(local_pkt + patch.staging_field_offset, &st_off, sizeof(uint32_t));
          }
          dev->EnqueueRaw(local_pkt, hdr.size_bytes);
        } else {
          dev->EnqueueRaw(cb->recorded.data() + off, hdr.size_bytes);
        }
        off += hdr.size_bytes;
      }
      for (const auto& w : cb->recorded_buffer_writes) {
        auto it = dev->buffers_by_id.find(w.buffer_id);
        if (it != dev->buffers_by_id.end() && it->second) {
          if (!w.require_mapped ||
              (it->second->bound_memory && it->second->bound_memory->mapped)) {
            MarkBufferGpuWritten(dev, it->second, w.offset, w.size);
          }
        }
      }
      for (uint32_t img_id : cb->recorded_image_writes) {
        auto it = dev->images_by_id.find(img_id);
        if (it != dev->images_by_id.end() && it->second) {
          it->second->gpu_written = true;
          if (!it->second->counted_gpu_written && it->second->bound_memory &&
              it->second->bound_memory->mapped) {
            it->second->counted_gpu_written = true;
            dev->IncrementGpuWrittenCount();
          }
        }
      }
    }
  }

  FexGpuVkCmdQueueSubmit pkt{};
  pkt.queue_id = queue->id;
  pkt.cmdbuf_count = total_cmdbufs;
  dev->Enqueue(FEX_GPU_VK_CMD_QUEUE_SUBMIT, pkt);
  const int32_t rc = dev->SubmitLocked(FEX_GPU_SUBMIT_NONE);
  dev->staging_offset = 0u;
  if (rc < 0) {
    if (HostVkDebugEnabled()) {
      char buf[128];
      const int n = std::snprintf(buf, sizeof(buf),
                                  "[fex-vk-host] vkQueueSubmit failed rc=%d cmdbufs=%u\n",
                                  rc, total_cmdbufs);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  for (uint32_t s = 0; s < submitCount; ++s) {
    const auto& sub = pSubmits[s];
    if (const auto* ts = find_timeline_info(sub.pNext)) {
      if (sub.signalSemaphoreCount > 0 && sub.pSignalSemaphores && ts->pSignalSemaphoreValues) {
        const uint32_t n = std::min(sub.signalSemaphoreCount, ts->signalSemaphoreValueCount);
        for (uint32_t sig = 0; sig < n; ++sig) {
          VkSemaphore sem = sub.pSignalSemaphores[sig];
          if (sem && sem->type == VK_SEMAPHORE_TYPE_TIMELINE) {
            const uint64_t val = ts->pSignalSemaphoreValues[sig];
            {
              std::lock_guard<std::mutex> lk(sem->mu);
              uint64_t cur = sem->value.load(std::memory_order_relaxed);
              if (val > cur) {
                sem->value.store(val, std::memory_order_release);
              }
            }
            sem->cv.notify_all();
          }
        }
      }
    }
  }
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> submit_count{0};
    const uint32_t idx = submit_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 32u) {
      char buf[128];
      const int n = std::snprintf(buf, sizeof(buf),
                                  "[fex-vk-host] vkQueueSubmit #%u submits=%u cmdbufs=%u\n",
                                  idx + 1u, submitCount, total_cmdbufs);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  if (fence) {
    SignalFence(fence);
  }
  return VK_SUCCESS;
}

VkResult fex_vkQueueWaitIdle(VkQueue queue) {
  if (!queue || !queue->device) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (queue->device->SubmitLocked(FEX_GPU_SUBMIT_SYNC) < 0) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  SyncDeviceCoherentReadbacks(queue->device);
  return VK_SUCCESS;
}

VkResult fex_vkDeviceWaitIdle(VkDevice device) {
  if (!device) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (device->SubmitLocked(FEX_GPU_SUBMIT_SYNC) < 0) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  SyncDeviceCoherentReadbacks(device);
  return VK_SUCCESS;
}

VkResult fex_vkEnumerateInstanceExtensionProperties(const char* pLayerName,
                                                    uint32_t* pPropertyCount,
                                                    VkExtensionProperties* pProperties) {
  (void)pLayerName;
  if (!pPropertyCount) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  static constexpr struct {
    const char* name;
    uint32_t ver;
  } kExts[] = {
      {"VK_KHR_surface", 25u},
      {"VK_KHR_xcb_surface", 6u},
      {"VK_KHR_xlib_surface", 6u},
      {"VK_KHR_wayland_surface", 6u},
      {"VK_EXT_headless_surface", 1u},
      {"VK_KHR_get_physical_device_properties2", 2u},
      {"VK_KHR_get_surface_capabilities2", 1u},
      {"VK_EXT_swapchain_colorspace", 4u},
      {"VK_EXT_debug_utils", 2u},
      {"VK_EXT_surface_maintenance1", 1u},
      {"VK_KHR_external_memory_capabilities", 1u},
      {"VK_KHR_external_semaphore_capabilities", 1u},
      {"VK_KHR_external_fence_capabilities", 1u},
  };
  constexpr uint32_t kCount = sizeof(kExts) / sizeof(kExts[0]);
  if (!pProperties) {
    *pPropertyCount = kCount;
    return VK_SUCCESS;
  }
  const uint32_t n = std::min(*pPropertyCount, kCount);
  for (uint32_t i = 0; i < n; ++i) {
    std::memset(&pProperties[i], 0, sizeof(VkExtensionProperties));
    std::strncpy(pProperties[i].extensionName, kExts[i].name, VK_MAX_EXTENSION_NAME_SIZE - 1);
    pProperties[i].specVersion = kExts[i].ver;
  }
  const bool incomplete = (*pPropertyCount < kCount);
  *pPropertyCount = n;
  return incomplete ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult fex_vkEnumerateInstanceLayerProperties(uint32_t* pPropertyCount,
                                                VkLayerProperties* pProperties) {
  (void)pProperties;
  if (!pPropertyCount) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  *pPropertyCount = 0u;
  return VK_SUCCESS;
}

VkResult fex_vkEnumerateDeviceExtensionProperties(VkPhysicalDevice physicalDevice,
                                                  const char* pLayerName,
                                                  uint32_t* pPropertyCount,
                                                  VkExtensionProperties* pProperties) {
  (void)physicalDevice;
  (void)pLayerName;
  if (!pPropertyCount) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  struct ExtEntry {
    const char* name;
    uint32_t version;
  };
  static constexpr ExtEntry kExts[] = {
      {"VK_KHR_swapchain", 70u},
      {"VK_KHR_timeline_semaphore", 2u},
      {"VK_KHR_dynamic_rendering", 1u},
      {"VK_EXT_extended_dynamic_state", 1u},
      {"VK_EXT_extended_dynamic_state2", 1u},
      {"VK_KHR_copy_commands2", 1u},
      {"VK_KHR_descriptor_update_template", 1u},
      {"VK_KHR_synchronization2", 1u},
      {"VK_KHR_create_renderpass2", 1u},
      {"VK_KHR_depth_stencil_resolve", 1u},
      {"VK_KHR_maintenance1", 2u},
      {"VK_KHR_maintenance2", 1u},
      {"VK_KHR_maintenance3", 1u},
      {"VK_KHR_maintenance4", 2u},
      {"VK_KHR_imageless_framebuffer", 1u},
      {"VK_KHR_sampler_mirror_clamp_to_edge", 3u},
      {"VK_KHR_shader_draw_parameters", 1u},
      {"VK_KHR_bind_memory2", 1u},
      {"VK_KHR_get_memory_requirements2", 1u},
      {"VK_KHR_dedicated_allocation", 3u},
      {"VK_KHR_external_memory", 1u},
      {"VK_KHR_external_semaphore", 1u},
      {"VK_KHR_external_fence", 1u},
      {"VK_KHR_swapchain_mutable_format", 1u},
      {"VK_KHR_image_format_list", 1u},
      {"VK_EXT_vertex_attribute_divisor", 3u},
      {"VK_EXT_depth_clip_enable", 1u},
      {"VK_EXT_custom_border_color", 12u},
      {"VK_EXT_robustness2", 1u},
      {"VK_KHR_driver_properties", 1u},
      {"VK_KHR_shader_float_controls", 4u},
      {"VK_KHR_spirv_1_4", 1u},
      {"VK_EXT_line_rasterization", 1u},
      {"VK_EXT_extended_dynamic_state3", 2u},
      {"VK_EXT_transform_feedback", 1u},
  };
  constexpr uint32_t kCount = sizeof(kExts) / sizeof(kExts[0]);
  if (!pProperties) {
    *pPropertyCount = kCount;
    return VK_SUCCESS;
  }
  const uint32_t n = std::min(*pPropertyCount, kCount);
  for (uint32_t i = 0; i < n; ++i) {
    std::memset(&pProperties[i], 0, sizeof(VkExtensionProperties));
    std::strncpy(pProperties[i].extensionName, kExts[i].name, VK_MAX_EXTENSION_NAME_SIZE - 1);
    pProperties[i].specVersion = kExts[i].version;
  }
  const bool incomplete = (*pPropertyCount < kCount);
  *pPropertyCount = n;
  return incomplete ? VK_INCOMPLETE : VK_SUCCESS;
}

void fex_vkGetPhysicalDeviceFeatures(VkPhysicalDevice physicalDevice,
                                     VkPhysicalDeviceFeatures* pFeatures) {
  (void)physicalDevice;
  if (pFeatures) {
    std::memset(pFeatures, 0, sizeof(*pFeatures));
    // Core DXVK/Vulkan 1.0 features supported by the bridge.
    static constexpr uint32_t kEnabledFeatures[] = {
        0,  // robustBufferAccess
        1,  // fullDrawIndexUint32
        2,  // imageCubeArray
        3,  // independentBlend
        4,  // geometryShader
        5,  // tessellationShader
        6,  // sampleRateShading
        7,  // dualSrcBlend
        8,  // logicOp
        9,  // multiDrawIndirect
        10, // drawIndirectFirstInstance
        11, // depthClamp
        12, // depthBiasClamp
        13, // fillModeNonSolid
        14, // depthBounds
        15, // wideLines
        16, // largePoints
        17, // alphaToOne
        18, // multiViewport
        19, // samplerAnisotropy
        22, // textureCompressionBC
        23, // occlusionQueryPrecise
        24, // pipelineStatisticsQuery
        25, // vertexPipelineStoresAndAtomics
        26, // fragmentStoresAndAtomics
        27, // shaderTessellationAndGeometryPointSize
        28, // shaderImageGatherExtended
        29, // shaderStorageImageExtendedFormats
        30, // shaderStorageImageMultisample
        31, // shaderStorageImageReadWithoutFormat
        32, // shaderStorageImageWriteWithoutFormat
        33, // shaderUniformBufferArrayDynamicIndexing
        34, // shaderSampledImageArrayDynamicIndexing
        35, // shaderStorageBufferArrayDynamicIndexing
        36, // shaderStorageImageArrayDynamicIndexing
        37, // shaderClipDistance
        38, // shaderCullDistance
        39, // shaderFloat64
        40, // shaderInt64
        41, // shaderInt16
        43, // shaderResourceMinLod
        53, // variableMultisampleRate
        54, // inheritedQueries
    };
    for (uint32_t idx : kEnabledFeatures) {
      pFeatures->features[idx] = VK_TRUE;
    }
  }
}

namespace {
void PopulateVulkanFeaturesPNext(void* pNext) {
  struct BaseOut {
    uint32_t sType;
    void* pNext;
  };
  void* cur = pNext;
  while (cur) {
    auto* hdr = static_cast<BaseOut*>(cur);
    if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
      auto* f12 = static_cast<VkPhysicalDeviceVulkan12Features*>(cur);
      std::memset(f12->fields, 0, sizeof(f12->fields));
      f12->fields[0] = VK_TRUE;  // samplerMirrorClampToEdge
      f12->fields[1] = VK_TRUE;  // drawIndirectCount
      f12->fields[9] = VK_TRUE;  // descriptorIndexing
      f12->fields[14] = VK_TRUE; // shaderSampledImageArrayNonUniformIndexing
      f12->fields[21] = VK_TRUE; // descriptorBindingSampledImageUpdateAfterBind
      f12->fields[27] = VK_TRUE; // descriptorBindingPartiallyBound
      f12->fields[29] = VK_TRUE; // runtimeDescriptorArray
      f12->fields[30] = VK_TRUE; // samplerFilterMinmax
      f12->fields[31] = VK_TRUE; // scalarBlockLayout
      f12->fields[32] = VK_TRUE; // imagelessFramebuffer
      f12->fields[33] = VK_TRUE; // uniformBufferStandardLayout
      f12->fields[34] = VK_TRUE; // shaderSubgroupExtendedTypes
      f12->fields[35] = VK_TRUE; // separateDepthStencilLayouts
      f12->fields[36] = VK_TRUE; // hostQueryReset
      f12->fields[37] = VK_TRUE; // timelineSemaphore
      f12->fields[38] = VK_TRUE; // bufferDeviceAddress
      f12->fields[41] = VK_TRUE; // vulkanMemoryModel
      f12->fields[44] = VK_TRUE; // shaderOutputViewportIndex
      f12->fields[45] = VK_TRUE; // shaderOutputLayer
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES) {
      auto* dr = static_cast<VkPhysicalDeviceDynamicRenderingFeatures*>(cur);
      dr->dynamicRendering = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES) {
      auto* ts = static_cast<VkPhysicalDeviceTimelineSemaphoreFeatures*>(cur);
      ts->timelineSemaphore = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT) {
      auto* eds = static_cast<VkPhysicalDeviceExtendedDynamicStateFeaturesEXT*>(cur);
      eds->extendedDynamicState = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES) {
      auto* s2 = static_cast<VkPhysicalDeviceSynchronization2Features*>(cur);
      s2->synchronization2 = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT) {
      auto* dc = static_cast<VkPhysicalDeviceDepthClipEnableFeaturesEXT*>(cur);
      dc->depthClipEnable = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT) {
      auto* cb = static_cast<VkPhysicalDeviceCustomBorderColorFeaturesEXT*>(cur);
      cb->customBorderColors = VK_TRUE;
      cb->customBorderColorWithoutFormat = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT) {
      auto* r2 = static_cast<VkPhysicalDeviceRobustness2FeaturesEXT*>(cur);
      r2->robustBufferAccess2 = VK_TRUE;
      r2->robustImageAccess2 = VK_TRUE;
      r2->nullDescriptor = VK_TRUE;
    } else if (hdr->sType ==
               VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT) {
      auto* vad = static_cast<VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT*>(cur);
      vad->vertexAttributeInstanceRateDivisor = VK_TRUE;
      vad->vertexAttributeInstanceRateZeroDivisor = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES) {
      auto* f11 = static_cast<VkPhysicalDeviceVulkan11Features*>(cur);
      std::memset(f11->fields, 0, sizeof(f11->fields));
      f11->fields[11] = VK_TRUE; // shaderDrawParameters
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES) {
      auto* hqr = static_cast<VkPhysicalDeviceHostQueryResetFeatures*>(cur);
      hqr->hostQueryReset = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES) {
      auto* sbl = static_cast<VkPhysicalDeviceScalarBlockLayoutFeatures*>(cur);
      sbl->scalarBlockLayout = VK_TRUE;
    } else if (hdr->sType ==
               VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES) {
      auto* ubs = static_cast<VkPhysicalDeviceUniformBufferStandardLayoutFeatures*>(cur);
      ubs->uniformBufferStandardLayout = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES) {
      auto* ilf = static_cast<VkPhysicalDeviceImagelessFramebufferFeatures*>(cur);
      ilf->imagelessFramebuffer = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT) {
      auto* lr = static_cast<VkPhysicalDeviceLineRasterizationFeaturesEXT*>(cur);
      std::memset(&lr->rectangularLines, 0, sizeof(VkBool32) * 6u);
      lr->rectangularLines = VK_TRUE;
      lr->bresenhamLines = VK_TRUE;
      lr->smoothLines = VK_TRUE;
    } else if (hdr->sType ==
               VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT) {
      auto* tf = static_cast<VkPhysicalDeviceTransformFeedbackFeaturesEXT*>(cur);
      tf->transformFeedback = VK_TRUE;
      tf->geometryStreams = VK_TRUE;
    } else if (hdr->sType ==
               VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES) {
      auto* yc = static_cast<VkPhysicalDeviceSamplerYcbcrConversionFeatures*>(cur);
      yc->samplerYcbcrConversion = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES) {
      auto* di = static_cast<VkPhysicalDeviceDescriptorIndexingFeatures*>(cur);
      std::memset(di->fields, 0, sizeof(di->fields));
      di->fields[1] = VK_TRUE;  // shaderSampledImageArrayNonUniformIndexing
      di->fields[12] = VK_TRUE; // descriptorBindingPartiallyBound
      di->fields[19] = VK_TRUE; // runtimeDescriptorArray
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES) {
      auto* bda = static_cast<VkPhysicalDeviceBufferDeviceAddressFeatures*>(cur);
      bda->bufferDeviceAddress = VK_TRUE;
      bda->bufferDeviceAddressCaptureReplay = VK_FALSE;
      bda->bufferDeviceAddressMultiDevice = VK_FALSE;
    } else if (hdr->sType ==
               VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT) {
      auto* eds2 = static_cast<VkPhysicalDeviceExtendedDynamicState2FeaturesEXT*>(cur);
      eds2->extendedDynamicState2 = VK_TRUE;
      eds2->extendedDynamicState2LogicOp = VK_TRUE;
      eds2->extendedDynamicState2PatchControlPoints = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES) {
      auto* m4 = static_cast<VkPhysicalDeviceMaintenance4Features*>(cur);
      m4->maintenance4 = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) {
      auto* f13 = static_cast<VkPhysicalDeviceVulkan13Features*>(cur);
      f13->robustImageAccess = VK_TRUE;
      f13->inlineUniformBlock = VK_TRUE;
      f13->descriptorBindingInlineUniformBlockUpdateAfterBind = VK_TRUE;
      f13->pipelineCreationCacheControl = VK_TRUE;
      f13->privateData = VK_TRUE;
      f13->shaderDemoteToHelperInvocation = VK_TRUE;
      f13->shaderTerminateInvocation = VK_TRUE;
      f13->subgroupSizeControl = VK_TRUE;
      f13->computeFullSubgroups = VK_TRUE;
      f13->synchronization2 = VK_TRUE;
      f13->textureCompressionASTC_HDR = VK_FALSE;
      f13->shaderZeroInitializeWorkgroupMemory = VK_TRUE;
      f13->dynamicRendering = VK_TRUE;
      f13->shaderIntegerDotProduct = VK_TRUE;
      f13->maintenance4 = VK_TRUE;
    }
    cur = hdr->pNext;
  }
}

void PopulateVulkanPropertiesPNext(void* pNext) {
  struct BaseOut {
    uint32_t sType;
    void* pNext;
  };
  void* cur = pNext;
  while (cur) {
    auto* hdr = static_cast<BaseOut*>(cur);
    if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT) {
      auto* vad = static_cast<VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT*>(cur);
      vad->maxVertexAttribDivisor = 0xFFFFFFFFu;
    } else if (hdr->sType ==
               VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT) {
      auto* cb = static_cast<VkPhysicalDeviceCustomBorderColorPropertiesEXT*>(cur);
      cb->maxCustomBorderColorSamplers = 4096u;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_PROPERTIES_EXT) {
      auto* r2 = static_cast<VkPhysicalDeviceRobustness2PropertiesEXT*>(cur);
      r2->robustStorageBufferAccessSizeAlignment = 4ull;
      r2->robustUniformBufferAccessSizeAlignment = 256ull;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES) {
      auto* p11 = static_cast<VkPhysicalDeviceVulkan11Properties*>(cur);
      std::memset(p11->deviceUUID, 0xFE, 16u);
      std::memset(p11->driverUUID, 0x86, 16u);
      std::memset(p11->deviceLUID, 0, 8u);
      p11->deviceNodeMask = 1u;
      p11->deviceLUIDValid = VK_FALSE;
      p11->subgroupSize = 32u;
      p11->subgroupSupportedStages = 0x3Fu;
      p11->subgroupSupportedOperations = 0x7Fu;
      p11->subgroupQuadOperationsInAllStages = VK_FALSE;
      p11->pointClippingBehavior = 0u;
      p11->maxMultiviewViewCount = 6u;
      p11->maxMultiviewInstanceIndex = 0x7FFFFFFFu;
      p11->protectedNoFault = VK_FALSE;
      p11->maxPerSetDescriptors = 1024u;
      p11->maxMemoryAllocationSize = 256ull * 1024ull * 1024ull;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES) {
      auto* p12 = static_cast<VkPhysicalDeviceVulkan12Properties*>(cur);
      void* saved_next = p12->pNext;
      std::memset(p12, 0, sizeof(*p12));
      p12->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
      p12->pNext = saved_next;
      p12->driverID = 1u;
      std::strncpy(p12->driverName, "FEX WebGPU", sizeof(p12->driverName) - 1);
      std::strncpy(p12->driverInfo, "Wafex Bridge", sizeof(p12->driverInfo) - 1);
      p12->conformanceVersion[0] = 1u;
      p12->conformanceVersion[1] = 2u;
      p12->maxPerStageDescriptorUpdateAfterBindSamplers = 1024u;
      p12->maxPerStageDescriptorUpdateAfterBindUniformBuffers = 1024u;
      p12->maxPerStageDescriptorUpdateAfterBindStorageBuffers = 1024u;
      p12->maxPerStageDescriptorUpdateAfterBindSampledImages = 1024u;
      p12->maxPerStageDescriptorUpdateAfterBindStorageImages = 1024u;
      p12->maxPerStageUpdateAfterBindResources = 4096u;
      p12->maxTimelineSemaphoreValueDifference = 0xFFFFFFFFull;
      p12->framebufferIntegerColorSampleCounts = 0xFu;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES) {
      auto* p13 = static_cast<VkPhysicalDeviceVulkan13Properties*>(cur);
      void* saved_next = p13->pNext;
      std::memset(p13, 0, sizeof(*p13));
      p13->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES;
      p13->pNext = saved_next;
      p13->minSubgroupSize = 32u;
      p13->maxSubgroupSize = 32u;
      p13->maxComputeWorkgroupSubgroups = 32u;
      p13->requiredSubgroupSizeStages = 0x3Fu;
      p13->maxInlineUniformBlockSize = 256u;
      p13->maxPerStageDescriptorInlineUniformBlocks = 4u;
      p13->maxPerStageDescriptorUpdateAfterBindInlineUniformBlocks = 4u;
      p13->maxDescriptorSetInlineUniformBlocks = 4u;
      p13->maxDescriptorSetUpdateAfterBindInlineUniformBlocks = 4u;
      p13->maxInlineUniformTotalSize = 1024u;
      p13->storageTexelBufferOffsetAlignmentBytes = 16ull;
      p13->uniformTexelBufferOffsetAlignmentBytes = 16ull;
      p13->maxBufferSize = 256ull * 1024ull * 1024ull;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES) {
      auto* dp = static_cast<VkPhysicalDeviceDriverProperties*>(cur);
      dp->driverID = 1u;
      std::memset(dp->driverName, 0, sizeof(dp->driverName));
      std::memset(dp->driverInfo, 0, sizeof(dp->driverInfo));
      std::strncpy(dp->driverName, "FEX WebGPU", sizeof(dp->driverName) - 1);
      std::strncpy(dp->driverInfo, "Wafex Bridge", sizeof(dp->driverInfo) - 1);
      dp->conformanceVersion[0] = 1u;
      dp->conformanceVersion[1] = 2u;
      dp->conformanceVersion[2] = 0u;
      dp->conformanceVersion[3] = 0u;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES) {
      auto* idp = static_cast<VkPhysicalDeviceIDProperties*>(cur);
      std::memset(idp->deviceUUID, 0xFE, 16u);
      std::memset(idp->driverUUID, 0x86, 16u);
      std::memset(idp->deviceLUID, 0, 8u);
      idp->deviceNodeMask = 1u;
      idp->deviceLUIDValid = VK_FALSE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES) {
      auto* m3 = static_cast<VkPhysicalDeviceMaintenance3Properties*>(cur);
      m3->maxPerSetDescriptors = 1024u;
      m3->maxMemoryAllocationSize = 256ull * 1024ull * 1024ull;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES) {
      auto* sg = static_cast<VkPhysicalDeviceSubgroupProperties*>(cur);
      sg->subgroupSize = 32u;
      sg->supportedStages = 0x3Fu;
      sg->supportedOperations = 0x7Fu;
      sg->quadOperationsInAllStages = VK_FALSE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES) {
      auto* di = static_cast<VkPhysicalDeviceDescriptorIndexingProperties*>(cur);
      std::memset(di->fields, 0, sizeof(di->fields));
      di->fields[0] = 4096u; // maxUpdateAfterBindDescriptorsInAllPools
      di->fields[4] = 1024u; // maxPerStageDescriptorUpdateAfterBindSamplers
      di->fields[5] = 1024u; // maxPerStageDescriptorUpdateAfterBindUniformBuffers
      di->fields[6] = 1024u; // maxPerStageDescriptorUpdateAfterBindStorageBuffers
      di->fields[7] = 1024u; // maxPerStageDescriptorUpdateAfterBindSampledImages
      di->fields[8] = 1024u; // maxPerStageDescriptorUpdateAfterBindStorageImages
    } else if (hdr->sType ==
               VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT) {
      auto* tfp = static_cast<VkPhysicalDeviceTransformFeedbackPropertiesEXT*>(cur);
      void* saved_next = tfp->pNext;
      std::memset(tfp, 0, sizeof(*tfp));
      tfp->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT;
      tfp->pNext = saved_next;
      tfp->maxTransformFeedbackStreams = 4u;
      tfp->maxTransformFeedbackBuffers = 4u;
      tfp->maxTransformFeedbackBufferSize = 0x10000000ULL;
      tfp->maxTransformFeedbackStreamDataSize = 2048u;
      tfp->maxTransformFeedbackBufferDataSize = 512u;
      tfp->maxTransformFeedbackBufferDataStride = 2048u;
      tfp->transformFeedbackQueries = VK_TRUE;
      tfp->transformFeedbackStreamsLinesTriangles = VK_TRUE;
      tfp->transformFeedbackRasterizationStreamSelect = VK_TRUE;
      tfp->transformFeedbackDraw = VK_TRUE;
    } else if (hdr->sType ==
               VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES) {
      auto* dsr = static_cast<VkPhysicalDeviceDepthStencilResolveProperties*>(cur);
      dsr->supportedDepthResolveModes = 1u;
      dsr->supportedStencilResolveModes = 1u;
      dsr->independentResolveNone = VK_FALSE;
      dsr->independentResolve = VK_FALSE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES) {
      auto* m4p = static_cast<VkPhysicalDeviceMaintenance4Properties*>(cur);
      m4p->maxBufferSize = 256ull * 1024ull * 1024ull;
    }
    cur = hdr->pNext;
  }
}
} // namespace

void fex_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice physicalDevice,
                                      VkPhysicalDeviceFeatures2* pFeatures) {
  if (!pFeatures) {
    return;
  }
  fex_vkGetPhysicalDeviceFeatures(physicalDevice, &pFeatures->features);
  PopulateVulkanFeaturesPNext(pFeatures->pNext);
}

void fex_vkGetPhysicalDeviceProperties2(VkPhysicalDevice physicalDevice,
                                        VkPhysicalDeviceProperties2* pProperties) {
  if (!pProperties) {
    return;
  }
  fex_vkGetPhysicalDeviceProperties(physicalDevice, &pProperties->properties);
  PopulateVulkanPropertiesPNext(pProperties->pNext);
}

VkResult fex_vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice physicalDevice,
                                                  uint32_t queueFamilyIndex,
                                                  VkSurfaceKHR surface,
                                                  VkBool32* pSupported) {
  (void)physicalDevice;
  (void)queueFamilyIndex;
  (void)surface;
  if (!pSupported) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  *pSupported = VK_TRUE;
  return VK_SUCCESS;
}

VkResult fex_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice physicalDevice,
                                                       VkSurfaceKHR surface,
                                                       VkSurfaceCapabilitiesKHR* pSurfaceCapabilities) {
  (void)physicalDevice;
  (void)surface;
  if (!pSurfaceCapabilities) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  std::memset(pSurfaceCapabilities, 0, sizeof(*pSurfaceCapabilities));
  pSurfaceCapabilities->minImageCount = 2u;
  pSurfaceCapabilities->maxImageCount = 8u;
  pSurfaceCapabilities->currentExtent = {0xFFFFFFFFu, 0xFFFFFFFFu};
  pSurfaceCapabilities->minImageExtent = {1u, 1u};
  pSurfaceCapabilities->maxImageExtent = {4096u, 4096u};
  pSurfaceCapabilities->maxImageArrayLayers = 1u;
  pSurfaceCapabilities->supportedTransforms = 1u;
  pSurfaceCapabilities->currentTransform = 1u;
  pSurfaceCapabilities->supportedCompositeAlpha = 1u;
  pSurfaceCapabilities->supportedUsageFlags = 0x1Fu;
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> scaps_count{0};
    const uint32_t idx = scaps_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[128];
      const int n = std::snprintf(
          buf, sizeof(buf),
          "[fex-vk-host] vkGetPhysicalDeviceSurfaceCapabilitiesKHR #%u min=%u max=%u %ux%u\n",
          idx + 1u, pSurfaceCapabilities->minImageCount, pSurfaceCapabilities->maxImageCount,
          pSurfaceCapabilities->currentExtent.width, pSurfaceCapabilities->currentExtent.height);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  return VK_SUCCESS;
}

VkResult fex_vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physicalDevice,
                                                  VkSurfaceKHR surface,
                                                  uint32_t* pSurfaceFormatCount,
                                                  VkSurfaceFormatKHR* pSurfaceFormats) {
  (void)physicalDevice;
  (void)surface;
  if (!pSurfaceFormatCount) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  static constexpr VkSurfaceFormatKHR kFormats[3] = {
      {VK_FORMAT_B8G8R8A8_UNORM, 0u},
      {37u /* VK_FORMAT_R8G8B8A8_UNORM */, 0u},
      {VK_FORMAT_B8G8R8A8_SRGB, 0u},
  };
  constexpr uint32_t kCount = 3u;
  if (!pSurfaceFormats) {
    *pSurfaceFormatCount = kCount;
    return VK_SUCCESS;
  }
  const uint32_t n = std::min(*pSurfaceFormatCount, kCount);
  for (uint32_t i = 0; i < n; ++i) {
    pSurfaceFormats[i] = kFormats[i];
  }
  const bool incomplete = (*pSurfaceFormatCount < kCount);
  *pSurfaceFormatCount = n;
  return incomplete ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult fex_vkGetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice physicalDevice,
                                                       VkSurfaceKHR surface,
                                                       uint32_t* pPresentModeCount,
                                                       uint32_t* pPresentModes) {
  (void)physicalDevice;
  (void)surface;
  if (!pPresentModeCount) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  static constexpr uint32_t kModes[3] = {
      VK_PRESENT_MODE_FIFO_KHR,
      VK_PRESENT_MODE_IMMEDIATE_KHR,
      1u, // VK_PRESENT_MODE_MAILBOX_KHR
  };
  constexpr uint32_t kCount = 3u;
  if (!pPresentModes) {
    *pPresentModeCount = kCount;
    return VK_SUCCESS;
  }
  const uint32_t n = std::min(*pPresentModeCount, kCount);
  for (uint32_t i = 0; i < n; ++i) {
    pPresentModes[i] = kModes[i];
  }
  const bool incomplete = (*pPresentModeCount < kCount);
  *pPresentModeCount = n;
  return incomplete ? VK_INCOMPLETE : VK_SUCCESS;
}

static VkResult CreateSurfaceCommon(VkSurfaceKHR* pSurface) {
  if (!pSurface) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  static std::atomic<uint32_t> next_surface_id{1u};
  auto* surf = new VkSurfaceKHR_T();
  surf->id = next_surface_id.fetch_add(1u, std::memory_order_relaxed);
  *pSurface = surf;
  return VK_SUCCESS;
}

VkResult fex_vkCreateHeadlessSurfaceEXT(VkInstance instance,
                                        const VkHeadlessSurfaceCreateInfoEXT* pCreateInfo,
                                        const void* pAllocator, VkSurfaceKHR* pSurface) {
  (void)instance;
  (void)pCreateInfo;
  (void)pAllocator;
  return CreateSurfaceCommon(pSurface);
}

VkResult fex_vkCreateXcbSurfaceKHR(VkInstance instance,
                                   const VkXcbSurfaceCreateInfoKHR* pCreateInfo,
                                   const void* pAllocator, VkSurfaceKHR* pSurface) {
  (void)instance;
  (void)pCreateInfo;
  (void)pAllocator;
  return CreateSurfaceCommon(pSurface);
}

VkResult fex_vkCreateXlibSurfaceKHR(VkInstance instance,
                                    const VkXlibSurfaceCreateInfoKHR* pCreateInfo,
                                    const void* pAllocator, VkSurfaceKHR* pSurface) {
  (void)instance;
  (void)pAllocator;
  const VkResult rc = CreateSurfaceCommon(pSurface);
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> xlib_surf_count{0};
    const uint32_t idx = xlib_surf_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[160];
      const int n = std::snprintf(
          buf, sizeof(buf),
          "[fex-vk-host] vkCreateXlibSurfaceKHR #%u rc=%d id=%u dpy=%p win=0x%lx\n",
          idx + 1u, static_cast<int>(rc),
          (rc == VK_SUCCESS && pSurface && *pSurface) ? (*pSurface)->id : 0u,
          pCreateInfo ? pCreateInfo->dpy : nullptr,
          pCreateInfo ? static_cast<unsigned long>(pCreateInfo->window) : 0ul);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  return rc;
}

VkResult fex_vkCreateWaylandSurfaceKHR(VkInstance instance,
                                       const VkWaylandSurfaceCreateInfoKHR* pCreateInfo,
                                       const void* pAllocator, VkSurfaceKHR* pSurface) {
  (void)instance;
  (void)pCreateInfo;
  (void)pAllocator;
  return CreateSurfaceCommon(pSurface);
}

void fex_vkDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface, const void* pAllocator) {
  (void)instance;
  (void)pAllocator;
  delete surface;
}

VkResult fex_vkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain,
                                    uint32_t* pSwapchainImageCount, VkImage* pSwapchainImages) {
  if (!device || !swapchain || !pSwapchainImageCount) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  const uint32_t total = static_cast<uint32_t>(swapchain->images.size());
  if (!pSwapchainImages) {
    *pSwapchainImageCount = total;
    return VK_SUCCESS;
  }
  const uint32_t n = std::min(*pSwapchainImageCount, total);
  for (uint32_t i = 0; i < n; ++i) {
    pSwapchainImages[i] = swapchain->images[i];
  }
  const bool incomplete = (*pSwapchainImageCount < total);
  *pSwapchainImageCount = n;
  return incomplete ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult fex_vkCreateImage(VkDevice device, const VkImageCreateInfo* pCreateInfo,
                           const void* pAllocator, VkImage* pImage) {
  (void)pAllocator;
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> ci_count{0};
    const uint32_t idx = ci_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[128];
      const int n = std::snprintf(
          buf, sizeof(buf), "[fex-vk-host] vkCreateImage #%u entry %ux%u fmt=%u\n",
          idx + 1u, pCreateInfo ? pCreateInfo->extent.width : 0u,
          pCreateInfo ? pCreateInfo->extent.height : 0u, pCreateInfo ? pCreateInfo->format : 0u);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  if (!device || !pCreateInfo || !pImage) {
    if (HostVkDebugEnabled()) {
      char buf[128];
      const int n = std::snprintf(buf, sizeof(buf),
                                  "[fex-vk-host] vkCreateImage error dev=%p info=%p out=%p\n",
                                  static_cast<void*>(device), static_cast<const void*>(pCreateInfo),
                                  static_cast<const void*>(pImage));
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  std::lock_guard<std::recursive_mutex> lk(device->mu);
  auto* img = new VkImage_T();
  img->id = device->next_resource_id++;
  img->width = pCreateInfo->extent.width ? pCreateInfo->extent.width : 1u;
  img->height = pCreateInfo->extent.height ? pCreateInfo->extent.height : 1u;
  img->format = pCreateInfo->format;
  const uint32_t depth = pCreateInfo->extent.depth ? pCreateInfo->extent.depth : 1u;
  const uint32_t layers = pCreateInfo->arrayLayers ? pCreateInfo->arrayLayers : 1u;
  if (layers > 1u || depth > 1u || pCreateInfo->imageType != 1u ||
      (pCreateInfo->flags & 0x10u) != 0u) {
    FexGpuVkCmdCreateImageExt pkt{};
    pkt.image_id = img->id;
    pkt.device_id = device->id;
    pkt.width = img->width;
    pkt.height = img->height;
    pkt.depth_or_layers = (pCreateInfo->imageType == 2u) ? depth : layers;
    pkt.vk_format = img->format;
    pkt.usage = pCreateInfo->usage;
    pkt.mip_levels = pCreateInfo->mipLevels ? pCreateInfo->mipLevels : 1u;
    pkt.image_type = pCreateInfo->imageType;
    pkt.samples = pCreateInfo->samples ? pCreateInfo->samples : 1u;
    const uint16_t ext_flags = (pCreateInfo->flags & 0x10u) ? 1u : 0u;
    device->Enqueue(FEX_GPU_VK_CMD_CREATE_IMAGE_EXT, pkt, ext_flags);
  } else {
    FexGpuVkCmdCreateImage pkt{};
    pkt.image_id = img->id;
    pkt.device_id = device->id;
    pkt.width = img->width;
    pkt.height = img->height;
    pkt.format = img->format;
    pkt.usage = pCreateInfo->usage;
    const uint16_t img_flags = static_cast<uint16_t>(
        (pCreateInfo->mipLevels & 0xFFu) | ((pCreateInfo->samples & 0xFFu) << 8));
    device->Enqueue(FEX_GPU_VK_CMD_CREATE_IMAGE, pkt, img_flags);
  }
  device->images_by_id[img->id] = img;
  *pImage = img;
  return VK_SUCCESS;
}

void fex_vkDestroyImage(VkDevice device, VkImage image, const void* pAllocator) {
  (void)pAllocator;
  if (image && image->swapchain_owned) {
    // Swapchain images are owned and freed by fex_vkDestroySwapchainKHR.
    return;
  }
  auto detach_bound_memory = [image]() {
    if (image && image->bound_memory && image->bound_memory->bound_image == image) {
      image->bound_memory->bound_image = nullptr;
      image->bound_memory->bound_image_offset = 0u;
    }
  };
  if (device) {
    std::lock_guard<std::recursive_mutex> lk(device->mu);
    if (image) {
      if (image->gpu_written) {
        image->gpu_written = false;
        if (image->counted_gpu_written) {
          image->counted_gpu_written = false;
          device->DecrementGpuWrittenCount();
        }
      }
      device->images_by_id.erase(image->id);
      device->PruneReplayRecords(image->id, FEX_GPU_VK_CMD_CREATE_IMAGE,
                                 FEX_GPU_VK_CMD_CREATE_IMAGE_EXT);
      device->PruneReplayImageViews(image->id);
      if (image->readback_buffer_id != 0u) {
        device->PruneReplayRecords(image->readback_buffer_id, FEX_GPU_VK_CMD_CREATE_BUFFER);
        device->PruneBufferBindGroupReplay(image->readback_buffer_id);
        FexGpuVkCmdDestroyBuffer buffer_pkt{};
        buffer_pkt.buffer_id = image->readback_buffer_id;
        buffer_pkt.device_id = device->id;
        device->Enqueue(FEX_GPU_VK_CMD_DESTROY_BUFFER, buffer_pkt);
      }
      FexGpuVkCmdDestroyImage pkt{};
      pkt.image_id = image->id;
      pkt.device_id = device->id;
      device->Enqueue(FEX_GPU_VK_CMD_DESTROY_IMAGE, pkt);
      detach_bound_memory();
    }
  } else {
    detach_bound_memory();
  }
  delete image;
}

void fex_vkGetImageMemoryRequirements(VkDevice device, VkImage image,
                                      VkMemoryRequirements* pMemoryRequirements) {
  (void)device;
  if (!pMemoryRequirements) {
    return;
  }
  const VkDeviceSize raw = image
      ? static_cast<VkDeviceSize>(image->width) * static_cast<VkDeviceSize>(image->height) * 4ull
      : 4096ull;
  pMemoryRequirements->size = std::max<VkDeviceSize>(raw, 4096ull);
  pMemoryRequirements->alignment = 256ull;
  pMemoryRequirements->memoryTypeBits = 0x3u;
}

VkResult fex_vkBindImageMemory(VkDevice device, VkImage image, VkDeviceMemory memory,
                               VkDeviceSize memoryOffset) {
  if (!image || !memory || memoryOffset > memory->data.size()) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  std::unique_lock<std::recursive_mutex> lk;
  if (device) {
    lk = std::unique_lock<std::recursive_mutex>(device->mu);
  }
  if (image->bound_memory && image->bound_memory != memory && image->bound_memory->bound_image == image) {
    image->bound_memory->bound_image = nullptr;
    image->bound_memory->bound_image_offset = 0u;
  }
  image->bound_memory = memory;
  image->bound_offset = memoryOffset;
  memory->bound_image = image;
  memory->bound_image_offset = memoryOffset;
  return VK_SUCCESS;
}

VkResult fex_vkCreateImageView(VkDevice device, const VkImageViewCreateInfo* pCreateInfo,
                               const void* pAllocator, VkImageView* pView) {
  (void)pAllocator;
  if (!device || !pCreateInfo || !pView) {
    if (pView) {
      *pView = nullptr;
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* view = new VkImageView_T();
  view->id = device->next_resource_id++;
  view->image = pCreateInfo->image;
  view->format = pCreateInfo->format;
  view->aspect_mask = pCreateInfo->subresourceRange.aspectMask;
  const auto& sr = pCreateInfo->subresourceRange;
  const uint32_t level_count = (sr.levelCount == 0u || sr.levelCount == 0xFFFFFFFFu) ? 1u : sr.levelCount;
  const uint32_t layer_count = (sr.layerCount == 0u || sr.layerCount == 0xFFFFFFFFu) ? 1u : sr.layerCount;
  if (pCreateInfo->viewType != 1u || sr.baseMipLevel > 0u || level_count > 1u ||
      sr.baseArrayLayer > 0u || layer_count > 1u) {
    FexGpuVkCmdCreateImageViewExt pkt{};
    pkt.view_id = view->id;
    pkt.image_id = pCreateInfo->image ? pCreateInfo->image->id : 0u;
    pkt.vk_format = pCreateInfo->format;
    pkt.aspect_mask = sr.aspectMask;
    pkt.view_type = pCreateInfo->viewType;
    pkt.base_mip_level = sr.baseMipLevel;
    pkt.level_count = level_count;
    pkt.base_array_layer = sr.baseArrayLayer;
    pkt.layer_count = layer_count;
    device->Enqueue(FEX_GPU_VK_CMD_CREATE_IMAGE_VIEW_EXT, pkt);
  } else {
    FexGpuVkCmdCreateImageView pkt{};
    pkt.view_id = view->id;
    pkt.image_id = pCreateInfo->image ? pCreateInfo->image->id : 0u;
    pkt.format = pCreateInfo->format;
    pkt.aspect_mask = sr.aspectMask;
    device->Enqueue(FEX_GPU_VK_CMD_CREATE_IMAGE_VIEW, pkt);
  }
  *pView = view;
  return VK_SUCCESS;
}

void fex_vkDestroyImageView(VkDevice device, VkImageView imageView, const void* pAllocator) {
  (void)pAllocator;
  if (device && imageView) {
    std::lock_guard<std::recursive_mutex> lk(device->mu);
    device->PruneReplayRecords(imageView->id, FEX_GPU_VK_CMD_CREATE_IMAGE_VIEW,
                               FEX_GPU_VK_CMD_CREATE_IMAGE_VIEW_EXT);
    device->PruneImageViewBindGroupReplay(imageView->id);
    FexGpuVkCmdDestroyImageView pkt{};
    pkt.view_id = imageView->id;
    pkt.device_id = device->id;
    device->Enqueue(FEX_GPU_VK_CMD_DESTROY_IMAGE_VIEW, pkt);
  }
  delete imageView;
}

VkResult fex_vkCreateSampler(VkDevice device, const VkSamplerCreateInfo* pCreateInfo,
                             const void* pAllocator, VkSampler* pSampler) {
  (void)pAllocator;
  if (!device || !pCreateInfo || !pSampler) {
    if (pSampler) {
      *pSampler = nullptr;
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* smp = new VkSampler_T();
  smp->id = device->next_resource_id++;
  FexGpuVkCmdCreateSampler pkt{};
  pkt.sampler_id = smp->id;
  pkt.mag_filter = pCreateInfo->magFilter;
  pkt.min_filter = pCreateInfo->minFilter;
  pkt.mipmap_mode = pCreateInfo->mipmapMode;
  pkt.address_u = pCreateInfo->addressModeU;
  pkt.address_v = pCreateInfo->addressModeV;
  const uint16_t sampler_flags = pCreateInfo->unnormalizedCoordinates ? 1u : 0u;
  device->Enqueue(FEX_GPU_VK_CMD_CREATE_SAMPLER, pkt, sampler_flags);
  *pSampler = smp;
  return VK_SUCCESS;
}

void fex_vkDestroySampler(VkDevice device, VkSampler sampler, const void* pAllocator) {
  (void)pAllocator;
  if (device && sampler) {
    device->PruneReplayRecords(sampler->id, FEX_GPU_VK_CMD_CREATE_SAMPLER);
  }
  delete sampler;
}

void fex_vkGetBufferMemoryRequirements(VkDevice device, VkBuffer buffer,
                                       VkMemoryRequirements* pMemoryRequirements) {
  (void)device;
  if (!pMemoryRequirements) {
    return;
  }
  pMemoryRequirements->size = buffer ? std::max<VkDeviceSize>(buffer->size, 256ull) : 256ull;
  pMemoryRequirements->alignment = 256ull;
  pMemoryRequirements->memoryTypeBits = 0x3u;
}

void fex_vkCmdSetViewport(VkCommandBuffer commandBuffer, uint32_t firstViewport,
                          uint32_t viewportCount, const VkViewport* pViewports) {
  if (!commandBuffer || !commandBuffer->recording || firstViewport != 0u ||
      viewportCount == 0u || !pViewports) {
    return;
  }
  FexGpuVkCmdSetViewport pkt{};
  pkt.x = pViewports[0].x;
  pkt.y = pViewports[0].y;
  pkt.width = pViewports[0].width;
  pkt.height = pViewports[0].height;
  pkt.min_depth = pViewports[0].minDepth;
  pkt.max_depth = pViewports[0].maxDepth;
  commandBuffer->Record(FEX_GPU_VK_CMD_SET_VIEWPORT, pkt);
}

void fex_vkCmdSetScissor(VkCommandBuffer commandBuffer, uint32_t firstScissor,
                         uint32_t scissorCount, const VkRect2D* pScissors) {
  if (!commandBuffer || !commandBuffer->recording || firstScissor != 0u ||
      scissorCount == 0u || !pScissors) {
    return;
  }
  FexGpuVkCmdSetScissor pkt{};
  pkt.x = pScissors[0].offset[0];
  pkt.y = pScissors[0].offset[1];
  pkt.width = pScissors[0].extent.width;
  pkt.height = pScissors[0].extent.height;
  commandBuffer->Record(FEX_GPU_VK_CMD_SET_SCISSOR, pkt);
}

void fex_vkCmdPipelineBarrier(VkCommandBuffer commandBuffer, uint32_t srcStageMask,
                              uint32_t dstStageMask, uint32_t dependencyFlags,
                              uint32_t memoryBarrierCount, const void* pMemoryBarriers,
                              uint32_t bufferMemoryBarrierCount, const void* pBufferMemoryBarriers,
                              uint32_t imageMemoryBarrierCount,
                              const VkImageMemoryBarrier* pImageMemoryBarriers) {
  (void)commandBuffer;
  (void)srcStageMask;
  (void)dstStageMask;
  (void)dependencyFlags;
  (void)memoryBarrierCount;
  (void)pMemoryBarriers;
  (void)bufferMemoryBarrierCount;
  (void)pBufferMemoryBarriers;
  (void)imageMemoryBarrierCount;
  (void)pImageMemoryBarriers;
}

namespace {
void ComputeFormatCopyLayout(uint32_t vk_format, uint32_t row_texels, uint32_t slice_rows,
                             uint32_t& out_bpr, uint32_t& out_slice_bytes, bool& out_compressed) {
  out_compressed = false;
  switch (vk_format) {
    case 9u:         // R8_UNORM
    case 10u:        // R8_SNORM
    case 13u:        // R8_UINT
    case 14u:        // R8_SINT
    case 1000470001u: // A8_UNORM_KHR
      out_bpr = row_texels * 1u;
      out_slice_bytes = out_bpr * slice_rows;
      return;
    case 2u:         // R4G4B4A4_UNORM_PACK16
    case 3u:         // B4G4R4A4_UNORM_PACK16
    case 4u:         // R5G6B5_UNORM_PACK16
    case 5u:         // B5G6R5_UNORM_PACK16
    case 6u:         // R5G5B5A1_UNORM_PACK16
    case 7u:         // B5G5R5A1_UNORM_PACK16
    case 8u:         // A1R5G5B5_UNORM_PACK16
    case 16u:        // R8G8_UNORM
    case 17u:        // R8G8_SNORM
    case 20u:        // R8G8_UINT
    case 21u:        // R8G8_SINT
    case 74u:        // R16_UINT
    case 75u:        // R16_SINT
    case 76u:        // R16_SFLOAT
    case 124u:       // D16_UNORM
    case 1000340000u: // A4R4G4B4_UNORM_PACK16
    case 1000340001u: // A4B4G4R4_UNORM_PACK16
    case 1000470000u: // A1B5G5R5_UNORM_PACK16_KHR
      out_bpr = row_texels * 2u;
      out_slice_bytes = out_bpr * slice_rows;
      return;
    case 95u:        // R16G16B16A16_UINT
    case 96u:        // R16G16B16A16_SINT
    case 97u:        // R16G16B16A16_SFLOAT
    case 101u:       // R32G32_UINT
    case 102u:       // R32G32_SINT
    case 103u:       // R32G32_SFLOAT
    case 130u:       // D32_SFLOAT_S8_UINT
      out_bpr = row_texels * 8u;
      out_slice_bytes = out_bpr * slice_rows;
      return;
    case 107u:       // R32G32B32A32_UINT
    case 108u:       // R32G32B32A32_SINT
    case 109u:       // R32G32B32A32_SFLOAT
      out_bpr = row_texels * 16u;
      out_slice_bytes = out_bpr * slice_rows;
      return;
    case 131u: // BC1_RGB_UNORM
    case 132u: // BC1_RGB_SRGB
    case 133u: // BC1_RGBA_UNORM
    case 134u: // BC1_RGBA_SRGB
    case 139u: // BC4_UNORM
    case 140u: // BC4_SNORM
      out_compressed = true;
      out_bpr = ((row_texels + 3u) / 4u) * 8u;
      out_slice_bytes = out_bpr * std::max<uint32_t>(1u, (slice_rows + 3u) / 4u);
      return;
    case 135u: // BC2_UNORM
    case 136u: // BC2_SRGB
    case 137u: // BC3_UNORM
    case 138u: // BC3_SRGB
    case 141u: // BC5_UNORM
    case 142u: // BC5_SNORM
    case 143u: // BC6H_UFLOAT
    case 144u: // BC6H_SFLOAT
    case 145u: // BC7_UNORM
    case 146u: // BC7_SRGB
      out_compressed = true;
      out_bpr = ((row_texels + 3u) / 4u) * 16u;
      out_slice_bytes = out_bpr * std::max<uint32_t>(1u, (slice_rows + 3u) / 4u);
      return;
    default:
      out_bpr = row_texels * 4u;
      out_slice_bytes = out_bpr * slice_rows;
      return;
  }
}
} // namespace

void fex_vkCmdCopyBufferToImage(VkCommandBuffer commandBuffer, VkBuffer srcBuffer,
                                VkImage dstImage, uint32_t dstImageLayout,
                                uint32_t regionCount, const VkBufferImageCopy* pRegions) {
  (void)dstImageLayout;
  if (!commandBuffer || !commandBuffer->recording || !srcBuffer || !dstImage ||
      regionCount == 0u || !pRegions) {
    return;
  }
  const uint32_t vk_format = dstImage->format;
  for (uint32_t i = 0; i < regionCount; ++i) {
    const auto& r = pRegions[i];
    if (r.imageExtent.width == 0u || r.imageExtent.height == 0u ||
        r.bufferOffset > std::numeric_limits<uint32_t>::max()) {
      continue;
    }
    const uint32_t row_texels = r.bufferRowLength ? r.bufferRowLength : r.imageExtent.width;
    const uint32_t slice_rows = r.bufferImageHeight ? r.bufferImageHeight : r.imageExtent.height;
    uint32_t bpr = 0u;
    uint32_t slice_bytes = 0u;
    bool compressed = false;
    ComputeFormatCopyLayout(vk_format, row_texels, slice_rows, bpr, slice_bytes, compressed);
    const uint32_t layers = std::max<uint32_t>(1u, r.imageSubresource.layerCount);
    const uint16_t flags = compressed ? FEX_GPU_VK_COPY_FLAG_BLOCK_COMPRESSED : 0u;
    for (uint32_t l = 0; l < layers; ++l) {
      const uint64_t layer_byte_offset = static_cast<uint64_t>(l) * static_cast<uint64_t>(slice_bytes);
      if (layer_byte_offset > std::numeric_limits<uint32_t>::max() - r.bufferOffset ||
          l > std::numeric_limits<uint32_t>::max() - r.imageSubresource.baseArrayLayer) {
        break;
      }
      FexGpuVkCmdCopyBufferToImage pkt{};
      pkt.src_buffer_id = srcBuffer->id;
      pkt.dst_image_id = dstImage->id;
      pkt.src_offset = static_cast<uint32_t>(r.bufferOffset + layer_byte_offset);
      pkt.bytes_per_row = bpr;
      pkt.width = r.imageExtent.width;
      pkt.height = r.imageExtent.height;
      pkt.mip_level = r.imageSubresource.mipLevel;
      pkt.array_layer = r.imageSubresource.baseArrayLayer + l;
      commandBuffer->Record(FEX_GPU_VK_CMD_COPY_BUFFER_TO_IMAGE, pkt, flags);
    }
  }
}

VkResult fex_vkWaitForFences(VkDevice device, uint32_t fenceCount, const VkFence* pFences,
                             VkBool32 waitAll, uint64_t timeout) {
  if (fenceCount > 0u && !pFences) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (fenceCount == 0u) {
    return VK_SUCCESS;
  }
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> wf_entry_count{0};
    const uint32_t idx = wf_entry_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[128];
      const int n = std::snprintf(
          buf, sizeof(buf), "[fex-vk-host] vkWaitForFences #%u entry count=%u waitAll=%u\n",
          idx + 1u, fenceCount, waitAll);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  auto log_wait = [&](VkResult res) {
    if (HostVkDebugEnabled()) {
      static std::atomic<uint32_t> wf_count{0};
      const uint32_t idx = wf_count.fetch_add(1u, std::memory_order_relaxed);
      if (idx < 4u) {
        char buf[128];
        const int n = std::snprintf(
            buf, sizeof(buf),
            "[fex-vk-host] vkWaitForFences #%u count=%u waitAll=%u timeout=%llu rc=%d\n",
            idx + 1u, fenceCount, waitAll, static_cast<unsigned long long>(timeout),
            static_cast<int>(res));
        WriteHostVkDebug(buf, n, sizeof(buf));
      }
    }
    return res;
  };

  VkDevice_T* wait_dev = device;
  bool has_valid_fence = false;
  bool all_signaled = true;
  bool any_signaled = false;
  for (uint32_t i = 0; i < fenceCount; ++i) {
    VkFence f = pFences[i];
    if (!f) {
      continue;
    }
    has_valid_fence = true;
    if (!wait_dev) {
      wait_dev = f->dev;
    }
    if (f->signaled.load(std::memory_order_acquire)) {
      any_signaled = true;
    } else {
      all_signaled = false;
    }
  }
  if (!has_valid_fence || (!waitAll && any_signaled) || (waitAll && all_signaled)) {
    if (wait_dev) {
      SyncDeviceCoherentReadbacks(wait_dev);
    }
    return log_wait(VK_SUCCESS);
  }
  if (timeout == 0ull) {
    return log_wait(VK_TIMEOUT);
  }
  if (!wait_dev) {
    return log_wait(VK_TIMEOUT);
  }

  auto fences_satisfied = [&]() -> bool {
    if (wait_dev->destroying.load(std::memory_order_acquire)) {
      return true;
    }
    bool all_ok = true;
    for (uint32_t i = 0; i < fenceCount; ++i) {
      VkFence f = pFences[i];
      if (!f) {
        continue;
      }
      if (f->signaled.load(std::memory_order_acquire)) {
        if (!waitAll) {
          return true;
        }
      } else {
        all_ok = false;
      }
    }
    return waitAll && all_ok;
  };

  std::unique_lock<std::mutex> lk(wait_dev->fence_wait_mu);
  if (wait_dev->destroying.load(std::memory_order_acquire)) {
    return log_wait(-4 /* VK_ERROR_DEVICE_LOST */);
  }
  wait_dev->active_fence_waiters.fetch_add(1u, std::memory_order_acq_rel);
  bool ok = true;
  if (timeout > 1000000000000000ull) {
    wait_dev->fence_wait_cv.wait(lk, fences_satisfied);
  } else {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(timeout);
    ok = wait_dev->fence_wait_cv.wait_until(lk, deadline, fences_satisfied);
  }
  const bool aborted_for_destroy = wait_dev->destroying.load(std::memory_order_acquire);
  if (wait_dev->active_fence_waiters.fetch_sub(1u, std::memory_order_acq_rel) == 1u &&
      aborted_for_destroy) {
    wait_dev->fence_wait_cv.notify_all();
  }
  if (aborted_for_destroy) {
    return log_wait(-4 /* VK_ERROR_DEVICE_LOST */);
  }
  if (ok) {
    SyncDeviceCoherentReadbacks(wait_dev);
  }
  return log_wait(ok ? VK_SUCCESS : VK_TIMEOUT);
}

VkResult fex_vkResetFences(VkDevice device, uint32_t fenceCount, const VkFence* pFences) {
  if (!device || (fenceCount > 0u && !pFences)) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  for (uint32_t i = 0; i < fenceCount; ++i) {
    if (pFences[i]) {
      pFences[i]->signaled.store(false, std::memory_order_release);
    }
  }
  return VK_SUCCESS;
}

VkResult fex_vkCreateFence(VkDevice device, const VkFenceCreateInfo* pCreateInfo,
                           const void* pAllocator, VkFence* pFence) {
  (void)pAllocator;
  if (!device || !pFence) {
    if (pFence) {
      *pFence = nullptr;
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* f = new VkFence_T();
  f->id = device->next_resource_id++;
  f->dev = device;
  if (pCreateInfo && (pCreateInfo->flags & 1u) != 0u) {
    f->signaled.store(true, std::memory_order_relaxed);
  }
  *pFence = f;
  return VK_SUCCESS;
}

void fex_vkDestroyFence(VkDevice device, VkFence fence, const void* pAllocator) {
  (void)device;
  (void)pAllocator;
  delete fence;
}

VkResult fex_vkCreateSemaphore(VkDevice device, const VkSemaphoreCreateInfo* pCreateInfo,
                               const void* pAllocator, VkSemaphore* pSemaphore) {
  (void)pAllocator;
  if (!device || !pSemaphore) {
    if (pSemaphore) {
      *pSemaphore = nullptr;
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* s = new VkSemaphore_T();
  s->id = device->next_resource_id++;
  if (pCreateInfo) {
    struct BaseHdr {
      uint32_t sType;
      const void* pNext;
    };
    const void* cur = pCreateInfo->pNext;
    while (cur) {
      const auto* hdr = static_cast<const BaseHdr*>(cur);
      if (hdr->sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO) {
        const auto* ti = static_cast<const VkSemaphoreTypeCreateInfo*>(cur);
        s->type = ti->semaphoreType;
        s->value.store(ti->initialValue, std::memory_order_relaxed);
        break;
      }
      cur = hdr->pNext;
    }
  }
  *pSemaphore = s;
  return VK_SUCCESS;
}

void fex_vkDestroySemaphore(VkDevice device, VkSemaphore semaphore, const void* pAllocator) {
  (void)device;
  (void)pAllocator;
  delete semaphore;
}

VkResult fex_vkGetSemaphoreCounterValue(VkDevice device, VkSemaphore semaphore, uint64_t* pValue) {
  if (!device || !semaphore || !pValue) {
    if (pValue) {
      *pValue = 0ull;
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  *pValue = semaphore->value.load(std::memory_order_acquire);
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> sem_val_count{0};
    const uint32_t idx = sem_val_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[128];
      const int n = std::snprintf(
          buf, sizeof(buf),
          "[fex-vk-host] vkGetSemaphoreCounterValue #%u sem=%u val=%llu\n",
          idx + 1u, semaphore->id, static_cast<unsigned long long>(*pValue));
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  return VK_SUCCESS;
}

VkResult fex_vkSignalSemaphore(VkDevice device, const VkSemaphoreSignalInfo* pSignalInfo) {
  if (!device || !pSignalInfo || !pSignalInfo->semaphore) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkSemaphore sem = pSignalInfo->semaphore;
  {
    std::lock_guard<std::mutex> lk(sem->mu);
    const uint64_t cur = sem->value.load(std::memory_order_relaxed);
    if (pSignalInfo->value > cur) {
      sem->value.store(pSignalInfo->value, std::memory_order_release);
    }
  }
  sem->cv.notify_all();
  return VK_SUCCESS;
}

VkResult fex_vkWaitSemaphores(VkDevice device, const VkSemaphoreWaitInfo* pWaitInfo,
                              uint64_t timeout) {
  if (!pWaitInfo) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (pWaitInfo->semaphoreCount == 0u) {
    return VK_SUCCESS;
  }
  if (!pWaitInfo->pSemaphores || !pWaitInfo->pValues) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (device && device->destroying.load(std::memory_order_acquire)) {
    return -4 /* VK_ERROR_DEVICE_LOST */;
  }
  struct ActiveWaiterGuard {
    VkDevice dev;
    explicit ActiveWaiterGuard(VkDevice d) : dev(d) {
      if (dev) {
        dev->active_fence_waiters.fetch_add(1u, std::memory_order_acq_rel);
      }
    }
    ~ActiveWaiterGuard() {
      if (dev && dev->active_fence_waiters.fetch_sub(1u, std::memory_order_acq_rel) == 1u &&
          dev->destroying.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(dev->fence_wait_mu);
        dev->fence_wait_cv.notify_all();
      }
    }
  } waiter_guard(device);
  if (device && device->destroying.load(std::memory_order_acquire)) {
    return -4 /* VK_ERROR_DEVICE_LOST */;
  }
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> ws_entry_count{0};
    const uint32_t idx = ws_entry_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[128];
      const int n = std::snprintf(
          buf, sizeof(buf), "[fex-vk-host] vkWaitSemaphores #%u entry count=%u flags=0x%x\n",
          idx + 1u, pWaitInfo->semaphoreCount, pWaitInfo->flags);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  const bool wait_any = (pWaitInfo->flags & 1u) != 0u;
  const bool infinite = (timeout > 1000000000000000ull);
  const auto deadline = infinite
                            ? std::chrono::steady_clock::time_point::max()
                            : std::chrono::steady_clock::now() + std::chrono::nanoseconds(timeout);
  auto log_wait_sem = [&](VkResult res) {
    if (HostVkDebugEnabled()) {
      static std::atomic<uint32_t> ws_count{0};
      const uint32_t idx = ws_count.fetch_add(1u, std::memory_order_relaxed);
      if (idx < 4u) {
        VkSemaphore s0 = pWaitInfo->pSemaphores[0];
        const uint64_t cur0 = s0 ? s0->value.load(std::memory_order_relaxed) : 0ull;
        char buf[160];
        const int n = std::snprintf(
            buf, sizeof(buf),
            "[fex-vk-host] vkWaitSemaphores #%u count=%u flags=0x%x target=%llu cur=%llu rc=%d\n",
            idx + 1u, pWaitInfo->semaphoreCount, pWaitInfo->flags,
            static_cast<unsigned long long>(pWaitInfo->pValues[0]),
            static_cast<unsigned long long>(cur0), static_cast<int>(res));
        WriteHostVkDebug(buf, n, sizeof(buf));
      }
    }
    return res;
  };
  if (wait_any) {
    for (;;) {
      if (device && device->destroying.load(std::memory_order_acquire)) {
        return log_wait_sem(-4 /* VK_ERROR_DEVICE_LOST */);
      }
      for (uint32_t i = 0; i < pWaitInfo->semaphoreCount; ++i) {
        VkSemaphore sem = pWaitInfo->pSemaphores[i];
        if (!sem || sem->value.load(std::memory_order_acquire) >= pWaitInfo->pValues[i]) {
          return log_wait_sem(VK_SUCCESS);
        }
      }
      if (timeout == 0ull || (!infinite && std::chrono::steady_clock::now() >= deadline)) {
        return log_wait_sem(VK_TIMEOUT);
      }
      VkSemaphore sem0 = pWaitInfo->pSemaphores[0];
      const uint64_t target0 = pWaitInfo->pValues[0];
      const auto slice_end =
          std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(5));
      std::unique_lock<std::mutex> lk(sem0->mu);
      (void)sem0->cv.wait_until(lk, slice_end,
                                [&] { return sem0->value.load(std::memory_order_acquire) >= target0; });
    }
  }
  for (uint32_t i = 0; i < pWaitInfo->semaphoreCount; ++i) {
    VkSemaphore sem = pWaitInfo->pSemaphores[i];
    if (!sem) {
      continue;
    }
    const uint64_t target = pWaitInfo->pValues[i];
    for (;;) {
      if (device && device->destroying.load(std::memory_order_acquire)) {
        return log_wait_sem(-4 /* VK_ERROR_DEVICE_LOST */);
      }
      if (sem->value.load(std::memory_order_acquire) >= target) {
        break;
      }
      if (timeout == 0ull || (!infinite && std::chrono::steady_clock::now() >= deadline)) {
        return log_wait_sem(VK_TIMEOUT);
      }
      const auto slice_end =
          std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(5));
      std::unique_lock<std::mutex> lk(sem->mu);
      (void)sem->cv.wait_until(lk, slice_end,
                                [&] { return sem->value.load(std::memory_order_acquire) >= target; });
    }
  }
  return log_wait_sem(VK_SUCCESS);
}

VkResult fex_vkCreateRenderPass(VkDevice device, const VkRenderPassCreateInfo* pCreateInfo,
                                const void* pAllocator, VkRenderPass* pRenderPass) {
  (void)pAllocator;
  if (!device || !pRenderPass) {
    if (HostVkDebugEnabled()) {
      char buf[128];
      const int n = std::snprintf(buf, sizeof(buf),
                                  "[fex-vk-host] vkCreateRenderPass error dev=%p out=%p\n",
                                  static_cast<void*>(device), static_cast<const void*>(pRenderPass));
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* rp = new VkRenderPass_T();
  rp->id = device->next_resource_id++;
  if (pCreateInfo && pCreateInfo->attachmentCount > 0 && pCreateInfo->pAttachments) {
    const auto* atts = static_cast<const VkAttachmentDescription*>(pCreateInfo->pAttachments);
    if (atts[0].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) {
      rp->load_color = true;
    }
  }
  *pRenderPass = rp;
  return VK_SUCCESS;
}

void fex_vkDestroyRenderPass(VkDevice device, VkRenderPass renderPass, const void* pAllocator) {
  (void)device;
  (void)pAllocator;
  delete renderPass;
}

VkResult fex_vkCreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo* pCreateInfo,
                                 const void* pAllocator, VkFramebuffer* pFramebuffer) {
  (void)pAllocator;
  if (!device || !pFramebuffer) {
    if (HostVkDebugEnabled()) {
      char buf[128];
      const int n = std::snprintf(buf, sizeof(buf),
                                  "[fex-vk-host] vkCreateFramebuffer error dev=%p out=%p\n",
                                  static_cast<void*>(device),
                                  static_cast<const void*>(pFramebuffer));
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* fb = new VkFramebuffer_T();
  fb->id = device->next_resource_id++;
  if (pCreateInfo && pCreateInfo->attachmentCount > 0 && pCreateInfo->pAttachments) {
    for (uint32_t i = 0; i < pCreateInfo->attachmentCount; ++i) {
      const auto* att = pCreateInfo->pAttachments[i];
      if (!att) {
        continue;
      }
      const uint32_t img_id = att->image ? att->image->id : 0u;
      const uint32_t fmt = att->format ? att->format : (att->image ? att->image->format : 0u);
      const bool is_depth = (att->aspect_mask & 0x6u) != 0u || (fmt >= 124u && fmt <= 130u);
      if (is_depth) {
        if (fb->depth_image_id == 0u) {
          fb->depth_image_id = img_id;
        }
      } else if (fb->color_count < 4u) {
        fb->color_image_ids[fb->color_count++] = img_id;
      }
    }
    fb->color_image_id = (fb->color_count > 0u) ? fb->color_image_ids[0] : 0u;
  }
  *pFramebuffer = fb;
  return VK_SUCCESS;
}

void fex_vkDestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer, const void* pAllocator) {
  (void)device;
  (void)pAllocator;
  delete framebuffer;
}

VkResult fex_vkCreatePipelineCache(VkDevice device, const VkPipelineCacheCreateInfo* pCreateInfo,
                                   const void* pAllocator, VkPipelineCache* pPipelineCache) {
  (void)pCreateInfo;
  (void)pAllocator;
  if (!device || !pPipelineCache) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* pc = new VkPipelineCache_T();
  pc->id = device->next_resource_id++;
  *pPipelineCache = pc;
  return VK_SUCCESS;
}

void fex_vkDestroyPipelineCache(VkDevice device, VkPipelineCache pipelineCache,
                                const void* pAllocator) {
  (void)device;
  (void)pAllocator;
  delete pipelineCache;
}

void fex_vkDestroyPipeline(VkDevice device, VkPipeline pipeline, const void* pAllocator) {
  (void)pAllocator;
  if (device && pipeline) {
    device->PruneReplayRecords(pipeline->id, FEX_GPU_VK_CMD_CREATE_GRAPHICS_PIPELINE,
                               FEX_GPU_VK_CMD_CREATE_COMPUTE_PIPELINE,
                               FEX_GPU_VK_CMD_SET_VERTEX_LAYOUT);
  }
  delete pipeline;
}

void fex_vkDestroyPipelineLayout(VkDevice device, VkPipelineLayout pipelineLayout,
                                 const void* pAllocator) {
  (void)device;
  (void)pAllocator;
  delete pipelineLayout;
}

void fex_vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const void* pAllocator) {
  (void)device;
  (void)pAllocator;
  if (swapchain) {
    for (VkImage img : swapchain->images) {
      delete img;
    }
    delete swapchain;
  }
}

void fex_vkDestroyBuffer(VkDevice device, VkBuffer buffer, const void* pAllocator) {
  (void)pAllocator;
  std::unique_lock<std::recursive_mutex> lk;
  if (device && buffer) {
    lk = std::unique_lock<std::recursive_mutex>(device->mu);
    ClearBufferGpuWritten(device, buffer);
    device->buffers_by_id.erase(buffer->id);
    device->PruneReplayRecords(buffer->id, FEX_GPU_VK_CMD_CREATE_BUFFER);
    device->PruneBufferBindGroupReplay(buffer->id);
    FexGpuVkCmdDestroyBuffer pkt{};
    pkt.buffer_id = buffer->id;
    pkt.device_id = device->id;
    device->Enqueue(FEX_GPU_VK_CMD_DESTROY_BUFFER, pkt);
  }
  if (buffer && buffer->bound_memory) {
    auto* mem = buffer->bound_memory;
    auto& list = mem->bound_buffers;
    list.erase(std::remove_if(list.begin(), list.end(),
                              [buffer](const VkDeviceMemory_T::BoundBuffer& b) {
                                return b.buffer == buffer;
                              }),
               list.end());
    if (mem->bound_buffer == buffer) {
      mem->bound_buffer = list.empty() ? nullptr : list.front().buffer;
      mem->bound_offset = list.empty() ? 0u : list.front().offset;
    }
  }
  if (lk.owns_lock()) {
    lk.unlock();
  }
  delete buffer;
}

void fex_vkDestroyCommandPool(VkDevice device, VkCommandPool commandPool, const void* pAllocator) {
  (void)device;
  (void)pAllocator;
  delete commandPool;
}

void fex_vkFreeMemory(VkDevice device, VkDeviceMemory memory, const void* pAllocator) {
  (void)pAllocator;
  std::unique_lock<std::recursive_mutex> lk;
  if (device && memory) {
    lk = std::unique_lock<std::recursive_mutex>(device->mu);
    auto& mm = device->mapped_memories;
    mm.erase(std::remove(mm.begin(), mm.end(), memory), mm.end());
    auto& psr = device->pending_guest_sync_ranges;
    psr.erase(std::remove_if(psr.begin(), psr.end(),
                             [memory](const FexVkReadbackSyncRange& r) { return r.memory == memory; }),
              psr.end());
  }
  if (memory) {
    for (const auto& binding : memory->bound_buffers) {
      if (binding.buffer && binding.buffer->bound_memory == memory) {
        binding.buffer->bound_memory = nullptr;
      }
    }
    if (memory->bound_image && memory->bound_image->bound_memory == memory) {
      memory->bound_image->bound_memory = nullptr;
      memory->bound_image->bound_offset = 0u;
    }
  }
  delete memory;
}

void fex_vkFreeCommandBuffers(VkDevice device, VkCommandPool commandPool,
                              uint32_t commandBufferCount, const VkCommandBuffer* pCommandBuffers) {
  (void)device;
  (void)commandPool;
  if (!pCommandBuffers) {
    return;
  }
  for (uint32_t i = 0; i < commandBufferCount; ++i) {
    delete pCommandBuffers[i];
  }
}

VkResult fex_vkResetCommandBuffer(VkCommandBuffer commandBuffer, VkFlags flags) {
  (void)flags;
  if (!commandBuffer) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  commandBuffer->recorded.clear();
  commandBuffer->deferred_staging.clear();
  commandBuffer->recorded_buffer_writes.clear();
  commandBuffer->recorded_image_writes.clear();
  commandBuffer->recording = false;
  return VK_SUCCESS;
}

VkResult fex_vkResetCommandPool(VkDevice device, VkCommandPool commandPool, VkFlags flags) {
  (void)device;
  (void)commandPool;
  (void)flags;
  return VK_SUCCESS;
}

void fex_vkGetImageSubresourceLayout(VkDevice device, VkImage image,
                                     const VkImageSubresource* pSubresource,
                                     VkSubresourceLayout* pLayout) {
  (void)device;
  (void)pSubresource;
  if (!pLayout) {
    return;
  }
  const uint32_t w = image ? image->width : 1u;
  const uint32_t h = image ? image->height : 1u;
  const VkDeviceSize row_pitch = static_cast<VkDeviceSize>(w) * 4ull;
  const VkDeviceSize total = row_pitch * static_cast<VkDeviceSize>(h);
  pLayout->offset = 0ull;
  pLayout->size = total;
  pLayout->rowPitch = row_pitch;
  pLayout->arrayPitch = total;
  pLayout->depthPitch = total;
}

void fex_vkGetPhysicalDeviceFormatProperties(VkPhysicalDevice physicalDevice, uint32_t format,
                                             VkFormatProperties* pFormatProperties) {
  (void)physicalDevice;
  if (!pFormatProperties) {
    return;
  }
  switch (format) {
    case 9u:   // R8_UNORM
    case 10u:  // R8_SNORM
    case 13u:  // R8_UINT
    case 14u:  // R8_SINT
    case 16u:  // R8G8_UNORM
    case 17u:  // R8G8_SNORM
    case 20u:  // R8G8_UINT
    case 21u:  // R8G8_SINT
    case 37u:  // R8G8B8A8_UNORM
    case 38u:  // R8G8B8A8_SNORM
    case 41u:  // R8G8B8A8_UINT
    case 42u:  // R8G8B8A8_SINT
    case 43u:  // R8G8B8A8_SRGB
    case 44u:  // B8G8R8A8_UNORM
    case 50u:  // B8G8R8A8_SRGB
    case 64u:  // A2B10G10R10_UNORM_PACK32
    case 68u:  // A2B10G10R10_UINT_PACK32
    case 74u:  // R16_UINT
    case 75u:  // R16_SINT
    case 76u:  // R16_SFLOAT
    case 81u:  // R16G16_UINT
    case 82u:  // R16G16_SINT
    case 83u:  // R16G16_SFLOAT
    case 95u:  // R16G16B16A16_UINT
    case 96u:  // R16G16B16A16_SINT
    case 97u:  // R16G16B16A16_SFLOAT
    case 98u:  // R32_UINT
    case 99u:  // R32_SINT
    case 100u: // R32_SFLOAT
    case 101u: // R32G32_UINT
    case 102u: // R32G32_SINT
    case 103u: // R32G32_SFLOAT
    case 107u: // R32G32B32A32_UINT
    case 108u: // R32G32B32A32_SINT
    case 109u: // R32G32B32A32_SFLOAT
    case 122u: // B10G11R11_UFLOAT_PACK32
    case 123u: // E5B9G9R9_UFLOAT_PACK32
      pFormatProperties->linearTilingFeatures = 0xDD87u;
      pFormatProperties->optimalTilingFeatures = 0xDD87u;
      pFormatProperties->bufferFeatures = 0x7Fu;
      break;
    case 58u:  // A2R10G10B10_UNORM_PACK32 (vertex attribute only)
    case 77u:  // R16G16_UNORM (vertex attribute only)
    case 78u:  // R16G16_SNORM (vertex attribute only)
    case 91u:  // R16G16B16A16_UNORM (vertex attribute only)
    case 92u:  // R16G16B16A16_SNORM (vertex attribute only)
    case 104u: // R32G32B32_UINT (vertex attribute only)
    case 105u: // R32G32B32_SINT (vertex attribute only)
    case 106u: // R32G32B32_SFLOAT (vertex attribute only)
      pFormatProperties->linearTilingFeatures = 0u;
      pFormatProperties->optimalTilingFeatures = 0u;
      pFormatProperties->bufferFeatures = 0x7Fu;
      break;
    case 124u: // D16_UNORM
    case 125u: // X8_D24_UNORM_PACK32
    case 126u: // D32_SFLOAT
    case 127u: // S8_UINT
    case 129u: // D24_UNORM_S8_UINT
    case 130u: // D32_SFLOAT_S8_UINT
      pFormatProperties->linearTilingFeatures = 0u;
      pFormatProperties->optimalTilingFeatures = 0xDE01u;
      pFormatProperties->bufferFeatures = 0u;
      break;
    case 131u: // BC1_RGB_UNORM
    case 132u: // BC1_RGB_SRGB
    case 133u: // BC1_RGBA_UNORM
    case 134u: // BC1_RGBA_SRGB
    case 135u: // BC2_UNORM
    case 136u: // BC2_SRGB
    case 137u: // BC3_UNORM
    case 138u: // BC3_SRGB
    case 139u: // BC4_UNORM
    case 140u: // BC4_SNORM
    case 141u: // BC5_UNORM
    case 142u: // BC5_SNORM
    case 143u: // BC6H_UFLOAT
    case 144u: // BC6H_SFLOAT
    case 145u: // BC7_UNORM
    case 146u: // BC7_SRGB
      pFormatProperties->linearTilingFeatures = 0u;
      pFormatProperties->optimalTilingFeatures = 0xD001u;
      pFormatProperties->bufferFeatures = 0u;
      break;
    case 2u:          // R4G4B4A4_UNORM_PACK16 (emulated via rgba8unorm)
    case 3u:          // B4G4R4A4_UNORM_PACK16 (emulated via rgba8unorm)
    case 4u:          // R5G6B5_UNORM_PACK16 (emulated via rgba8unorm)
    case 5u:          // B5G6R5_UNORM_PACK16 (emulated via rgba8unorm)
    case 6u:          // R5G5B5A1_UNORM_PACK16 (emulated via rgba8unorm)
    case 7u:          // B5G5R5A1_UNORM_PACK16 (emulated via rgba8unorm)
    case 8u:          // A1R5G5B5_UNORM_PACK16 (emulated via rgba8unorm)
    case 1000340000u: // A4R4G4B4_UNORM_PACK16 (emulated via rgba8unorm)
    case 1000340001u: // A4B4G4R4_UNORM_PACK16 (emulated via rgba8unorm)
    case 1000470000u: // A1B5G5R5_UNORM_PACK16_KHR (emulated via rgba8unorm)
    case 1000470001u: // A8_UNORM_KHR (emulated via rgba8unorm)
      pFormatProperties->linearTilingFeatures = 0xDD87u;
      pFormatProperties->optimalTilingFeatures = 0xDD87u;
      pFormatProperties->bufferFeatures = 0u;
      break;
    default:
      // Reject formats without native or emulated WebGPU texture support (e.g. 70u, 23u..36u).
      pFormatProperties->linearTilingFeatures = 0u;
      pFormatProperties->optimalTilingFeatures = 0u;
      pFormatProperties->bufferFeatures = 0u;
      break;
  }
}

void fex_vkGetPhysicalDeviceFormatProperties2(VkPhysicalDevice physicalDevice, uint32_t format,
                                              VkFormatProperties2* pFormatProperties) {
  if (!pFormatProperties) {
    return;
  }
  fex_vkGetPhysicalDeviceFormatProperties(physicalDevice, format,
                                          &pFormatProperties->formatProperties);

  static constexpr uint32_t kVkStructureTypeFormatProperties3 = 1000360000u;
  static constexpr uint64_t kStorageReadWithoutFormatBit = 1ull << 31;
  static constexpr uint64_t kStorageWriteWithoutFormatBit = 1ull << 32;
  static constexpr uint64_t kSampledImageDepthComparisonBit = 1ull << 33;

  struct BaseOut {
    uint32_t sType;
    void* pNext;
  };
  struct FormatProperties3Out {
    uint32_t sType;
    void* pNext;
    uint64_t linearTilingFeatures;
    uint64_t optimalTilingFeatures;
    uint64_t bufferFeatures;
  };
  static_assert(sizeof(FormatProperties3Out) == 40, "VkFormatProperties3 ABI mismatch");

  const VkFormatProperties& fp = pFormatProperties->formatProperties;
  const bool is_depth = (format == 124u || format == 126u || format == 129u || format == 130u);

  void* cur = pFormatProperties->pNext;
  for (uint32_t steps = 0; cur && steps < 64u; ++steps) {
    auto* hdr = reinterpret_cast<BaseOut*>(cur);
    if (hdr->sType == kVkStructureTypeFormatProperties3) {
      auto* out = reinterpret_cast<FormatProperties3Out*>(cur);
      uint64_t linear = static_cast<uint64_t>(fp.linearTilingFeatures);
      uint64_t optimal = static_cast<uint64_t>(fp.optimalTilingFeatures);
      uint64_t buffer = static_cast<uint64_t>(fp.bufferFeatures);
      if (is_depth) {
        optimal |= kSampledImageDepthComparisonBit;
      } else {
        const uint64_t rw_bits = kStorageReadWithoutFormatBit | kStorageWriteWithoutFormatBit;
        if ((linear & 0x2ull) != 0ull) {
          linear |= rw_bits;
        }
        if ((optimal & 0x2ull) != 0ull) {
          optimal |= rw_bits;
        }
        if ((buffer & 0x10ull) != 0ull) {
          buffer |= rw_bits;
        }
      }
      out->linearTilingFeatures = linear;
      out->optimalTilingFeatures = optimal;
      out->bufferFeatures = buffer;
    }
    cur = hdr->pNext;
  }
}

VkBool32 fex_vkGetPhysicalDeviceXcbPresentationSupportKHR(VkPhysicalDevice physicalDevice,
                                                           uint32_t queueFamilyIndex,
                                                           void* connection, uint32_t visual_id) {
  (void)physicalDevice;
  (void)queueFamilyIndex;
  (void)connection;
  (void)visual_id;
  return VK_TRUE;
}

VkBool32 fex_vkGetPhysicalDeviceXlibPresentationSupportKHR(VkPhysicalDevice physicalDevice,
                                                           uint32_t queueFamilyIndex,
                                                           void* dpy, unsigned long visualID) {
  (void)physicalDevice;
  (void)queueFamilyIndex;
  (void)dpy;
  (void)visualID;
  return VK_TRUE;
}

VkBool32 fex_vkGetPhysicalDeviceWaylandPresentationSupportKHR(VkPhysicalDevice physicalDevice,
                                                              uint32_t queueFamilyIndex,
                                                              void* display) {
  (void)physicalDevice;
  (void)queueFamilyIndex;
  (void)display;
  return VK_TRUE;
}

VkResult fex_vkEnumerateInstanceVersion(uint32_t* pApiVersion) {
  if (!pApiVersion) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  *pApiVersion = VK_MAKE_API_VERSION(0, 1, 3, 0);
  return VK_SUCCESS;
}

VkResult fex_vkEnumerateDeviceLayerProperties(VkPhysicalDevice physicalDevice,
                                               uint32_t* pPropertyCount,
                                               VkLayerProperties* pProperties) {
  (void)physicalDevice;
  (void)pProperties;
  if (!pPropertyCount) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  *pPropertyCount = 0u;
  return VK_SUCCESS;
}

void fex_vkCmdCopyBuffer(VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkBuffer dstBuffer,
                         uint32_t regionCount, const VkBufferCopy* pRegions) {
  if (!commandBuffer || !commandBuffer->recording || !srcBuffer || !dstBuffer ||
      regionCount == 0u || !pRegions) {
    return;
  }
  static constexpr VkFlags kNonReadbackBufferUsageMask =
      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
  const bool track_readback =
      (dstBuffer->usage & kNonReadbackBufferUsageMask) == 0u &&
      (dstBuffer->usage == 0u || (dstBuffer->usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT) != 0u);
  for (uint32_t i = 0; i < regionCount; ++i) {
    const auto& r = pRegions[i];
    if (r.size == 0u ||
        r.srcOffset > std::numeric_limits<uint64_t>::max() - r.size ||
        r.dstOffset > std::numeric_limits<uint64_t>::max() - r.size) {
      continue;
    }
    if (track_readback) {
      commandBuffer->recorded_buffer_writes.push_back(
          VkCommandBuffer_T::PendingBufferGpuWrite{dstBuffer->id, r.dstOffset, r.size, true});
    }
    FexGpuVkCmdCopyBuffer pkt{};
    pkt.src_buffer_id = srcBuffer->id;
    pkt.dst_buffer_id = dstBuffer->id;
    pkt.src_offset = r.srcOffset;
    pkt.dst_offset = r.dstOffset;
    pkt.size_bytes = r.size;
    commandBuffer->Record(FEX_GPU_VK_CMD_COPY_BUFFER, pkt);
  }
}

void fex_vkCmdCopyImage(VkCommandBuffer commandBuffer, VkImage srcImage, uint32_t srcImageLayout,
                        VkImage dstImage, uint32_t dstImageLayout, uint32_t regionCount,
                        const VkImageCopy* pRegions) {
  (void)srcImageLayout;
  (void)dstImageLayout;
  if (!commandBuffer || !commandBuffer->recording || !pRegions) {
    return;
  }
  if (dstImage) {
    commandBuffer->recorded_image_writes.push_back(dstImage->id);
  }
  for (uint32_t i = 0; i < regionCount; ++i) {
    FexGpuVkCmdCopyImage pkt{};
    pkt.src_image_id = srcImage ? srcImage->id : 0u;
    pkt.dst_image_id = dstImage ? dstImage->id : 0u;
    pkt.width = pRegions[i].extent.width;
    pkt.height = pRegions[i].extent.height;
    pkt.src_x = static_cast<uint32_t>(pRegions[i].srcOffset.x);
    pkt.src_y = static_cast<uint32_t>(pRegions[i].srcOffset.y);
    pkt.dst_x = static_cast<uint32_t>(pRegions[i].dstOffset.x);
    pkt.dst_y = static_cast<uint32_t>(pRegions[i].dstOffset.y);
    commandBuffer->Record(FEX_GPU_VK_CMD_COPY_IMAGE, pkt);
  }
}

void fex_vkCmdBlitImage(VkCommandBuffer commandBuffer, VkImage srcImage, uint32_t srcImageLayout,
                        VkImage dstImage, uint32_t dstImageLayout, uint32_t regionCount,
                        const VkImageBlit* pRegions, uint32_t filter) {
  (void)srcImageLayout;
  (void)dstImageLayout;
  if (!commandBuffer || !commandBuffer->recording || !srcImage || !dstImage ||
      regionCount == 0u || !pRegions) {
    return;
  }
  commandBuffer->recorded_image_writes.push_back(dstImage->id);
  uint16_t flags = 0u;
  if (filter == 0u) {
    flags = 0u;
  } else if (filter == 1u || filter == 1000015000u) {
    flags = FEX_GPU_VK_BLIT_FILTER_LINEAR;
  } else {
    return;
  }
  auto clamp_coord = [](int32_t v, uint32_t limit) -> int32_t {
    if (v < 0) return 0;
    if (limit > 0u && static_cast<uint32_t>(v) > limit) return static_cast<int32_t>(limit);
    return v;
  };
  for (uint32_t i = 0; i < regionCount; ++i) {
    if (pRegions[i].srcSubresource.layerCount == 0u ||
        pRegions[i].dstSubresource.layerCount == 0u) {
      continue;
    }
    const int32_t src_x0 = clamp_coord(pRegions[i].srcOffsets[0].x, srcImage->width);
    const int32_t src_y0 = clamp_coord(pRegions[i].srcOffsets[0].y, srcImage->height);
    const int32_t src_x1 = clamp_coord(pRegions[i].srcOffsets[1].x, srcImage->width);
    const int32_t src_y1 = clamp_coord(pRegions[i].srcOffsets[1].y, srcImage->height);
    const int32_t dst_x0 = clamp_coord(pRegions[i].dstOffsets[0].x, dstImage->width);
    const int32_t dst_y0 = clamp_coord(pRegions[i].dstOffsets[0].y, dstImage->height);
    const int32_t dst_x1 = clamp_coord(pRegions[i].dstOffsets[1].x, dstImage->width);
    const int32_t dst_y1 = clamp_coord(pRegions[i].dstOffsets[1].y, dstImage->height);
    if (src_x0 == src_x1 || src_y0 == src_y1 || dst_x0 == dst_x1 || dst_y0 == dst_y1) {
      continue;
    }
    FexGpuVkCmdBlitImage pkt{};
    pkt.src_image_id = srcImage->id;
    pkt.dst_image_id = dstImage->id;
    pkt.src_x0 = src_x0;
    pkt.src_y0 = src_y0;
    pkt.src_x1 = src_x1;
    pkt.src_y1 = src_y1;
    pkt.dst_x0 = dst_x0;
    pkt.dst_y0 = dst_y0;
    pkt.dst_x1 = dst_x1;
    pkt.dst_y1 = dst_y1;
    commandBuffer->Record(FEX_GPU_VK_CMD_BLIT_IMAGE, pkt, flags);
  }
}

void fex_vkCmdBeginRendering(VkCommandBuffer commandBuffer, const VkRenderingInfo* pRenderingInfo) {
  if (!commandBuffer || !commandBuffer->recording || !pRenderingInfo) {
    return;
  }
  const uint32_t color_count = std::min<uint32_t>(pRenderingInfo->colorAttachmentCount, 4u);
  const bool load_color =
      (color_count > 0u && pRenderingInfo->pColorAttachments &&
       pRenderingInfo->pColorAttachments[0].loadOp == 0u);
  const uint32_t depth_image_id =
      (pRenderingInfo->pDepthAttachment && pRenderingInfo->pDepthAttachment->imageView &&
       pRenderingInfo->pDepthAttachment->imageView->image)
          ? pRenderingInfo->pDepthAttachment->imageView->image->id
          : 0u;
  FexGpuVkCmdBeginRendering pkt{};
  pkt.color_count = color_count;
  if (pRenderingInfo->pColorAttachments) {
    for (uint32_t i = 0; i < color_count; ++i) {
      const auto& att = pRenderingInfo->pColorAttachments[i];
      pkt.color_image_ids[i] =
          (att.imageView && att.imageView->image) ? att.imageView->image->id : 0u;
    }
    if (color_count > 0u) {
      const auto& c = pRenderingInfo->pColorAttachments[0].clearValue.color.float32;
      pkt.clear_r = c[0];
      pkt.clear_g = c[1];
      pkt.clear_b = c[2];
      pkt.clear_a = c[3];
    }
  }
  pkt.depth_image_id = depth_image_id;
  pkt.width = pRenderingInfo->renderArea.extent.width;
  pkt.height = pRenderingInfo->renderArea.extent.height;
  pkt.depth_clear = pRenderingInfo->pDepthAttachment
                        ? pRenderingInfo->pDepthAttachment->clearValue.depthStencil.depth
                        : 1.0f;
  uint16_t flags = 0u;
  if (load_color) {
    flags |= 1u;
  }
  if (depth_image_id != 0u) {
    flags |= 2u;
  }
  if (pRenderingInfo->pDepthAttachment && pRenderingInfo->pDepthAttachment->loadOp == 0u) {
    flags |= 4u;
  }
  if (color_count > 0u && pRenderingInfo->pColorAttachments &&
      pRenderingInfo->pColorAttachments[0].storeOp == 1u) {
    flags |= 8u;
  }
  if (pRenderingInfo->pDepthAttachment && pRenderingInfo->pDepthAttachment->storeOp == 1u) {
    flags |= 16u;
  }
  commandBuffer->Record(FEX_GPU_VK_CMD_BEGIN_RENDERING, pkt, flags);
}

void fex_vkCmdEndRendering(VkCommandBuffer commandBuffer) {
  fex_vkCmdEndRenderPass(commandBuffer);
}

void fex_vkCmdDrawIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
                           uint32_t drawCount, uint32_t stride) {
  if (!commandBuffer || !commandBuffer->recording) {
    return;
  }
  FexGpuVkCmdDrawIndirect pkt{};
  pkt.buffer_id = buffer ? buffer->id : 0u;
  pkt.offset = offset;
  pkt.draw_count = drawCount;
  pkt.stride = stride;
  commandBuffer->Record(FEX_GPU_VK_CMD_DRAW_INDIRECT, pkt);
}

void fex_vkCmdDrawIndexedIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer,
                                  VkDeviceSize offset, uint32_t drawCount, uint32_t stride) {
  if (!commandBuffer || !commandBuffer->recording) {
    return;
  }
  FexGpuVkCmdDrawIndexedIndirect pkt{};
  pkt.buffer_id = buffer ? buffer->id : 0u;
  pkt.offset = offset;
  pkt.draw_count = drawCount;
  pkt.stride = stride;
  commandBuffer->Record(FEX_GPU_VK_CMD_DRAW_INDEXED_INDIRECT, pkt);
}

void fex_vkCmdDispatchIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer,
                               VkDeviceSize offset) {
  if (!commandBuffer || !commandBuffer->recording) {
    return;
  }
  FexGpuVkCmdDispatchIndirect pkt{};
  pkt.buffer_id = buffer ? buffer->id : 0u;
  pkt.offset = offset;
  commandBuffer->Record(FEX_GPU_VK_CMD_DISPATCH_INDIRECT, pkt);
}

void fex_vkCmdSetBlendConstants(VkCommandBuffer commandBuffer, const float blendConstants[4]) {
  if (!commandBuffer || !commandBuffer->recording || !blendConstants) {
    return;
  }
  FexGpuVkCmdSetBlendConstants pkt{};
  pkt.r = blendConstants[0];
  pkt.g = blendConstants[1];
  pkt.b = blendConstants[2];
  pkt.a = blendConstants[3];
  commandBuffer->Record(FEX_GPU_VK_CMD_SET_BLEND_CONSTANTS, pkt);
}

void fex_vkCmdSetStencilReference(VkCommandBuffer commandBuffer, VkFlags faceMask,
                                  uint32_t reference) {
  if (!commandBuffer || !commandBuffer->recording) {
    return;
  }
  FexGpuVkCmdSetStencilReference pkt{};
  pkt.face_mask = faceMask;
  pkt.reference = reference;
  commandBuffer->Record(FEX_GPU_VK_CMD_SET_STENCIL_REFERENCE, pkt);
}

namespace {
void RecordExtendedDynamicState(VkCommandBuffer commandBuffer, uint32_t state_kind, uint32_t value0,
                                uint32_t value1 = 0u) {
  if (!commandBuffer || !commandBuffer->recording) {
    return;
  }
  FexGpuVkCmdSetExtendedDynamicState pkt{};
  pkt.state_kind = state_kind;
  pkt.value0 = value0;
  pkt.value1 = value1;
  commandBuffer->Record(FEX_GPU_VK_CMD_SET_EXTENDED_DYNAMIC_STATE, pkt);
}
} // namespace

void fex_vkCmdSetCullMode(VkCommandBuffer commandBuffer, VkFlags cullMode) {
  RecordExtendedDynamicState(commandBuffer, 0u, cullMode);
}

void fex_vkCmdSetFrontFace(VkCommandBuffer commandBuffer, uint32_t frontFace) {
  RecordExtendedDynamicState(commandBuffer, 1u, frontFace);
}

void fex_vkCmdSetPrimitiveTopology(VkCommandBuffer commandBuffer, uint32_t primitiveTopology) {
  RecordExtendedDynamicState(commandBuffer, 2u, primitiveTopology);
}

void fex_vkCmdSetDepthTestEnable(VkCommandBuffer commandBuffer, VkBool32 depthTestEnable) {
  RecordExtendedDynamicState(commandBuffer, 3u, depthTestEnable);
}

void fex_vkCmdSetDepthWriteEnable(VkCommandBuffer commandBuffer, VkBool32 depthWriteEnable) {
  RecordExtendedDynamicState(commandBuffer, 4u, depthWriteEnable);
}

void fex_vkCmdSetDepthCompareOp(VkCommandBuffer commandBuffer, uint32_t depthCompareOp) {
  RecordExtendedDynamicState(commandBuffer, 5u, depthCompareOp);
}

void fex_vkCmdSetStencilTestEnable(VkCommandBuffer commandBuffer, VkBool32 stencilTestEnable) {
  RecordExtendedDynamicState(commandBuffer, 6u, stencilTestEnable);
}

VkResult fex_vkCreateDescriptorUpdateTemplate(VkDevice device,
                                              const VkDescriptorUpdateTemplateCreateInfo* pCreateInfo,
                                              const void* pAllocator,
                                              VkDescriptorUpdateTemplate* pDescriptorUpdateTemplate) {
  (void)pAllocator;
  if (!device || !pCreateInfo || !pDescriptorUpdateTemplate) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* tmpl = new VkDescriptorUpdateTemplate_T();
  if (pCreateInfo->descriptorUpdateEntryCount > 0u && pCreateInfo->pDescriptorUpdateEntries) {
    tmpl->entries.assign(pCreateInfo->pDescriptorUpdateEntries,
                         pCreateInfo->pDescriptorUpdateEntries +
                             pCreateInfo->descriptorUpdateEntryCount);
  }
  *pDescriptorUpdateTemplate = tmpl;
  return VK_SUCCESS;
}

void fex_vkDestroyDescriptorUpdateTemplate(VkDevice device,
                                           VkDescriptorUpdateTemplate descriptorUpdateTemplate,
                                           const void* pAllocator) {
  (void)device;
  (void)pAllocator;
  delete descriptorUpdateTemplate;
}

size_t fex_vkGetDescriptorUpdateTemplateDataSize(VkDescriptorUpdateTemplate descriptorUpdateTemplate) {
  if (!descriptorUpdateTemplate) {
    return 0u;
  }
  size_t max_end = 0u;
  for (const auto& e : descriptorUpdateTemplate->entries) {
    const uint32_t dt = e.descriptorType;
    const size_t item_sz =
        (dt == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || dt == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
         dt == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
         dt == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC)
            ? sizeof(VkDescriptorBufferInfo)
            : sizeof(VkDescriptorImageInfo);
    const size_t count = e.descriptorCount ? e.descriptorCount : 1u;
    const size_t last_off = e.offset + (count - 1u) * e.stride;
    if (last_off + item_sz > max_end) {
      max_end = last_off + item_sz;
    }
  }
  return max_end;
}

void fex_vkUpdateDescriptorSetWithTemplate(VkDevice device, VkDescriptorSet descriptorSet,
                                           VkDescriptorUpdateTemplate descriptorUpdateTemplate,
                                           const void* pData) {
  if (!device || !descriptorSet || !descriptorUpdateTemplate || !pData) {
    return;
  }
  const auto* base = static_cast<const uint8_t*>(pData);
  constexpr uint32_t kBatchCap = 32u;
  VkWriteDescriptorSet writes[kBatchCap]{};
  uint32_t write_count = 0u;
  for (const auto& e : descriptorUpdateTemplate->entries) {
    const uint32_t count = e.descriptorCount ? e.descriptorCount : 1u;
    const uint32_t dt = e.descriptorType;
    const bool is_buf = (dt == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                         dt == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                         dt == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
                         dt == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC);
    for (uint32_t d = 0u; d < count; ++d) {
      const uint8_t* ptr = base + e.offset + static_cast<size_t>(d) * e.stride;
      VkWriteDescriptorSet& w = writes[write_count++];
      w = VkWriteDescriptorSet{};
      w.dstSet = descriptorSet;
      w.dstBinding = e.dstBinding;
      w.dstArrayElement = e.dstArrayElement + d;
      w.descriptorCount = 1u;
      w.descriptorType = dt;
      if (is_buf) {
        w.pBufferInfo = reinterpret_cast<const VkDescriptorBufferInfo*>(ptr);
      } else {
        w.pImageInfo = reinterpret_cast<const VkDescriptorImageInfo*>(ptr);
      }
      if (write_count == kBatchCap) {
        fex_vkUpdateDescriptorSets(device, write_count, writes, 0u, nullptr);
        write_count = 0u;
      }
    }
  }
  if (write_count > 0u) {
    fex_vkUpdateDescriptorSets(device, write_count, writes, 0u, nullptr);
  }
}

void fex_vkCmdCopyBufferToImage2(VkCommandBuffer commandBuffer,
                                 const VkCopyBufferToImageInfo2* pCopyBufferToImageInfo) {
  if (!pCopyBufferToImageInfo || pCopyBufferToImageInfo->regionCount == 0u ||
      !pCopyBufferToImageInfo->pRegions) {
    return;
  }
  std::vector<VkBufferImageCopy> regs(pCopyBufferToImageInfo->regionCount);
  for (uint32_t i = 0; i < pCopyBufferToImageInfo->regionCount; ++i) {
    const auto& r2 = pCopyBufferToImageInfo->pRegions[i];
    regs[i].bufferOffset = r2.bufferOffset;
    regs[i].bufferRowLength = r2.bufferRowLength;
    regs[i].bufferImageHeight = r2.bufferImageHeight;
    regs[i].imageSubresource = r2.imageSubresource;
    regs[i].imageOffset = r2.imageOffset;
    regs[i].imageExtent = r2.imageExtent;
  }
  fex_vkCmdCopyBufferToImage(commandBuffer, pCopyBufferToImageInfo->srcBuffer,
                             pCopyBufferToImageInfo->dstImage,
                             pCopyBufferToImageInfo->dstImageLayout,
                             pCopyBufferToImageInfo->regionCount, regs.data());
}

void fex_vkCmdCopyBuffer2(VkCommandBuffer commandBuffer,
                          const VkCopyBufferInfo2* pCopyBufferInfo) {
  if (!pCopyBufferInfo || pCopyBufferInfo->regionCount == 0u || !pCopyBufferInfo->pRegions) {
    return;
  }
  std::vector<VkBufferCopy> regs(pCopyBufferInfo->regionCount);
  for (uint32_t i = 0; i < pCopyBufferInfo->regionCount; ++i) {
    const auto& r2 = pCopyBufferInfo->pRegions[i];
    regs[i].srcOffset = r2.srcOffset;
    regs[i].dstOffset = r2.dstOffset;
    regs[i].size = r2.size;
  }
  fex_vkCmdCopyBuffer(commandBuffer, pCopyBufferInfo->srcBuffer, pCopyBufferInfo->dstBuffer,
                      pCopyBufferInfo->regionCount, regs.data());
}

void fex_vkCmdBlitImage2(VkCommandBuffer commandBuffer, const VkBlitImageInfo2* pBlitImageInfo) {
  if (!pBlitImageInfo || pBlitImageInfo->regionCount == 0u || !pBlitImageInfo->pRegions) {
    return;
  }
  std::vector<VkImageBlit> regs(pBlitImageInfo->regionCount);
  for (uint32_t i = 0; i < pBlitImageInfo->regionCount; ++i) {
    const auto& r2 = pBlitImageInfo->pRegions[i];
    regs[i].srcSubresource = r2.srcSubresource;
    regs[i].srcOffsets[0] = r2.srcOffsets[0];
    regs[i].srcOffsets[1] = r2.srcOffsets[1];
    regs[i].dstSubresource = r2.dstSubresource;
    regs[i].dstOffsets[0] = r2.dstOffsets[0];
    regs[i].dstOffsets[1] = r2.dstOffsets[1];
  }
  fex_vkCmdBlitImage(commandBuffer, pBlitImageInfo->srcImage, pBlitImageInfo->srcImageLayout,
                     pBlitImageInfo->dstImage, pBlitImageInfo->dstImageLayout,
                     pBlitImageInfo->regionCount, regs.data(), pBlitImageInfo->filter);
}

void fex_vkCmdPipelineBarrier2(VkCommandBuffer commandBuffer,
                               const VkDependencyInfo* pDependencyInfo) {
  (void)commandBuffer;
  (void)pDependencyInfo;
}

VkResult fex_vkQueueSubmit2(VkQueue queue, uint32_t submitCount, const VkSubmitInfo2* pSubmits,
                            VkFence fence) {
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> s2_count{0};
    const uint32_t idx = s2_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[128];
      const int n = std::snprintf(buf, sizeof(buf),
                                  "[fex-vk-host] vkQueueSubmit2 #%u submits=%u\n",
                                  idx + 1u, submitCount);
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  if (submitCount == 0u) {
    return fex_vkQueueSubmit(queue, 0u, nullptr, fence);
  }
  if (!pSubmits) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (submitCount == 1u &&
      pSubmits[0].commandBufferInfoCount <= 8u &&
      pSubmits[0].waitSemaphoreInfoCount <= 8u &&
      pSubmits[0].signalSemaphoreInfoCount <= 8u) {
    const auto& s2 = pSubmits[0];
    VkCommandBuffer cbs[8]{};
    VkSemaphore wait_sems[8]{};
    uint64_t wait_vals[8]{};
    VkSemaphore sig_sems[8]{};
    uint64_t sig_vals[8]{};
    for (uint32_t c = 0; c < s2.commandBufferInfoCount; ++c) {
      cbs[c] = s2.pCommandBufferInfos ? s2.pCommandBufferInfos[c].commandBuffer : nullptr;
    }
    for (uint32_t w = 0; w < s2.waitSemaphoreInfoCount; ++w) {
      wait_sems[w] = s2.pWaitSemaphoreInfos ? s2.pWaitSemaphoreInfos[w].semaphore : nullptr;
      wait_vals[w] = s2.pWaitSemaphoreInfos ? s2.pWaitSemaphoreInfos[w].value : 0ull;
    }
    for (uint32_t g = 0; g < s2.signalSemaphoreInfoCount; ++g) {
      sig_sems[g] = s2.pSignalSemaphoreInfos ? s2.pSignalSemaphoreInfos[g].semaphore : nullptr;
      sig_vals[g] = s2.pSignalSemaphoreInfos ? s2.pSignalSemaphoreInfos[g].value : 0ull;
    }
    VkTimelineSemaphoreSubmitInfo ts_info{};
    ts_info.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    ts_info.pNext = nullptr;
    ts_info.waitSemaphoreValueCount = s2.waitSemaphoreInfoCount;
    ts_info.pWaitSemaphoreValues = s2.waitSemaphoreInfoCount > 0u ? wait_vals : nullptr;
    ts_info.signalSemaphoreValueCount = s2.signalSemaphoreInfoCount;
    ts_info.pSignalSemaphoreValues = s2.signalSemaphoreInfoCount > 0u ? sig_vals : nullptr;

    VkSubmitInfo sub{};
    sub.sType = 4u; // VK_STRUCTURE_TYPE_SUBMIT_INFO
    sub.pNext = &ts_info;
    sub.waitSemaphoreCount = s2.waitSemaphoreInfoCount;
    sub.pWaitSemaphores = s2.waitSemaphoreInfoCount > 0u ? wait_sems : nullptr;
    sub.pWaitDstStageMask = nullptr;
    sub.commandBufferCount = s2.commandBufferInfoCount;
    sub.pCommandBuffers = s2.commandBufferInfoCount > 0u ? cbs : nullptr;
    sub.signalSemaphoreCount = s2.signalSemaphoreInfoCount;
    sub.pSignalSemaphores = s2.signalSemaphoreInfoCount > 0u ? sig_sems : nullptr;
    return fex_vkQueueSubmit(queue, 1u, &sub, fence);
  }
  std::vector<VkSubmitInfo> subs(submitCount);
  std::vector<VkTimelineSemaphoreSubmitInfo> ts_infos(submitCount);
  std::vector<std::vector<VkCommandBuffer>> cbs(submitCount);
  std::vector<std::vector<VkSemaphore>> wait_sems(submitCount);
  std::vector<std::vector<uint64_t>> wait_vals(submitCount);
  std::vector<std::vector<VkSemaphore>> sig_sems(submitCount);
  std::vector<std::vector<uint64_t>> sig_vals(submitCount);
  for (uint32_t s = 0; s < submitCount; ++s) {
    const auto& s2 = pSubmits[s];
    cbs[s].resize(s2.commandBufferInfoCount);
    for (uint32_t c = 0; c < s2.commandBufferInfoCount; ++c) {
      cbs[s][c] = s2.pCommandBufferInfos ? s2.pCommandBufferInfos[c].commandBuffer : nullptr;
    }
    wait_sems[s].resize(s2.waitSemaphoreInfoCount);
    wait_vals[s].resize(s2.waitSemaphoreInfoCount);
    for (uint32_t w = 0; w < s2.waitSemaphoreInfoCount; ++w) {
      wait_sems[s][w] = s2.pWaitSemaphoreInfos ? s2.pWaitSemaphoreInfos[w].semaphore : nullptr;
      wait_vals[s][w] = s2.pWaitSemaphoreInfos ? s2.pWaitSemaphoreInfos[w].value : 0ull;
    }
    sig_sems[s].resize(s2.signalSemaphoreInfoCount);
    sig_vals[s].resize(s2.signalSemaphoreInfoCount);
    for (uint32_t g = 0; g < s2.signalSemaphoreInfoCount; ++g) {
      sig_sems[s][g] = s2.pSignalSemaphoreInfos ? s2.pSignalSemaphoreInfos[g].semaphore : nullptr;
      sig_vals[s][g] = s2.pSignalSemaphoreInfos ? s2.pSignalSemaphoreInfos[g].value : 0ull;
    }
    ts_infos[s].sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    ts_infos[s].pNext = nullptr;
    ts_infos[s].waitSemaphoreValueCount = s2.waitSemaphoreInfoCount;
    ts_infos[s].pWaitSemaphoreValues = wait_vals[s].empty() ? nullptr : wait_vals[s].data();
    ts_infos[s].signalSemaphoreValueCount = s2.signalSemaphoreInfoCount;
    ts_infos[s].pSignalSemaphoreValues = sig_vals[s].empty() ? nullptr : sig_vals[s].data();

    subs[s].sType = 4u; // VK_STRUCTURE_TYPE_SUBMIT_INFO
    subs[s].pNext = &ts_infos[s];
    subs[s].waitSemaphoreCount = s2.waitSemaphoreInfoCount;
    subs[s].pWaitSemaphores = wait_sems[s].empty() ? nullptr : wait_sems[s].data();
    subs[s].pWaitDstStageMask = nullptr;
    subs[s].commandBufferCount = s2.commandBufferInfoCount;
    subs[s].pCommandBuffers = cbs[s].empty() ? nullptr : cbs[s].data();
    subs[s].signalSemaphoreCount = s2.signalSemaphoreInfoCount;
    subs[s].pSignalSemaphores = sig_sems[s].empty() ? nullptr : sig_sems[s].data();
  }
  return fex_vkQueueSubmit(queue, submitCount, subs.data(), fence);
}

VkResult fex_vkCreateRenderPass2(VkDevice device, const VkRenderPassCreateInfo2* pCreateInfo,
                                 const void* pAllocator, VkRenderPass* pRenderPass) {
  (void)pAllocator;
  if (!device || !pRenderPass) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* rp = new VkRenderPass_T();
  rp->id = device->next_resource_id++;
  if (pCreateInfo && pCreateInfo->attachmentCount > 0 && pCreateInfo->pAttachments) {
    if (pCreateInfo->pAttachments[0].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) {
      rp->load_color = true;
    }
  }
  *pRenderPass = rp;
  return VK_SUCCESS;
}

void fex_vkCmdBeginRenderPass2(VkCommandBuffer commandBuffer,
                               const VkRenderPassBeginInfo* pRenderPassBegin,
                               const VkSubpassBeginInfo* pSubpassBeginInfo) {
  fex_vkCmdBeginRenderPass(commandBuffer, pRenderPassBegin,
                           pSubpassBeginInfo ? pSubpassBeginInfo->contents : 0u);
}

void fex_vkCmdNextSubpass2(VkCommandBuffer commandBuffer,
                            const VkSubpassBeginInfo* pSubpassBeginInfo,
                            const VkSubpassEndInfo* pSubpassEndInfo) {
  (void)commandBuffer;
  (void)pSubpassBeginInfo;
  (void)pSubpassEndInfo;
}

void fex_vkCmdEndRenderPass2(VkCommandBuffer commandBuffer,
                             const VkSubpassEndInfo* pSubpassEndInfo) {
  (void)pSubpassEndInfo;
  fex_vkCmdEndRenderPass(commandBuffer);
}

void fex_vkCmdCopyImageToBuffer(VkCommandBuffer commandBuffer, VkImage srcImage,
                                uint32_t srcImageLayout, VkBuffer dstBuffer,
                                uint32_t regionCount, const VkBufferImageCopy* pRegions) {
  (void)srcImageLayout;
  if (!commandBuffer || !commandBuffer->recording || !srcImage || !dstBuffer ||
      regionCount == 0u || !pRegions) {
    return;
  }
  const uint32_t vk_format = srcImage->format;
  for (uint32_t i = 0; i < regionCount; ++i) {
    const auto& r = pRegions[i];
    if (r.imageExtent.width == 0u || r.imageExtent.height == 0u ||
        r.bufferOffset > std::numeric_limits<uint32_t>::max()) {
      continue;
    }
    const uint32_t row_texels = r.bufferRowLength ? r.bufferRowLength : r.imageExtent.width;
    const uint32_t slice_rows = r.bufferImageHeight ? r.bufferImageHeight : r.imageExtent.height;
    uint32_t bpr = 0u;
    uint32_t slice_bytes = 0u;
    bool compressed = false;
    ComputeFormatCopyLayout(vk_format, row_texels, slice_rows, bpr, slice_bytes, compressed);
    const uint32_t layers = std::max<uint32_t>(1u, r.imageSubresource.layerCount);
    const uint16_t flags = compressed ? FEX_GPU_VK_COPY_FLAG_BLOCK_COMPRESSED : 0u;
    const VkDeviceSize total_region_bytes =
        static_cast<VkDeviceSize>(slice_bytes) * static_cast<VkDeviceSize>(layers);
    const VkDeviceSize fallback_avail =
        (dstBuffer->size > r.bufferOffset) ? (dstBuffer->size - r.bufferOffset) : 0ull;
    const VkDeviceSize write_bytes =
        total_region_bytes > 0ull ? total_region_bytes : fallback_avail;
    if (write_bytes > 0ull) {
      commandBuffer->recorded_buffer_writes.push_back(
          VkCommandBuffer_T::PendingBufferGpuWrite{dstBuffer->id, r.bufferOffset, write_bytes});
    }
    for (uint32_t l = 0; l < layers; ++l) {
      const uint64_t layer_byte_offset = static_cast<uint64_t>(l) * static_cast<uint64_t>(slice_bytes);
      if (layer_byte_offset > std::numeric_limits<uint32_t>::max() - r.bufferOffset ||
          l > std::numeric_limits<uint32_t>::max() - r.imageSubresource.baseArrayLayer) {
        break;
      }
      FexGpuVkCmdCopyImageToBuffer pkt{};
      pkt.src_image_id = srcImage->id;
      pkt.dst_buffer_id = dstBuffer->id;
      pkt.dst_offset = static_cast<uint32_t>(r.bufferOffset + layer_byte_offset);
      pkt.bytes_per_row = bpr;
      pkt.width = r.imageExtent.width;
      pkt.height = r.imageExtent.height;
      pkt.mip_level = r.imageSubresource.mipLevel;
      pkt.array_layer = r.imageSubresource.baseArrayLayer + l;
      commandBuffer->Record(FEX_GPU_VK_CMD_COPY_IMAGE_TO_BUFFER, pkt, flags);
    }
  }
}

void fex_vkCmdCopyImageToBuffer2(VkCommandBuffer commandBuffer,
                                 const VkCopyImageToBufferInfo2* pCopyImageToBufferInfo) {
  if (!pCopyImageToBufferInfo || pCopyImageToBufferInfo->regionCount == 0u ||
      !pCopyImageToBufferInfo->pRegions) {
    return;
  }
  std::vector<VkBufferImageCopy> regs(pCopyImageToBufferInfo->regionCount);
  for (uint32_t i = 0; i < pCopyImageToBufferInfo->regionCount; ++i) {
    const auto& r2 = pCopyImageToBufferInfo->pRegions[i];
    regs[i].bufferOffset = r2.bufferOffset;
    regs[i].bufferRowLength = r2.bufferRowLength;
    regs[i].bufferImageHeight = r2.bufferImageHeight;
    regs[i].imageSubresource = r2.imageSubresource;
    regs[i].imageOffset = r2.imageOffset;
    regs[i].imageExtent = r2.imageExtent;
  }
  fex_vkCmdCopyImageToBuffer(commandBuffer, pCopyImageToBufferInfo->srcImage,
                             pCopyImageToBufferInfo->srcImageLayout,
                             pCopyImageToBufferInfo->dstBuffer,
                             pCopyImageToBufferInfo->regionCount, regs.data());
}

void fex_vkCmdClearColorImage(VkCommandBuffer commandBuffer, VkImage image, uint32_t imageLayout,
                              const VkClearColorValue* pColor, uint32_t rangeCount,
                              const VkImageSubresourceRange* pRanges) {
  (void)imageLayout;
  if (!commandBuffer || !commandBuffer->recording || !image || !pColor ||
      rangeCount == 0u || !pRanges) {
    return;
  }
  commandBuffer->recorded_image_writes.push_back(image->id);
  for (uint32_t i = 0; i < rangeCount; ++i) {
    const auto& r = pRanges[i];
    if (r.aspectMask != 0u && (r.aspectMask & 0x1u /* VK_IMAGE_ASPECT_COLOR_BIT */) == 0u) {
      continue;
    }
    if (r.levelCount == 0u || r.layerCount == 0u) {
      continue;
    }
    const uint32_t level_count = (r.levelCount == 0xFFFFFFFFu) ? 1u : r.levelCount;
    const uint32_t layer_count = (r.layerCount == 0xFFFFFFFFu) ? 1u : std::min<uint32_t>(r.layerCount, 0xFFFFu);
    FexGpuVkCmdClearColorImage pkt{};
    pkt.image_id = image->id;
    pkt.base_mip_level = r.baseMipLevel;
    pkt.level_count = level_count;
    pkt.base_array_layer = r.baseArrayLayer;
    pkt.r = pColor->float32[0];
    pkt.g = pColor->float32[1];
    pkt.b = pColor->float32[2];
    pkt.a = pColor->float32[3];
    const uint16_t flags = static_cast<uint16_t>(layer_count & 0xFFFFu);
    commandBuffer->Record(FEX_GPU_VK_CMD_CLEAR_COLOR_IMAGE, pkt, flags);
  }
}

void fex_vkCmdClearDepthStencilImage(VkCommandBuffer commandBuffer, VkImage image,
                                     uint32_t imageLayout,
                                     const VkClearDepthStencilValue* pDepthStencil,
                                     uint32_t rangeCount,
                                     const VkImageSubresourceRange* pRanges) {
  (void)imageLayout;
  if (!commandBuffer || !commandBuffer->recording || !image || !pDepthStencil ||
      rangeCount == 0u || !pRanges) {
    return;
  }
  for (uint32_t i = 0; i < rangeCount; ++i) {
    const auto& r = pRanges[i];
    if ((r.aspectMask != 0u && (r.aspectMask & 0x6u /* DEPTH | STENCIL */) == 0u) ||
        r.levelCount == 0u || r.layerCount == 0u) {
      continue;
    }
    FexGpuVkCmdClearDepthStencilImage pkt{};
    pkt.image_id = image->id;
    pkt.aspect_mask = r.aspectMask;
    pkt.depth = pDepthStencil->depth;
    pkt.stencil = pDepthStencil->stencil;
    pkt.base_mip_level = r.baseMipLevel;
    pkt.base_array_layer = r.baseArrayLayer;
    commandBuffer->Record(FEX_GPU_VK_CMD_CLEAR_DEPTH_STENCIL_IMAGE, pkt);
  }
}

void fex_vkCmdClearAttachments(VkCommandBuffer commandBuffer, uint32_t attachmentCount,
                               const VkClearAttachment* pAttachments, uint32_t rectCount,
                               const VkClearRect* pRects) {
  if (!commandBuffer || !commandBuffer->recording || attachmentCount == 0u || !pAttachments ||
      rectCount == 0u || !pRects) {
    return;
  }
  for (uint32_t a = 0; a < attachmentCount; ++a) {
    const auto& att = pAttachments[a];
    if (att.aspectMask == 0u) {
      continue;
    }
    for (uint32_t r = 0; r < rectCount; ++r) {
      const auto& rc = pRects[r];
      if (rc.layerCount == 0u || rc.rect.extent.width == 0u || rc.rect.extent.height == 0u) {
        continue;
      }
      FexGpuVkCmdClearAttachments pkt{};
      pkt.aspect_mask = att.aspectMask;
      pkt.color_attachment = att.colorAttachment;
      if ((att.aspectMask & 0x1u /* VK_IMAGE_ASPECT_COLOR_BIT */) != 0u) {
        pkt.r = att.clearValue.color.float32[0];
        pkt.g = att.clearValue.color.float32[1];
        pkt.b = att.clearValue.color.float32[2];
        pkt.a = att.clearValue.color.float32[3];
      }
      if ((att.aspectMask & 0x6u /* DEPTH | STENCIL */) != 0u) {
        pkt.depth = att.clearValue.depthStencil.depth;
        pkt.stencil = att.clearValue.depthStencil.stencil;
      }
      pkt.rect_x = rc.rect.offset[0];
      pkt.rect_y = rc.rect.offset[1];
      pkt.rect_w = rc.rect.extent.width;
      pkt.rect_h = rc.rect.extent.height;
      commandBuffer->Record(FEX_GPU_VK_CMD_CLEAR_ATTACHMENTS, pkt);
    }
  }
}

void fex_vkCmdResolveImage(VkCommandBuffer commandBuffer, VkImage srcImage, uint32_t srcImageLayout,
                           VkImage dstImage, uint32_t dstImageLayout, uint32_t regionCount,
                           const VkImageResolve* pRegions) {
  (void)srcImageLayout;
  (void)dstImageLayout;
  if (!commandBuffer || !commandBuffer->recording || regionCount == 0u || !pRegions) {
    return;
  }
  for (uint32_t i = 0; i < regionCount; ++i) {
    const auto& r = pRegions[i];
    FexGpuVkCmdResolveImage pkt{};
    pkt.src_image_id = srcImage ? srcImage->id : 0u;
    pkt.dst_image_id = dstImage ? dstImage->id : 0u;
    pkt.width = r.extent.width;
    pkt.height = r.extent.height;
    pkt.src_x = static_cast<uint32_t>(r.srcOffset.x);
    pkt.src_y = static_cast<uint32_t>(r.srcOffset.y);
    pkt.dst_x = static_cast<uint32_t>(r.dstOffset.x);
    pkt.dst_y = static_cast<uint32_t>(r.dstOffset.y);
    pkt.src_mip_layer = (r.srcSubresource.mipLevel & 0xFFFFu) |
                        ((r.srcSubresource.baseArrayLayer & 0xFFFFu) << 16);
    pkt.dst_mip_layer = (r.dstSubresource.mipLevel & 0xFFFFu) |
                        ((r.dstSubresource.baseArrayLayer & 0xFFFFu) << 16);
    commandBuffer->Record(FEX_GPU_VK_CMD_RESOLVE_IMAGE, pkt);
  }
}

void fex_vkCmdResolveImage2(VkCommandBuffer commandBuffer,
                            const VkResolveImageInfo2* pResolveImageInfo) {
  if (!pResolveImageInfo || pResolveImageInfo->regionCount == 0u || !pResolveImageInfo->pRegions) {
    return;
  }
  std::vector<VkImageResolve> regs(pResolveImageInfo->regionCount);
  for (uint32_t i = 0; i < pResolveImageInfo->regionCount; ++i) {
    const auto& r2 = pResolveImageInfo->pRegions[i];
    regs[i].srcSubresource = r2.srcSubresource;
    regs[i].srcOffset = r2.srcOffset;
    regs[i].dstSubresource = r2.dstSubresource;
    regs[i].dstOffset = r2.dstOffset;
    regs[i].extent = r2.extent;
  }
  fex_vkCmdResolveImage(commandBuffer, pResolveImageInfo->srcImage,
                        pResolveImageInfo->srcImageLayout, pResolveImageInfo->dstImage,
                        pResolveImageInfo->dstImageLayout, pResolveImageInfo->regionCount,
                        regs.data());
}

void fex_vkCmdSetDepthBias(VkCommandBuffer commandBuffer, float depthBiasConstantFactor,
                           float depthBiasClamp, float depthBiasSlopeFactor) {
  if (!commandBuffer || !commandBuffer->recording) {
    return;
  }
  FexGpuVkCmdSetDepthBias pkt{};
  pkt.constant_factor = depthBiasConstantFactor;
  pkt.clamp = depthBiasClamp;
  pkt.slope_factor = depthBiasSlopeFactor;
  commandBuffer->Record(FEX_GPU_VK_CMD_SET_DEPTH_BIAS, pkt);
}

namespace {
std::atomic<uint64_t> g_monotonic_timestamp{1000ull};
} // namespace

VkResult fex_vkCreateQueryPool(VkDevice device, const VkQueryPoolCreateInfo* pCreateInfo,
                               const void* pAllocator, VkQueryPool* pQueryPool) {
  (void)pAllocator;
  if (!device || !pCreateInfo || !pQueryPool) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* qp = new VkQueryPool_T();
  qp->id = device->next_resource_id++;
  qp->query_type = pCreateInfo->queryType;
  qp->query_count = pCreateInfo->queryCount;
  qp->values.assign(pCreateInfo->queryCount, 0ull);
  qp->available.assign(pCreateInfo->queryCount, 0u);
  FexGpuVkCmdQueryOp pkt{};
  pkt.op_kind = 1u;
  pkt.pool_id = qp->id;
  pkt.query_type = qp->query_type;
  pkt.first_query = 0u;
  pkt.query_count = qp->query_count;
  device->Enqueue(FEX_GPU_VK_CMD_QUERY_OP, pkt);
  *pQueryPool = qp;
  return VK_SUCCESS;
}

void fex_vkDestroyQueryPool(VkDevice device, VkQueryPool queryPool, const void* pAllocator) {
  (void)pAllocator;
  if (!queryPool) {
    return;
  }
  if (device) {
    FexGpuVkCmdQueryOp pkt{};
    pkt.op_kind = 2u;
    pkt.pool_id = queryPool->id;
    pkt.query_type = queryPool->query_type;
    pkt.query_count = queryPool->query_count;
    device->Enqueue(FEX_GPU_VK_CMD_QUERY_OP, pkt);
  }
  delete queryPool;
}

void fex_vkResetQueryPool(VkDevice device, VkQueryPool queryPool, uint32_t firstQuery,
                          uint32_t queryCount) {
  (void)device;
  if (!queryPool) {
    return;
  }
  const uint32_t end = std::min<uint32_t>(firstQuery + queryCount, queryPool->query_count);
  for (uint32_t i = firstQuery; i < end; ++i) {
    queryPool->values[i] = 0ull;
    queryPool->available[i] = 0u;
  }
}

void fex_vkCmdResetQueryPool(VkCommandBuffer commandBuffer, VkQueryPool queryPool,
                             uint32_t firstQuery, uint32_t queryCount) {
  if (!queryPool) {
    return;
  }
  fex_vkResetQueryPool(commandBuffer ? commandBuffer->device : nullptr, queryPool, firstQuery,
                       queryCount);
  if (!commandBuffer || !commandBuffer->recording) {
    return;
  }
  FexGpuVkCmdQueryOp pkt{};
  pkt.op_kind = 3u;
  pkt.pool_id = queryPool->id;
  pkt.query_type = queryPool->query_type;
  pkt.first_query = firstQuery;
  pkt.query_count = queryCount;
  commandBuffer->Record(FEX_GPU_VK_CMD_QUERY_OP, pkt);
}

void fex_vkCmdBeginQuery(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query,
                         VkFlags flags) {
  if (!queryPool || !commandBuffer || !commandBuffer->recording) {
    return;
  }
  if (query < queryPool->query_count) {
    queryPool->values[query] = 1ull;
    queryPool->available[query] = 1u;
  }
  FexGpuVkCmdQueryOp pkt{};
  pkt.op_kind = 4u;
  pkt.pool_id = queryPool->id;
  pkt.query_type = queryPool->query_type;
  pkt.first_query = query;
  pkt.query_count = 1u;
  pkt.flags = flags;
  commandBuffer->Record(FEX_GPU_VK_CMD_QUERY_OP, pkt);
}

void fex_vkCmdEndQuery(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query) {
  if (!queryPool || !commandBuffer || !commandBuffer->recording) {
    return;
  }
  if (query < queryPool->query_count) {
    queryPool->values[query] = (queryPool->query_type == 0u) ? 1ull : g_monotonic_timestamp.fetch_add(1000ull);
    queryPool->available[query] = 1u;
  }
  FexGpuVkCmdQueryOp pkt{};
  pkt.op_kind = 5u;
  pkt.pool_id = queryPool->id;
  pkt.query_type = queryPool->query_type;
  pkt.first_query = query;
  pkt.query_count = 1u;
  commandBuffer->Record(FEX_GPU_VK_CMD_QUERY_OP, pkt);
}

void fex_vkCmdWriteTimestamp(VkCommandBuffer commandBuffer, uint32_t pipelineStage,
                             VkQueryPool queryPool, uint32_t query) {
  if (!queryPool || !commandBuffer || !commandBuffer->recording) {
    return;
  }
  if (query < queryPool->query_count) {
    queryPool->values[query] = g_monotonic_timestamp.fetch_add(1000ull);
    queryPool->available[query] = 1u;
  }
  FexGpuVkCmdQueryOp pkt{};
  pkt.op_kind = 6u;
  pkt.pool_id = queryPool->id;
  pkt.query_type = queryPool->query_type;
  pkt.first_query = query;
  pkt.query_count = 1u;
  pkt.flags = pipelineStage;
  commandBuffer->Record(FEX_GPU_VK_CMD_QUERY_OP, pkt);
}

void fex_vkCmdWriteTimestamp2(VkCommandBuffer commandBuffer, uint64_t stage, VkQueryPool queryPool,
                              uint32_t query) {
  fex_vkCmdWriteTimestamp(commandBuffer, static_cast<uint32_t>(stage), queryPool, query);
}

VkResult fex_vkGetQueryPoolResults(VkDevice device, VkQueryPool queryPool, uint32_t firstQuery,
                                   uint32_t queryCount, size_t dataSize, void* pData,
                                   VkDeviceSize stride, VkFlags flags) {
  (void)device;
  if (!queryPool || !pData) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  const bool is_64 = (flags & 0x1u) != 0u;  // VK_QUERY_RESULT_64_BIT
  const bool wait = (flags & 0x2u) != 0u;   // VK_QUERY_RESULT_WAIT_BIT
  const bool with_avail = (flags & 0x4u) != 0u;
  const size_t elem_size = is_64 ? 8u : 4u;
  const uint64_t step64 = stride ? stride : static_cast<uint64_t>(with_avail ? elem_size * 2u : elem_size);
  auto* dst = static_cast<uint8_t*>(pData);
  for (uint32_t i = 0; i < queryCount; ++i) {
    if (i > std::numeric_limits<uint32_t>::max() - firstQuery ||
        (step64 != 0ull && static_cast<uint64_t>(i) > static_cast<uint64_t>(dataSize) / step64)) {
      break;
    }
    const uint32_t idx = firstQuery + i;
    const size_t off = static_cast<size_t>(static_cast<uint64_t>(i) * step64);
    if (elem_size > dataSize - off) {
      break;
    }
    uint64_t val = (idx < queryPool->query_count) ? queryPool->values[idx] : 0ull;
    uint64_t avail = (idx < queryPool->query_count) ? queryPool->available[idx] : 0ull;
    if (wait && avail == 0ull) {
      if (idx < queryPool->query_count) {
        val = (queryPool->query_type == 0u) ? 1ull : g_monotonic_timestamp.fetch_add(1000ull);
        queryPool->values[idx] = val;
        queryPool->available[idx] = 1u;
      }
      avail = 1ull;
    }
    if (is_64) {
      std::memcpy(dst + off, &val, 8u);
      if (with_avail && off + 16u <= dataSize) {
        std::memcpy(dst + off + 8u, &avail, 8u);
      }
    } else {
      const uint32_t v32 = static_cast<uint32_t>(val);
      std::memcpy(dst + off, &v32, 4u);
      if (with_avail && off + 8u <= dataSize) {
        const uint32_t a32 = static_cast<uint32_t>(avail);
        std::memcpy(dst + off + 4u, &a32, 4u);
      }
    }
  }
  return VK_SUCCESS;
}

void fex_vkCmdPushConstants(VkCommandBuffer commandBuffer, VkPipelineLayout layout,
                            VkFlags stageFlags, uint32_t offset, uint32_t size,
                            const void* pValues) {
  if (!commandBuffer || !commandBuffer->device || size == 0 || !pValues) {
    return;
  }
  auto* dev = commandBuffer->device;
  FexGpuVkCmdPushConstants pkt{};
  pkt.layout_id = layout ? layout->id : 0u;
  pkt.stage_flags = stageFlags;
  pkt.dst_offset = offset;
  pkt.data_bytes = size;
  if (commandBuffer->recording) {
    pkt.staging_offset = 0u;
    const size_t rec_off = commandBuffer->Record(FEX_GPU_VK_CMD_PUSH_CONSTANTS, pkt);
    VkCommandBuffer_T::DeferredStagingPatch patch;
    patch.recorded_offset = rec_off;
    patch.staging_field_offset = static_cast<uint32_t>(offsetof(FexGpuVkCmdPushConstants, staging_offset));
    const auto* raw = static_cast<const uint8_t*>(pValues);
    patch.bytes.assign(raw, raw + size);
    commandBuffer->deferred_staging.push_back(std::move(patch));
    return;
  }
  const uint32_t staging_off = dev->AllocStaging(pValues, size);
  if (staging_off == UINT32_MAX) {
    return;
  }
  pkt.staging_offset = staging_off;
  dev->Enqueue(FEX_GPU_VK_CMD_PUSH_CONSTANTS, pkt);
}

void fex_vkCmdUpdateBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer, uint64_t dstOffset,
                           uint64_t dataSize, const void* pData) {
  if (!commandBuffer || !commandBuffer->device || !dstBuffer || dataSize == 0 || !pData ||
      dataSize > std::numeric_limits<uint32_t>::max() ||
      dstOffset > std::numeric_limits<uint32_t>::max()) {
    return;
  }
  auto* dev = commandBuffer->device;
  const uint32_t bytes = static_cast<uint32_t>(dataSize);
  FexGpuVkCmdUploadStaging pkt{};
  pkt.buffer_id = dstBuffer->id;
  pkt.dst_offset = static_cast<uint32_t>(dstOffset);
  pkt.size_bytes = bytes;
  if (dstBuffer->bound_memory && dstBuffer->bound_memory->mapped) {
    const VkDeviceSize mem_off = dstBuffer->bound_offset + dstOffset;
    if (mem_off <= dstBuffer->bound_memory->data.size() &&
        dataSize <= dstBuffer->bound_memory->data.size() - mem_off) {
      std::memcpy(dstBuffer->bound_memory->data.data() + mem_off, pData, bytes);
    }
  }
  if (commandBuffer->recording) {
    pkt.staging_offset = 0u;
    const size_t rec_off = commandBuffer->Record(FEX_GPU_VK_CMD_UPLOAD_STAGING, pkt);
    VkCommandBuffer_T::DeferredStagingPatch patch;
    patch.recorded_offset = rec_off;
    patch.staging_field_offset = static_cast<uint32_t>(offsetof(FexGpuVkCmdUploadStaging, staging_offset));
    const auto* raw = static_cast<const uint8_t*>(pData);
    patch.bytes.assign(raw, raw + bytes);
    commandBuffer->deferred_staging.push_back(std::move(patch));
    return;
  }
  const uint32_t staging_off = dev->AllocStaging(pData, bytes);
  if (staging_off == UINT32_MAX) {
    return;
  }
  pkt.staging_offset = staging_off;
  dev->Enqueue(FEX_GPU_VK_CMD_UPLOAD_STAGING, pkt);
}

static void fex_vkCmdFillBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer,
                                VkDeviceSize dstOffset, VkDeviceSize size, uint32_t data) {
  if (!commandBuffer || !dstBuffer || size == 0u) {
    return;
  }
  uint64_t fill_bytes = size;
  if (dstBuffer->size > 0u) {
    if (dstOffset >= dstBuffer->size) {
      return;
    }
    const uint64_t avail = dstBuffer->size - dstOffset;
    if (size == VK_WHOLE_SIZE || fill_bytes > avail) {
      fill_bytes = avail;
    }
  } else if (size == VK_WHOLE_SIZE) {
    return;
  }
  fill_bytes &= ~uint64_t(3u);
  if (fill_bytes == 0u) {
    return;
  }
  constexpr uint64_t kMaxChunkBytes = 65536u;
  const size_t buf_bytes = static_cast<size_t>(std::min<uint64_t>(fill_bytes, kMaxChunkBytes));
  std::vector<uint32_t> pattern(buf_bytes / sizeof(uint32_t), data);
  for (uint64_t off = 0u; off < fill_bytes; off += buf_bytes) {
    const uint64_t chunk = std::min<uint64_t>(fill_bytes - off, buf_bytes);
    fex_vkCmdUpdateBuffer(commandBuffer, dstBuffer, dstOffset + off, chunk, pattern.data());
  }
}

void fex_vkGetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* pQueueInfo, VkQueue* pQueue) {
  if (!pQueueInfo) {
    if (pQueue) {
      *pQueue = nullptr;
    }
    return;
  }
  fex_vkGetDeviceQueue(device, pQueueInfo->queueFamilyIndex, pQueueInfo->queueIndex, pQueue);
}

uint32_t fex_vkDrainReadbackSyncRanges(VkDevice device, FexVkReadbackSyncRange* pRanges,
                                       uint32_t maxRanges) {
  if (!device || !pRanges || maxRanges == 0u) {
    return 0u;
  }
  std::lock_guard<std::recursive_mutex> lk(device->mu);
  const auto& pending = device->pending_guest_sync_ranges;
  if (pending.empty()) {
    return 0u;
  }
  const uint32_t n = static_cast<uint32_t>(
      std::min<size_t>(pending.size(), static_cast<size_t>(maxRanges)));
  for (uint32_t i = 0u; i < n; ++i) {
    pRanges[i] = pending[i];
  }
  device->pending_guest_sync_ranges.erase(
      device->pending_guest_sync_ranges.begin(),
      device->pending_guest_sync_ranges.begin() + static_cast<std::ptrdiff_t>(n));
  return n;
}

VkDevice fex_vkGetQueueDevice(VkQueue queue) {
  return queue ? queue->device : nullptr;
}

void fex_vkGetPhysicalDeviceMemoryProperties2(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties2* pMemoryProperties) {
  if (!pMemoryProperties) {
    return;
  }
  fex_vkGetPhysicalDeviceMemoryProperties(physicalDevice, &pMemoryProperties->memoryProperties);
}

void fex_vkGetPhysicalDeviceQueueFamilyProperties2(
    VkPhysicalDevice physicalDevice, uint32_t* pQueueFamilyPropertyCount,
    VkQueueFamilyProperties2* pQueueFamilyProperties) {
  if (!pQueueFamilyPropertyCount) {
    return;
  }
  if (!pQueueFamilyProperties) {
    fex_vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, pQueueFamilyPropertyCount,
                                                 nullptr);
    return;
  }
  uint32_t count = *pQueueFamilyPropertyCount;
  std::vector<VkQueueFamilyProperties> raw(count);
  fex_vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &count, raw.data());
  for (uint32_t i = 0; i < count; ++i) {
    pQueueFamilyProperties[i].queueFamilyProperties = raw[i];
  }
  *pQueueFamilyPropertyCount = count;
}

namespace {
void PopulateMemoryRequirements2PNext(void* pNext) {
  struct BaseOut {
    uint32_t sType;
    void* pNext;
  };
  for (void* cur = pNext; cur != nullptr;) {
    auto* base = static_cast<BaseOut*>(cur);
    if (base->sType == 1000127000u /* VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS */) {
      struct DedicatedRequirementsOut {
        uint32_t sType;
        void* pNext;
        uint32_t prefersDedicatedAllocation;
        uint32_t requiresDedicatedAllocation;
      };
      static_assert(sizeof(DedicatedRequirementsOut) == 24, "VkMemoryDedicatedRequirements ABI mismatch");
      auto* out = static_cast<DedicatedRequirementsOut*>(cur);
      out->prefersDedicatedAllocation = 0u;
      out->requiresDedicatedAllocation = 0u;
    }
    cur = base->pNext;
  }
}
} // namespace

VkResult fex_vkGetPhysicalDeviceImageFormatProperties2(
    VkPhysicalDevice physicalDevice, const VkPhysicalDeviceImageFormatInfo2* pImageFormatInfo,
    VkImageFormatProperties2* pImageFormatProperties) {
  if (!pImageFormatProperties) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (pImageFormatInfo && pImageFormatInfo->format != 0u) {
    VkFormatProperties fp{};
    fex_vkGetPhysicalDeviceFormatProperties(physicalDevice, pImageFormatInfo->format, &fp);
    const uint32_t tiling_feats =
        (pImageFormatInfo->tiling == 1u) ? fp.linearTilingFeatures : fp.optimalTilingFeatures;
    if (tiling_feats == 0u) {
      return static_cast<VkResult>(-11); // VK_ERROR_FORMAT_NOT_SUPPORTED
    }
  }
  pImageFormatProperties->imageFormatProperties.maxExtent = {16384u, 16384u, 2048u};
  pImageFormatProperties->imageFormatProperties.maxMipLevels = 15u;
  pImageFormatProperties->imageFormatProperties.maxArrayLayers = 2048u;
  pImageFormatProperties->imageFormatProperties.sampleCounts = 0xFu;
  pImageFormatProperties->imageFormatProperties.maxResourceSize = 1024ull * 1024ull * 1024ull;

  struct BaseOut {
    uint32_t sType;
    void* pNext;
  };
  for (void* cur = pImageFormatProperties->pNext; cur != nullptr;) {
    auto* base = static_cast<BaseOut*>(cur);
    if (base->sType == 1000071001u /* VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES */) {
      struct ExternalImageFormatPropertiesOut {
        uint32_t sType;
        void* pNext;
        uint32_t externalMemoryFeatures;
        uint32_t exportFromImportedHandleTypes;
        uint32_t compatibleHandleTypes;
        uint32_t pad;
      };
      static_assert(sizeof(ExternalImageFormatPropertiesOut) == 32, "VkExternalImageFormatProperties ABI mismatch");
      auto* out = static_cast<ExternalImageFormatPropertiesOut*>(cur);
      out->externalMemoryFeatures = 0u;
      out->exportFromImportedHandleTypes = 0u;
      out->compatibleHandleTypes = 0u;
    } else if (base->sType == 1000156005u /* VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES */) {
      struct YcbcrImageFormatPropertiesOut {
        uint32_t sType;
        void* pNext;
        uint32_t combinedImageSamplerDescriptorCount;
        uint32_t pad;
      };
      static_assert(sizeof(YcbcrImageFormatPropertiesOut) == 24,
                    "VkSamplerYcbcrConversionImageFormatProperties ABI mismatch");
      auto* out = static_cast<YcbcrImageFormatPropertiesOut*>(cur);
      out->combinedImageSamplerDescriptorCount = 1u;
    }
    cur = base->pNext;
  }
  return VK_SUCCESS;
}

void fex_vkGetBufferMemoryRequirements2(VkDevice device,
                                        const VkBufferMemoryRequirementsInfo2* pInfo,
                                        VkMemoryRequirements2* pMemoryRequirements) {
  if (!pInfo || !pMemoryRequirements) {
    return;
  }
  fex_vkGetBufferMemoryRequirements(device, pInfo->buffer,
                                    &pMemoryRequirements->memoryRequirements);
  PopulateMemoryRequirements2PNext(pMemoryRequirements->pNext);
}

void fex_vkGetImageMemoryRequirements2(VkDevice device,
                                       const VkImageMemoryRequirementsInfo2* pInfo,
                                       VkMemoryRequirements2* pMemoryRequirements) {
  if (!pInfo || !pMemoryRequirements) {
    return;
  }
  fex_vkGetImageMemoryRequirements(device, pInfo->image,
                                   &pMemoryRequirements->memoryRequirements);
  PopulateMemoryRequirements2PNext(pMemoryRequirements->pNext);
}

VkResult fex_vkBindBufferMemory2(VkDevice device, uint32_t bindInfoCount,
                                 const VkBindBufferMemoryInfo* pBindInfos) {
  if (!device || (!pBindInfos && bindInfoCount > 0u)) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  for (uint32_t i = 0; i < bindInfoCount; ++i) {
    const VkResult rc = fex_vkBindBufferMemory(device, pBindInfos[i].buffer, pBindInfos[i].memory,
                                               pBindInfos[i].memoryOffset);
    if (rc != VK_SUCCESS) {
      return rc;
    }
  }
  return VK_SUCCESS;
}

VkResult fex_vkBindImageMemory2(VkDevice device, uint32_t bindInfoCount,
                                const VkBindImageMemoryInfo* pBindInfos) {
  if (!device || (!pBindInfos && bindInfoCount > 0u)) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  for (uint32_t i = 0; i < bindInfoCount; ++i) {
    const VkResult rc = fex_vkBindImageMemory(device, pBindInfos[i].image, pBindInfos[i].memory,
                                              pBindInfos[i].memoryOffset);
    if (rc != VK_SUCCESS) {
      return rc;
    }
  }
  return VK_SUCCESS;
}

void fex_vkGetDescriptorSetLayoutSupport(VkDevice device,
                                         const VkDescriptorSetLayoutCreateInfo* pCreateInfo,
                                         VkDescriptorSetLayoutSupport* pSupport) {
  (void)device;
  (void)pCreateInfo;
  if (pSupport) {
    pSupport->supported = VK_TRUE;
  }
}

void fex_vkTrimCommandPool(VkDevice device, VkCommandPool commandPool, VkFlags flags) {
  (void)device;
  (void)commandPool;
  (void)flags;
}

VkResult fex_vkGetPipelineCacheData(VkDevice device, VkPipelineCache pipelineCache,
                                    size_t* pDataSize, void* pData) {
  (void)device;
  (void)pipelineCache;
  if (!pDataSize) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  constexpr size_t kHeaderSize = 32u;
  if (!pData) {
    *pDataSize = kHeaderSize;
    return VK_SUCCESS;
  }
  if (*pDataSize < kHeaderSize) {
    *pDataSize = 0u;
    return 5; // VK_INCOMPLETE
  }
  uint8_t header[kHeaderSize]{};
  const uint32_t words[4] = {32u, 1u, 0x10DEu, 0x2684u};
  std::memcpy(header, words, sizeof(words));
  std::memset(header + 16, 0xFE, 16u);
  std::memcpy(pData, header, kHeaderSize);
  *pDataSize = kHeaderSize;
  return VK_SUCCESS;
}

VkResult fex_vkMergePipelineCaches(VkDevice device, VkPipelineCache dstCache,
                                   uint32_t srcCacheCount, const VkPipelineCache* pSrcCaches) {
  (void)device;
  (void)dstCache;
  (void)srcCacheCount;
  (void)pSrcCaches;
  return VK_SUCCESS;
}

VkResult fex_vkGetFenceStatus(VkDevice device, VkFence fence) {
  if (!device || !fence) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  const VkResult rc = fence->signaled.load(std::memory_order_acquire) ? VK_SUCCESS : 1 /* VK_NOT_READY */;
  if (rc == VK_SUCCESS) {
    SyncDeviceCoherentReadbacks(device);
  }
  if (HostVkDebugEnabled()) {
    static std::atomic<uint32_t> gfs_count{0};
    const uint32_t idx = gfs_count.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 4u) {
      char buf[128];
      const int n = std::snprintf(buf, sizeof(buf),
                                  "[fex-vk-host] vkGetFenceStatus #%u fence=%u rc=%d\n",
                                  idx + 1u, fence->id, static_cast<int>(rc));
      WriteHostVkDebug(buf, n, sizeof(buf));
    }
  }
  return rc;
}

VkResult fex_vkResetDescriptorPool(VkDevice device, VkDescriptorPool descriptorPool,
                                   VkFlags flags) {
  (void)flags;
  FreeDescriptorPoolSets(device, descriptorPool);
  return VK_SUCCESS;
}

void fex_vkGetPhysicalDeviceExternalSemaphoreProperties(
    VkPhysicalDevice physicalDevice,
    const VkPhysicalDeviceExternalSemaphoreInfo* pExternalSemaphoreInfo,
    VkExternalSemaphoreProperties* pExternalSemaphoreProperties) {
  (void)physicalDevice;
  (void)pExternalSemaphoreInfo;
  if (!pExternalSemaphoreProperties) {
    return;
  }
  pExternalSemaphoreProperties->exportFromImportedHandleTypes = 0u;
  pExternalSemaphoreProperties->compatibleHandleTypes = 0u;
  pExternalSemaphoreProperties->externalSemaphoreFeatures = 0u;
}

void fex_vkGetPhysicalDeviceExternalBufferProperties(
    VkPhysicalDevice physicalDevice,
    const VkPhysicalDeviceExternalBufferInfo* pExternalBufferInfo,
    VkExternalBufferProperties* pExternalBufferProperties) {
  (void)physicalDevice;
  (void)pExternalBufferInfo;
  if (!pExternalBufferProperties) {
    return;
  }
  pExternalBufferProperties->externalMemoryProperties.externalMemoryFeatures = 0u;
  pExternalBufferProperties->externalMemoryProperties.exportFromImportedHandleTypes = 0u;
  pExternalBufferProperties->externalMemoryProperties.compatibleHandleTypes = 0u;
}

void fex_vkGetPhysicalDeviceExternalFenceProperties(
    VkPhysicalDevice physicalDevice,
    const VkPhysicalDeviceExternalFenceInfo* pExternalFenceInfo,
    VkExternalFenceProperties* pExternalFenceProperties) {
  (void)physicalDevice;
  (void)pExternalFenceInfo;
  if (!pExternalFenceProperties) {
    return;
  }
  pExternalFenceProperties->exportFromImportedHandleTypes = 0u;
  pExternalFenceProperties->compatibleHandleTypes = 0u;
  pExternalFenceProperties->externalFenceFeatures = 0u;
}

VkResult fex_vkCreateSamplerYcbcrConversion(VkDevice device,
                                            const VkSamplerYcbcrConversionCreateInfo* pCreateInfo,
                                            const void* pAllocator,
                                            VkSamplerYcbcrConversion* pYcbcrConversion) {
  (void)pCreateInfo;
  (void)pAllocator;
  if (!device || !pYcbcrConversion) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto* conv = new VkSamplerYcbcrConversion_T();
  conv->id = device->next_resource_id++;
  *pYcbcrConversion = conv;
  return VK_SUCCESS;
}

void fex_vkDestroySamplerYcbcrConversion(VkDevice device,
                                         VkSamplerYcbcrConversion ycbcrConversion,
                                         const void* pAllocator) {
  (void)device;
  (void)pAllocator;
  delete ycbcrConversion;
}

void fex_vkCmdBindVertexBuffers2(VkCommandBuffer commandBuffer, uint32_t firstBinding,
                                 uint32_t bindingCount, const VkBuffer* pBuffers,
                                 const VkDeviceSize* pOffsets, const VkDeviceSize* pSizes,
                                 const VkDeviceSize* pStrides) {
  (void)pSizes;
  if (commandBuffer && commandBuffer->recording && pStrides && bindingCount > 0u) {
    for (uint32_t i = 0; i < bindingCount; ++i) {
      FexGpuVkCmdSetExtendedDynamicState spkt{};
      spkt.state_kind = 7u; // vertexInputBindingStride
      spkt.value0 = firstBinding + i;
      spkt.value1 = static_cast<uint32_t>(pStrides[i]);
      commandBuffer->Record(FEX_GPU_VK_CMD_SET_EXTENDED_DYNAMIC_STATE, spkt);
    }
  }
  fex_vkCmdBindVertexBuffers(commandBuffer, firstBinding, bindingCount, pBuffers, pOffsets);
}

void fex_vkCmdSetViewportWithCount(VkCommandBuffer commandBuffer, uint32_t viewportCount,
                                   const VkViewport* pViewports) {
  fex_vkCmdSetViewport(commandBuffer, 0u, viewportCount, pViewports);
}

void fex_vkCmdSetScissorWithCount(VkCommandBuffer commandBuffer, uint32_t scissorCount,
                                  const VkRect2D* pScissors) {
  fex_vkCmdSetScissor(commandBuffer, 0u, scissorCount, pScissors);
}

void fex_vkCmdSetPatchControlPointsEXT(VkCommandBuffer commandBuffer, uint32_t patchControlPoints) {
  (void)commandBuffer;
  (void)patchControlPoints;
}

void fex_vkCmdSetRasterizerDiscardEnable(VkCommandBuffer commandBuffer,
                                         VkBool32 rasterizerDiscardEnable) {
  (void)commandBuffer;
  (void)rasterizerDiscardEnable;
}

void fex_vkCmdSetDepthBiasEnable(VkCommandBuffer commandBuffer, VkBool32 depthBiasEnable) {
  (void)commandBuffer;
  (void)depthBiasEnable;
}

void fex_vkCmdSetLogicOpEXT(VkCommandBuffer commandBuffer, uint32_t logicOp) {
  (void)commandBuffer;
  (void)logicOp;
}

void fex_vkCmdSetPrimitiveRestartEnable(VkCommandBuffer commandBuffer,
                                        VkBool32 primitiveRestartEnable) {
  (void)commandBuffer;
  (void)primitiveRestartEnable;
}

PFN_vkVoidFunction fex_vkGetInstanceProcAddr(VkInstance instance, const char* pName) {
  (void)instance;
  if (!pName) {
    return nullptr;
  }
  const std::string_view name(pName);
  if (name == "vkCreateInstance") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateInstance);
  if (name == "vkEnumerateInstanceVersion") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkEnumerateInstanceVersion);
  if (name == "vkDestroyInstance") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyInstance);
  if (name == "vkEnumerateInstanceExtensionProperties") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkEnumerateInstanceExtensionProperties);
  if (name == "vkEnumerateInstanceLayerProperties") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkEnumerateInstanceLayerProperties);
  if (name == "vkEnumeratePhysicalDevices") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkEnumeratePhysicalDevices);
  if (name == "vkEnumeratePhysicalDeviceGroups" || name == "vkEnumeratePhysicalDeviceGroupsKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkEnumeratePhysicalDeviceGroups);
  if (name == "vkEnumerateDeviceExtensionProperties") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkEnumerateDeviceExtensionProperties);
  if (name == "vkEnumerateDeviceLayerProperties") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkEnumerateDeviceLayerProperties);
  if (name == "vkGetPhysicalDeviceProperties") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceProperties);
  if (name == "vkGetPhysicalDeviceFeatures") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceFeatures);
  if (name == "vkGetPhysicalDeviceFormatProperties") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceFormatProperties);
  if (name == "vkGetPhysicalDeviceFeatures2" || name == "vkGetPhysicalDeviceFeatures2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceFeatures2);
  if (name == "vkGetPhysicalDeviceProperties2" || name == "vkGetPhysicalDeviceProperties2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceProperties2);
  if (name == "vkGetPhysicalDeviceFormatProperties2" || name == "vkGetPhysicalDeviceFormatProperties2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceFormatProperties2);
  if (name == "vkGetPhysicalDeviceMemoryProperties2" || name == "vkGetPhysicalDeviceMemoryProperties2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceMemoryProperties2);
  if (name == "vkGetPhysicalDeviceQueueFamilyProperties2" || name == "vkGetPhysicalDeviceQueueFamilyProperties2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceQueueFamilyProperties2);
  if (name == "vkGetPhysicalDeviceImageFormatProperties2" || name == "vkGetPhysicalDeviceImageFormatProperties2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceImageFormatProperties2);
  if (name == "vkGetPhysicalDeviceExternalSemaphoreProperties" || name == "vkGetPhysicalDeviceExternalSemaphorePropertiesKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceExternalSemaphoreProperties);
  if (name == "vkGetPhysicalDeviceExternalBufferProperties" || name == "vkGetPhysicalDeviceExternalBufferPropertiesKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceExternalBufferProperties);
  if (name == "vkGetPhysicalDeviceExternalFenceProperties" || name == "vkGetPhysicalDeviceExternalFencePropertiesKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceExternalFenceProperties);
  if (name == "vkGetPhysicalDeviceQueueFamilyProperties") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceQueueFamilyProperties);
  if (name == "vkGetPhysicalDeviceMemoryProperties") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceMemoryProperties);
  if (name == "vkGetPhysicalDeviceSurfaceSupportKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceSurfaceSupportKHR);
  if (name == "vkGetPhysicalDeviceXcbPresentationSupportKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceXcbPresentationSupportKHR);
  if (name == "vkGetPhysicalDeviceXlibPresentationSupportKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceXlibPresentationSupportKHR);
  if (name == "vkGetPhysicalDeviceWaylandPresentationSupportKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceWaylandPresentationSupportKHR);
  if (name == "vkGetPhysicalDeviceSurfaceCapabilitiesKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
  if (name == "vkGetPhysicalDeviceSurfaceFormatsKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceSurfaceFormatsKHR);
  if (name == "vkGetPhysicalDeviceSurfacePresentModesKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPhysicalDeviceSurfacePresentModesKHR);
  if (name == "vkCreateHeadlessSurfaceEXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateHeadlessSurfaceEXT);
  if (name == "vkCreateXcbSurfaceKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateXcbSurfaceKHR);
  if (name == "vkCreateXlibSurfaceKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateXlibSurfaceKHR);
  if (name == "vkCreateWaylandSurfaceKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateWaylandSurfaceKHR);
  if (name == "vkDestroySurfaceKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroySurfaceKHR);
  if (name == "vkCreateDevice") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateDevice);
  return fex_vkGetDeviceProcAddr(nullptr, pName);
}

PFN_vkVoidFunction fex_vkGetDeviceProcAddr(VkDevice device, const char* pName) {
  (void)device;
  if (!pName) {
    return nullptr;
  }
  const std::string_view name(pName);
  if (name == "vkDestroyDevice") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyDevice);
  if (name == "vkGetDeviceQueue") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetDeviceQueue);
  if (name == "vkCreateSwapchainKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateSwapchainKHR);
  if (name == "vkGetSwapchainImagesKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetSwapchainImagesKHR);
  if (name == "vkAcquireNextImageKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkAcquireNextImageKHR);
  if (name == "vkQueuePresentKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkQueuePresentKHR);
  if (name == "vkCreateShaderModule") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateShaderModule);
  if (name == "vkDestroyShaderModule") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyShaderModule);
  if (name == "vkCreateBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateBuffer);
  if (name == "vkGetBufferMemoryRequirements") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetBufferMemoryRequirements);
  if (name == "vkCreateImage") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateImage);
  if (name == "vkDestroyImage") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyImage);
  if (name == "vkGetImageMemoryRequirements") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetImageMemoryRequirements);
  if (name == "vkBindImageMemory") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkBindImageMemory);
  if (name == "vkCreateImageView") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateImageView);
  if (name == "vkDestroyImageView") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyImageView);
  if (name == "vkCreateSampler") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateSampler);
  if (name == "vkDestroySampler") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroySampler);
  if (name == "vkAllocateMemory") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkAllocateMemory);
  if (name == "vkMapMemory") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkMapMemory);
  if (name == "vkUnmapMemory") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkUnmapMemory);
  if (name == "vkFlushMappedMemoryRanges") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkFlushMappedMemoryRanges);
  if (name == "vkBindBufferMemory") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkBindBufferMemory);
  if (name == "vkCreateDescriptorSetLayout") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateDescriptorSetLayout);
  if (name == "vkDestroyDescriptorSetLayout") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyDescriptorSetLayout);
  if (name == "vkCreateDescriptorPool") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateDescriptorPool);
  if (name == "vkDestroyDescriptorPool") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyDescriptorPool);
  if (name == "vkAllocateDescriptorSets") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkAllocateDescriptorSets);
  if (name == "vkUpdateDescriptorSets") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkUpdateDescriptorSets);
  if (name == "vkCreatePipelineLayout") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreatePipelineLayout);
  if (name == "vkCreateGraphicsPipelines") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateGraphicsPipelines);
  if (name == "vkCreateComputePipelines") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateComputePipelines);
  if (name == "vkCreateCommandPool") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateCommandPool);
  if (name == "vkAllocateCommandBuffers") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkAllocateCommandBuffers);
  if (name == "vkBeginCommandBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkBeginCommandBuffer);
  if (name == "vkCmdBindPipeline") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdBindPipeline);
  if (name == "vkCmdSetViewport") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetViewport);
  if (name == "vkCmdSetScissor") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetScissor);
  if (name == "vkCmdPipelineBarrier") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdPipelineBarrier);
  if (name == "vkCmdCopyBufferToImage") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdCopyBufferToImage);
  if (name == "vkWaitForFences") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkWaitForFences);
  if (name == "vkResetFences") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkResetFences);
  if (name == "vkCreateFence") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateFence);
  if (name == "vkDestroyFence") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyFence);
  if (name == "vkCreateSemaphore") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateSemaphore);
  if (name == "vkDestroySemaphore") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroySemaphore);
  if (name == "vkCreateRenderPass") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateRenderPass);
  if (name == "vkDestroyRenderPass") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyRenderPass);
  if (name == "vkCreateFramebuffer") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateFramebuffer);
  if (name == "vkDestroyFramebuffer") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyFramebuffer);
  if (name == "vkCreatePipelineCache") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreatePipelineCache);
  if (name == "vkDestroyPipelineCache") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyPipelineCache);
  if (name == "vkDestroyPipeline") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyPipeline);
  if (name == "vkDestroyPipelineLayout") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyPipelineLayout);
  if (name == "vkDestroySwapchainKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroySwapchainKHR);
  if (name == "vkDestroyBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyBuffer);
  if (name == "vkCmdPushConstants") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdPushConstants);
  if (name == "vkCmdUpdateBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdUpdateBuffer);
  if (name == "vkCmdFillBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdFillBuffer);
  if (name == "vkGetDeviceQueue2") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetDeviceQueue2);
  if (name == "vkDestroyCommandPool") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyCommandPool);
  if (name == "vkFreeMemory") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkFreeMemory);
  if (name == "vkFreeCommandBuffers") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkFreeCommandBuffers);
  if (name == "vkResetCommandBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkResetCommandBuffer);
  if (name == "vkResetCommandPool") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkResetCommandPool);
  if (name == "vkGetImageSubresourceLayout") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetImageSubresourceLayout);
  if (name == "vkCmdCopyBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdCopyBuffer);
  if (name == "vkCmdCopyImage") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdCopyImage);
  if (name == "vkCmdBlitImage") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdBlitImage);
  if (name == "vkCmdBeginRendering" || name == "vkCmdBeginRenderingKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdBeginRendering);
  if (name == "vkCmdEndRendering" || name == "vkCmdEndRenderingKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdEndRendering);
  if (name == "vkCmdDrawIndirect") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdDrawIndirect);
  if (name == "vkCmdDrawIndexedIndirect") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdDrawIndexedIndirect);
  if (name == "vkCmdDispatchIndirect") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdDispatchIndirect);
  if (name == "vkCmdSetBlendConstants") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetBlendConstants);
  if (name == "vkCmdSetStencilReference") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetStencilReference);
  if (name == "vkGetSemaphoreCounterValue" || name == "vkGetSemaphoreCounterValueKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetSemaphoreCounterValue);
  if (name == "vkSignalSemaphore" || name == "vkSignalSemaphoreKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkSignalSemaphore);
  if (name == "vkWaitSemaphores" || name == "vkWaitSemaphoresKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkWaitSemaphores);
  if (name == "vkCmdSetCullMode" || name == "vkCmdSetCullModeEXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetCullMode);
  if (name == "vkCmdSetFrontFace" || name == "vkCmdSetFrontFaceEXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetFrontFace);
  if (name == "vkCmdSetPrimitiveTopology" || name == "vkCmdSetPrimitiveTopologyEXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetPrimitiveTopology);
  if (name == "vkCmdSetDepthTestEnable" || name == "vkCmdSetDepthTestEnableEXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetDepthTestEnable);
  if (name == "vkCmdSetDepthWriteEnable" || name == "vkCmdSetDepthWriteEnableEXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetDepthWriteEnable);
  if (name == "vkCmdSetDepthCompareOp" || name == "vkCmdSetDepthCompareOpEXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetDepthCompareOp);
  if (name == "vkCmdSetStencilTestEnable" || name == "vkCmdSetStencilTestEnableEXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetStencilTestEnable);
  if (name == "vkCreateDescriptorUpdateTemplate" || name == "vkCreateDescriptorUpdateTemplateKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateDescriptorUpdateTemplate);
  if (name == "vkDestroyDescriptorUpdateTemplate" || name == "vkDestroyDescriptorUpdateTemplateKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyDescriptorUpdateTemplate);
  if (name == "vkUpdateDescriptorSetWithTemplate" || name == "vkUpdateDescriptorSetWithTemplateKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkUpdateDescriptorSetWithTemplate);
  if (name == "vkCmdCopyBufferToImage2" || name == "vkCmdCopyBufferToImage2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdCopyBufferToImage2);
  if (name == "vkCmdCopyBuffer2" || name == "vkCmdCopyBuffer2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdCopyBuffer2);
  if (name == "vkCmdBlitImage2" || name == "vkCmdBlitImage2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdBlitImage2);
  if (name == "vkCmdPipelineBarrier2" || name == "vkCmdPipelineBarrier2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdPipelineBarrier2);
  if (name == "vkQueueSubmit2" || name == "vkQueueSubmit2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkQueueSubmit2);
  if (name == "vkCreateRenderPass2" || name == "vkCreateRenderPass2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateRenderPass2);
  if (name == "vkCmdBeginRenderPass2" || name == "vkCmdBeginRenderPass2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdBeginRenderPass2);
  if (name == "vkCmdNextSubpass2" || name == "vkCmdNextSubpass2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdNextSubpass2);
  if (name == "vkCmdEndRenderPass2" || name == "vkCmdEndRenderPass2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdEndRenderPass2);
  if (name == "vkCmdCopyImageToBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdCopyImageToBuffer);
  if (name == "vkCmdCopyImageToBuffer2" || name == "vkCmdCopyImageToBuffer2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdCopyImageToBuffer2);
  if (name == "vkCmdClearColorImage") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdClearColorImage);
  if (name == "vkCmdClearDepthStencilImage") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdClearDepthStencilImage);
  if (name == "vkCmdClearAttachments") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdClearAttachments);
  if (name == "vkCmdResolveImage") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdResolveImage);
  if (name == "vkCmdResolveImage2" || name == "vkCmdResolveImage2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdResolveImage2);
  if (name == "vkCmdSetDepthBias") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetDepthBias);
  if (name == "vkCreateQueryPool") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateQueryPool);
  if (name == "vkDestroyQueryPool") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroyQueryPool);
  if (name == "vkCmdResetQueryPool") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdResetQueryPool);
  if (name == "vkResetQueryPool" || name == "vkResetQueryPoolEXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkResetQueryPool);
  if (name == "vkCmdBeginQuery") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdBeginQuery);
  if (name == "vkCmdEndQuery") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdEndQuery);
  if (name == "vkCmdWriteTimestamp") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdWriteTimestamp);
  if (name == "vkCmdWriteTimestamp2" || name == "vkCmdWriteTimestamp2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdWriteTimestamp2);
  if (name == "vkGetQueryPoolResults") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetQueryPoolResults);
  if (name == "vkGetBufferMemoryRequirements2" || name == "vkGetBufferMemoryRequirements2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetBufferMemoryRequirements2);
  if (name == "vkGetImageMemoryRequirements2" || name == "vkGetImageMemoryRequirements2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetImageMemoryRequirements2);
  if (name == "vkBindBufferMemory2" || name == "vkBindBufferMemory2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkBindBufferMemory2);
  if (name == "vkBindImageMemory2" || name == "vkBindImageMemory2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkBindImageMemory2);
  if (name == "vkGetDescriptorSetLayoutSupport" || name == "vkGetDescriptorSetLayoutSupportKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetDescriptorSetLayoutSupport);
  if (name == "vkTrimCommandPool" || name == "vkTrimCommandPoolKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkTrimCommandPool);
  if (name == "vkGetPipelineCacheData") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetPipelineCacheData);
  if (name == "vkMergePipelineCaches") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkMergePipelineCaches);
  if (name == "vkGetFenceStatus") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkGetFenceStatus);
  if (name == "vkResetDescriptorPool") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkResetDescriptorPool);
  if (name == "vkCreateSamplerYcbcrConversion" || name == "vkCreateSamplerYcbcrConversionKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCreateSamplerYcbcrConversion);
  if (name == "vkDestroySamplerYcbcrConversion" || name == "vkDestroySamplerYcbcrConversionKHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDestroySamplerYcbcrConversion);
  if (name == "vkCmdBindVertexBuffers2" || name == "vkCmdBindVertexBuffers2EXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdBindVertexBuffers2);
  if (name == "vkCmdSetViewportWithCount" || name == "vkCmdSetViewportWithCountEXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetViewportWithCount);
  if (name == "vkCmdSetScissorWithCount" || name == "vkCmdSetScissorWithCountEXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetScissorWithCount);
  if (name == "vkCmdSetPatchControlPointsEXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetPatchControlPointsEXT);
  if (name == "vkCmdSetRasterizerDiscardEnable" || name == "vkCmdSetRasterizerDiscardEnableEXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetRasterizerDiscardEnable);
  if (name == "vkCmdSetDepthBiasEnable" || name == "vkCmdSetDepthBiasEnableEXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetDepthBiasEnable);
  if (name == "vkCmdSetLogicOpEXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetLogicOpEXT);
  if (name == "vkCmdSetPrimitiveRestartEnable" || name == "vkCmdSetPrimitiveRestartEnableEXT") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdSetPrimitiveRestartEnable);
  if (name == "vkCmdBindDescriptorSets") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdBindDescriptorSets);
  if (name == "vkCmdBeginRenderPass") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdBeginRenderPass);
  if (name == "vkCmdBindVertexBuffers") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdBindVertexBuffers);
  if (name == "vkCmdBindIndexBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdBindIndexBuffer);
  if (name == "vkCmdBindIndexBuffer2" || name == "vkCmdBindIndexBuffer2KHR") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdBindIndexBuffer2);
  if (name == "vkCmdDraw") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdDraw);
  if (name == "vkCmdDrawIndexed") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdDrawIndexed);
  if (name == "vkCmdDispatch") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdDispatch);
  if (name == "vkCmdEndRenderPass") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkCmdEndRenderPass);
  if (name == "vkEndCommandBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkEndCommandBuffer);
  if (name == "vkQueueSubmit") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkQueueSubmit);
  if (name == "vkQueueWaitIdle") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkQueueWaitIdle);
  if (name == "vkDeviceWaitIdle") return reinterpret_cast<PFN_vkVoidFunction>(&fex_vkDeviceWaitIdle);
  return nullptr;
}

} // extern "C"
