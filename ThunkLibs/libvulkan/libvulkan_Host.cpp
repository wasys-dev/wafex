// SPDX-License-Identifier: MIT
#include "VulkanBridgeRuntime.h"
#include "common/Host.h"
#include "FEXWasm/ThunkArguments.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>

#include "thunkgen_host_libvulkan.inl"

namespace {
struct FreeDeleter {
  void operator()(void* p) const noexcept { std::free(p); }
};
template <typename T>
using HostBuf = std::unique_ptr<T[], FreeDeleter>;

template <typename T>
HostBuf<T> AllocHostBuf(size_t count) noexcept {
  if (count == 0 || count > (std::numeric_limits<size_t>::max() / sizeof(T))) {
    return {};
  }
  return HostBuf<T>{static_cast<T*>(std::calloc(count, sizeof(T)))};
}

template <typename T>
struct HostBufArray {
  HostBuf<T>* ptr = nullptr;
  size_t count = 0;
  HostBufArray() noexcept = default;
  HostBufArray(const HostBufArray&) = delete;
  HostBufArray& operator=(const HostBufArray&) = delete;
  HostBufArray(HostBufArray&& o) noexcept : ptr(o.ptr), count(o.count) {
    o.ptr = nullptr;
    o.count = 0;
  }
  HostBufArray& operator=(HostBufArray&& o) noexcept {
    if (this != &o) {
      reset();
      ptr = o.ptr;
      count = o.count;
      o.ptr = nullptr;
      o.count = 0;
    }
    return *this;
  }
  ~HostBufArray() { reset(); }
  void reset() noexcept {
    if (ptr) {
      for (size_t i = 0; i < count; ++i) {
        ptr[i].~HostBuf<T>();
      }
      std::free(ptr);
      ptr = nullptr;
      count = 0;
    }
  }
  explicit operator bool() const noexcept { return ptr != nullptr; }
  HostBuf<T>& operator[](size_t i) noexcept { return ptr[i]; }
};

template <typename T>
HostBufArray<T> AllocHostBufArray(size_t count) noexcept {
  HostBufArray<T> arr;
  if (count == 0 || count > (std::numeric_limits<size_t>::max() / sizeof(HostBuf<T>))) {
    return arr;
  }
  auto* raw = static_cast<HostBuf<T>*>(std::calloc(count, sizeof(HostBuf<T>)));
  if (!raw) {
    return arr;
  }
  for (size_t i = 0; i < count; ++i) {
    new (raw + i) HostBuf<T>();
  }
  arr.ptr = raw;
  arr.count = count;
  return arr;
}

template <typename T, size_t StackCap>
const T* ReadGuestArray(const T* guest_ptr, size_t count, T (&stack_buf)[StackCap],
                        HostBuf<T>& heap_buf) noexcept {
  if (!guest_ptr || count == 0 || count > (std::numeric_limits<size_t>::max() / sizeof(T))) {
    return nullptr;
  }
  T* dst = stack_buf;
  if (count > StackCap) {
    heap_buf = AllocHostBuf<T>(count);
    if (!heap_buf) {
      return nullptr;
    }
    dst = heap_buf.get();
  }
  if (!FEXWasmReadThunkArguments(dst, reinterpret_cast<uint64_t>(guest_ptr), count * sizeof(T))) {
    return nullptr;
  }
  return dst;
}
} // namespace

static VkResult fexfn_impl_libvulkan_fex_vkCreateInstance(const VkInstanceCreateInfo* a, const void* b, VkInstance* c) {
  (void)b;
  if (!c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkInstanceCreateInfo local_ci{};
  VkApplicationInfo local_app{};
  const VkInstanceCreateInfo* ci_ptr = nullptr;
  if (a) {
    if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(a), sizeof(local_ci))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (local_ci.pApplicationInfo) {
      if (!FEXWasmReadThunkArguments(&local_app, reinterpret_cast<uint64_t>(local_ci.pApplicationInfo),
                                     sizeof(local_app))) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      local_ci.pApplicationInfo = &local_app;
    }
    ci_ptr = &local_ci;
  }
  VkInstance local_inst = nullptr;
  const VkResult rc = ::fex_vkCreateInstance(ci_ptr, nullptr, &local_inst);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &local_inst, sizeof(local_inst))) {
    ::fex_vkDestroyInstance(local_inst, nullptr);
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkDestroyInstance(VkInstance a, const void* b) {
  ::fex_vkDestroyInstance(a, b);
}

static VkResult fexfn_impl_libvulkan_fex_vkEnumeratePhysicalDevices(VkInstance a, uint32_t* b, VkPhysicalDevice* c) {
  if (!b) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  uint32_t count = 0;
  if (c) {
    if (!FEXWasmReadThunkArguments(&count, reinterpret_cast<uint64_t>(b), sizeof(count))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    const size_t cap = count;
    auto local_devs = AllocHostBuf<VkPhysicalDevice>(cap);
    if (cap > 0 && !local_devs) {
      return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    const VkResult rc = ::fex_vkEnumeratePhysicalDevices(a, &count, local_devs ? local_devs.get() : nullptr);
    if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(b), &count, sizeof(count))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (count > 0 && cap > 0 &&
        !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), local_devs.get(),
                                 std::min<size_t>(count, cap) * sizeof(VkPhysicalDevice))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    return rc;
  }
  const VkResult rc = ::fex_vkEnumeratePhysicalDevices(a, &count, nullptr);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(b), &count, sizeof(count))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceProperties(VkPhysicalDevice a, VkPhysicalDeviceProperties* b) {
  if (!b) {
    return;
  }
  VkPhysicalDeviceProperties local_props{};
  ::fex_vkGetPhysicalDeviceProperties(a, &local_props);
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(b), &local_props, sizeof(local_props));
}

static void fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice a, uint32_t* b, VkQueueFamilyProperties* c) {
  if (!b) {
    return;
  }
  uint32_t count = 0;
  if (c) {
    if (!FEXWasmReadThunkArguments(&count, reinterpret_cast<uint64_t>(b), sizeof(count))) {
      return;
    }
    const size_t cap = count;
    auto local_props = AllocHostBuf<VkQueueFamilyProperties>(cap);
    if (cap > 0 && !local_props) {
      return;
    }
    ::fex_vkGetPhysicalDeviceQueueFamilyProperties(a, &count, local_props ? local_props.get() : nullptr);
    if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(b), &count, sizeof(count))) {
      return;
    }
    if (count > 0 && cap > 0) {
      (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), local_props.get(),
                                    std::min<size_t>(count, cap) * sizeof(VkQueueFamilyProperties));
    }
    return;
  }
  ::fex_vkGetPhysicalDeviceQueueFamilyProperties(a, &count, nullptr);
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(b), &count, sizeof(count));
}

static void fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice a, VkPhysicalDeviceMemoryProperties* b) {
  if (!b) {
    return;
  }
  VkPhysicalDeviceMemoryProperties local_props{};
  ::fex_vkGetPhysicalDeviceMemoryProperties(a, &local_props);
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(b), &local_props, sizeof(local_props));
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateDevice(VkPhysicalDevice a, const VkDeviceCreateInfo* b, const void* c, VkDevice* d) {
  (void)c;
  if (!d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkDeviceCreateInfo local_ci{};
  const VkDeviceCreateInfo* ci_ptr = nullptr;
  if (b) {
    if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    ci_ptr = &local_ci;
  }
  VkDevice local_dev = nullptr;
  const VkResult rc = ::fex_vkCreateDevice(a, ci_ptr, nullptr, &local_dev);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_dev, sizeof(local_dev))) {
    ::fex_vkDestroyDevice(local_dev, nullptr);
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

namespace {
void RemoveHostGuestMapsForDevice(VkDevice dev);
} // namespace

static void fexfn_impl_libvulkan_fex_vkDestroyDevice(VkDevice a, const void* b) {
  RemoveHostGuestMapsForDevice(a);
  ::fex_vkDestroyDevice(a, b);
}

static void fexfn_impl_libvulkan_fex_vkGetDeviceQueue(VkDevice a, uint32_t b, uint32_t c, VkQueue* d) {
  if (!d) {
    return;
  }
  VkQueue local_queue = nullptr;
  ::fex_vkGetDeviceQueue(a, b, c, &local_queue);
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_queue, sizeof(local_queue));
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateSwapchainKHR(VkDevice a, const VkSwapchainCreateInfoKHR* b, const void* c, VkSwapchainKHR* d) {
  (void)c;
  if (!b || !d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkSwapchainCreateInfoKHR local_ci{};
  if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkSwapchainKHR local_sc = nullptr;
  const VkResult rc = ::fex_vkCreateSwapchainKHR(a, &local_ci, nullptr, &local_sc);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_sc, sizeof(local_sc))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkAcquireNextImageKHR(VkDevice a, VkSwapchainKHR b, uint64_t c, VkSemaphore d, VkFence e, uint32_t* f) {
  if (!f) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  uint32_t local_idx = 0;
  const VkResult rc = ::fex_vkAcquireNextImageKHR(a, b, c, d, e, &local_idx);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(f), &local_idx, sizeof(local_idx))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkQueuePresentKHR(VkQueue a, const VkPresentInfoKHR* b) {
  if (!b) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkPresentInfoKHR local_pi{};
  if (!FEXWasmReadThunkArguments(&local_pi, reinterpret_cast<uint64_t>(b), sizeof(local_pi))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkSwapchainKHR stack_scs[4];
  uint32_t stack_indices[4];
  VkResult stack_results[4];
  HostBuf<VkSwapchainKHR> local_scs;
  HostBuf<uint32_t> local_indices;
  HostBuf<VkResult> local_results;
  VkResult* results_ptr = nullptr;
  const uint64_t guest_results_addr = reinterpret_cast<uint64_t>(local_pi.pResults);
  if (local_pi.swapchainCount > 0) {
    if (local_pi.pSwapchains) {
      const VkSwapchainKHR* scs_ptr =
          ReadGuestArray(local_pi.pSwapchains, local_pi.swapchainCount, stack_scs, local_scs);
      if (!scs_ptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      local_pi.pSwapchains = scs_ptr;
    }
    if (local_pi.pImageIndices) {
      const uint32_t* idx_ptr =
          ReadGuestArray(local_pi.pImageIndices, local_pi.swapchainCount, stack_indices, local_indices);
      if (!idx_ptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      local_pi.pImageIndices = idx_ptr;
    }
    if (guest_results_addr != 0) {
      if (local_pi.swapchainCount <= std::size(stack_results)) {
        results_ptr = stack_results;
      } else {
        local_results = AllocHostBuf<VkResult>(local_pi.swapchainCount);
        if (!local_results) {
          return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        results_ptr = local_results.get();
      }
      for (uint32_t i = 0; i < local_pi.swapchainCount; ++i) {
        results_ptr[i] = VK_ERROR_INITIALIZATION_FAILED;
      }
      local_pi.pResults = results_ptr;
    }
  }
  const VkResult rc = ::fex_vkQueuePresentKHR(a, &local_pi);
  if (guest_results_addr != 0 && results_ptr) {
    (void)FEXWasmWriteThunkResult(guest_results_addr, results_ptr,
                                  local_pi.swapchainCount * sizeof(VkResult));
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateShaderModule(VkDevice a, const VkShaderModuleCreateInfo* b, const void* c, VkShaderModule* d) {
  (void)c;
  if (!b || !d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkShaderModuleCreateInfo local_ci{};
  if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  HostBuf<uint8_t> local_code;
  if (local_ci.codeSize > 0 && local_ci.pCode) {
    local_code = AllocHostBuf<uint8_t>(local_ci.codeSize);
    if (!local_code ||
        !FEXWasmReadThunkArguments(local_code.get(), reinterpret_cast<uint64_t>(local_ci.pCode),
                                   local_ci.codeSize)) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    local_ci.pCode = reinterpret_cast<const uint32_t*>(local_code.get());
  }
  VkShaderModule local_mod = nullptr;
  const VkResult rc = ::fex_vkCreateShaderModule(a, &local_ci, nullptr, &local_mod);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_mod, sizeof(local_mod))) {
    ::fex_vkDestroyShaderModule(a, local_mod, nullptr);
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkDestroyShaderModule(VkDevice a, VkShaderModule b, const void* c) {
  ::fex_vkDestroyShaderModule(a, b, c);
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateBuffer(VkDevice a, const VkBufferCreateInfo* b, const void* c, VkBuffer* d) {
  (void)c;
  if (!b || !d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkBufferCreateInfo local_ci{};
  if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkBuffer local_buf = nullptr;
  const VkResult rc = ::fex_vkCreateBuffer(a, &local_ci, nullptr, &local_buf);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_buf, sizeof(local_buf))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkAllocateMemory(VkDevice a, const VkMemoryAllocateInfo* b, const void* c, VkDeviceMemory* d) {
  (void)c;
  if (!b || !d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkMemoryAllocateInfo local_ai{};
  if (!FEXWasmReadThunkArguments(&local_ai, reinterpret_cast<uint64_t>(b), sizeof(local_ai))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkDeviceMemory local_mem = nullptr;
  const VkResult rc = ::fex_vkAllocateMemory(a, &local_ai, nullptr, &local_mem);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_mem, sizeof(local_mem))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

namespace {
struct HostGuestMapEntry {
  VkDevice device = nullptr;
  VkDeviceMemory memory = nullptr;
  uint64_t guest_ptr = 0;
  VkDeviceSize offset = 0;
  VkDeviceSize size = 0;
  void* host_ptr = nullptr;
  HostGuestMapEntry* next = nullptr;
};
std::mutex g_host_guest_map_mutex;
HostGuestMapEntry* g_host_guest_maps = nullptr;

void RemoveHostGuestMap(VkDeviceMemory mem) {
  while (true) {
    uint64_t guest_ptr = 0;
    VkDeviceSize size = 0;
    {
      std::lock_guard<std::mutex> lk(g_host_guest_map_mutex);
      HostGuestMapEntry** prev = &g_host_guest_maps;
      bool removed = false;
      while (*prev) {
        if ((*prev)->memory == mem) {
          HostGuestMapEntry* dead = *prev;
          *prev = dead->next;
          guest_ptr = dead->guest_ptr;
          size = dead->size;
          std::free(dead);
          removed = true;
          break;
        }
        prev = &(*prev)->next;
      }
      if (!removed) {
        break;
      }
    }
    if (guest_ptr != 0 && size > 0) {
      FEXWasmUntrackGuestDirtyRange(guest_ptr, static_cast<uint64_t>(size));
    }
  }
}

void RemoveHostGuestMapsForDevice(VkDevice dev) {
  if (!dev) {
    return;
  }
  while (true) {
    uint64_t guest_ptr = 0;
    VkDeviceSize size = 0;
    {
      std::lock_guard<std::mutex> lk(g_host_guest_map_mutex);
      HostGuestMapEntry** prev = &g_host_guest_maps;
      bool removed = false;
      while (*prev) {
        if ((*prev)->device == dev) {
          HostGuestMapEntry* dead = *prev;
          *prev = dead->next;
          guest_ptr = dead->guest_ptr;
          size = dead->size;
          std::free(dead);
          removed = true;
          break;
        }
        prev = &(*prev)->next;
      }
      if (!removed) {
        break;
      }
    }
    if (guest_ptr != 0 && size > 0) {
      FEXWasmUntrackGuestDirtyRange(guest_ptr, static_cast<uint64_t>(size));
    }
  }
}

struct HostGuestMapSnapshot {
  VkDevice device = nullptr;
  VkDeviceMemory memory = nullptr;
  uint64_t guest_ptr = 0;
  VkDeviceSize offset = 0;
  VkDeviceSize size = 0;
  void* host_ptr = nullptr;
};

void SyncHostGuestMapRange(const HostGuestMapSnapshot& entry, VkDeviceSize rel_off,
                           VkDeviceSize rel_size) {
  if (!entry.device || !entry.memory || entry.guest_ptr == 0 || !entry.host_ptr ||
      entry.size == 0 || rel_off >= entry.size || rel_size == 0) {
    return;
  }
  if (!::fex_vkMemoryHasBindings(entry.device, entry.memory)) {
    return;
  }
  const VkDeviceSize avail = entry.size - rel_off;
  const VkDeviceSize sync_size =
      (rel_size == VK_WHOLE_SIZE || rel_size > avail) ? avail : rel_size;
  struct DiffUploadCtx {
    const HostGuestMapSnapshot* entry;
    VkDeviceSize rel_off;
  } ctx{&entry, rel_off};
  auto* host_dst = static_cast<uint8_t*>(entry.host_ptr) + rel_off;
  (void)FEXWasmDiffAndCopyGuestMappedRange(
      entry.guest_ptr + rel_off, host_dst, static_cast<size_t>(sync_size),
      +[](std::size_t run_off, std::size_t run_len, void* user) {
        const auto* c = static_cast<const DiffUploadCtx*>(user);
        (void)::fex_vkUploadMappedRangeAlreadyDiffed(
            c->entry->device, c->entry->memory,
            c->entry->offset + c->rel_off + static_cast<VkDeviceSize>(run_off),
            static_cast<VkDeviceSize>(run_len));
      },
      &ctx);
}

void SyncAllHostGuestMaps() {
  HostGuestMapSnapshot stack_maps[32];
  size_t total_count = 0;
  HostBuf<HostGuestMapSnapshot> heap_maps;
  {
    std::lock_guard<std::mutex> lk(g_host_guest_map_mutex);
    for (HostGuestMapEntry* it = g_host_guest_maps; it != nullptr; it = it->next) {
      if (it->device && it->memory && it->guest_ptr != 0 && it->host_ptr && it->size > 0) {
        if (total_count < 32) {
          stack_maps[total_count] = HostGuestMapSnapshot{
              it->device, it->memory, it->guest_ptr, it->offset, it->size, it->host_ptr};
        }
        ++total_count;
      }
    }
    if (total_count > 32) {
      heap_maps = AllocHostBuf<HostGuestMapSnapshot>(total_count);
      if (heap_maps) {
        size_t idx = 0;
        for (HostGuestMapEntry* it = g_host_guest_maps; it != nullptr && idx < total_count;
             it = it->next) {
          if (it->device && it->memory && it->guest_ptr != 0 && it->host_ptr && it->size > 0) {
            heap_maps[idx++] = HostGuestMapSnapshot{
                it->device, it->memory, it->guest_ptr, it->offset, it->size, it->host_ptr};
          }
        }
        total_count = idx;
      } else {
        total_count = 32;
      }
    }
  }
  const HostGuestMapSnapshot* snaps = heap_maps ? heap_maps.get() : stack_maps;
  for (size_t i = 0; i < total_count; ++i) {
    SyncHostGuestMapRange(snaps[i], 0, snaps[i].size);
  }
}

bool SyncHostGuestMapByMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset,
                              VkDeviceSize size) {
  if (!device || !memory || size == 0) {
    return false;
  }
  HostGuestMapSnapshot snap{};
  bool found = false;
  {
    std::lock_guard<std::mutex> lk(g_host_guest_map_mutex);
    for (HostGuestMapEntry* it = g_host_guest_maps; it != nullptr; it = it->next) {
      if (it->memory == memory && it->device == device &&
          it->guest_ptr != 0 && it->host_ptr != nullptr && it->size > 0) {
        snap = HostGuestMapSnapshot{it->device, it->memory, it->guest_ptr,
                                    it->offset, it->size, it->host_ptr};
        found = true;
        break;
      }
    }
  }
  if (!found) {
    return false;
  }
  const VkDeviceSize entry_end = snap.offset + snap.size;
  const VkDeviceSize range_end =
      (size == VK_WHOLE_SIZE || size > entry_end - std::min(offset, entry_end))
          ? entry_end
          : (offset + size);
  const VkDeviceSize clip_start = std::max(snap.offset, offset);
  const VkDeviceSize clip_end = std::min(entry_end, range_end);
  if (clip_end > clip_start) {
    SyncHostGuestMapRange(snap, clip_start - snap.offset, clip_end - clip_start);
  }
  return true;
}

void SyncHostGuestMapsForDevice(VkDevice dev) {
  if (!dev) {
    return;
  }
  static constexpr uint32_t kBatchCap = 64u;
  FexVkReadbackSyncRange ranges[kBatchCap];
  while (true) {
    const uint32_t count = ::fex_vkDrainReadbackSyncRanges(dev, ranges, kBatchCap);
    if (count == 0u) {
      break;
    }
    for (uint32_t i = 0u; i < count; ++i) {
      const FexVkReadbackSyncRange& r = ranges[i];
      if (!r.memory || r.size == 0u) {
        continue;
      }
      HostGuestMapEntry match{};
      bool found = false;
      {
        std::lock_guard<std::mutex> lk(g_host_guest_map_mutex);
        for (HostGuestMapEntry* it = g_host_guest_maps; it != nullptr; it = it->next) {
          if (it->memory == r.memory && it->device == dev &&
              it->guest_ptr != 0 && it->host_ptr != nullptr && it->size > 0) {
            match = *it;
            found = true;
            break;
          }
        }
      }
      if (!found) {
        continue;
      }
      const VkDeviceSize entry_end = match.offset + match.size;
      const VkDeviceSize range_end =
          (r.size > std::numeric_limits<VkDeviceSize>::max() - r.offset)
              ? std::numeric_limits<VkDeviceSize>::max()
              : (r.offset + r.size);
      const VkDeviceSize clip_start = std::max(match.offset, r.offset);
      const VkDeviceSize clip_end = std::min(entry_end, range_end);
      if (clip_end <= clip_start) {
        continue;
      }
      const size_t rel = static_cast<size_t>(clip_start - match.offset);
      const size_t len = static_cast<size_t>(clip_end - clip_start);
      (void)FEXWasmWriteThunkResult(match.guest_ptr + rel,
                                    static_cast<const uint8_t*>(match.host_ptr) + rel,
                                    len);
    }
    if (count < kBatchCap) {
      break;
    }
  }
}
} // namespace

static VkResult fexfn_impl_libvulkan_fex_vkMapMemory(VkDevice a, VkDeviceMemory b, VkDeviceSize c, VkDeviceSize d, VkFlags e, void** f) {
  if (!f) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  uint64_t guest_ptr = 0;
  (void)FEXWasmReadThunkArguments(&guest_ptr, reinterpret_cast<uint64_t>(f), sizeof(guest_ptr));
  void* local_ptr = nullptr;
  const VkResult rc = ::fex_vkMapMemory(a, b, c, d, e, &local_ptr);
  if (rc != VK_SUCCESS) {
    return rc;
  }
  if ((e & 0x80000000u) != 0u) {
    if (guest_ptr != 0 && local_ptr != nullptr && d > 0 && d != VK_WHOLE_SIZE) {
      if (!FEXWasmWriteThunkResult(guest_ptr, local_ptr, static_cast<size_t>(d))) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
    }
    return VK_SUCCESS;
  }
  if (guest_ptr != 0 && local_ptr != nullptr && d > 0 && d != VK_WHOLE_SIZE) {
    uint64_t old_guest_ptr = 0;
    VkDeviceSize old_size = 0;
    bool registered = false;
    {
      std::lock_guard<std::mutex> lk(g_host_guest_map_mutex);
      bool updated = false;
      for (HostGuestMapEntry* entry = g_host_guest_maps; entry != nullptr; entry = entry->next) {
        if (entry->memory == b) {
          old_guest_ptr = entry->guest_ptr;
          old_size = entry->size;
          entry->device = a;
          entry->guest_ptr = guest_ptr;
          entry->offset = c;
          entry->size = d;
          entry->host_ptr = local_ptr;
          updated = true;
          registered = true;
          break;
        }
      }
      if (!updated) {
        auto* node = static_cast<HostGuestMapEntry*>(std::calloc(1, sizeof(HostGuestMapEntry)));
        if (node) {
          node->device = a;
          node->memory = b;
          node->guest_ptr = guest_ptr;
          node->offset = c;
          node->size = d;
          node->host_ptr = local_ptr;
          node->next = g_host_guest_maps;
          g_host_guest_maps = node;
          registered = true;
        }
      }
    }
    (void)FEXWasmWriteThunkResult(guest_ptr, local_ptr, static_cast<size_t>(d));
    if (old_guest_ptr != 0 && old_size > 0 &&
        (old_guest_ptr != guest_ptr || old_size != d)) {
      FEXWasmUntrackGuestDirtyRange(old_guest_ptr, static_cast<uint64_t>(old_size));
    }
    if (registered && (old_guest_ptr != guest_ptr || old_size != d)) {
      FEXWasmTrackGuestDirtyRange(guest_ptr, static_cast<uint64_t>(d));
    }
  }
  if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(f), &local_ptr, sizeof(local_ptr))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkUnmapMemory(VkDevice a, VkDeviceMemory b) {
  SyncHostGuestMapByMemory(a, b, 0, VK_WHOLE_SIZE);
  RemoveHostGuestMap(b);
  ::fex_vkUnmapMemory(a, b);
}

static VkResult fexfn_impl_libvulkan_fex_vkFlushMappedMemoryRanges(VkDevice a, uint32_t b, const VkMappedMemoryRange* c) {
  if (b > 0 && !c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (b == 0) {
    return ::fex_vkFlushMappedMemoryRanges(a, 0, nullptr);
  }
  VkMappedMemoryRange stack_ranges[16];
  HostBuf<VkMappedMemoryRange> heap_ranges;
  const VkMappedMemoryRange* ranges_ptr = ReadGuestArray(c, b, stack_ranges, heap_ranges);
  if (!ranges_ptr) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkMappedMemoryRange stack_unsynced[16];
  HostBuf<VkMappedMemoryRange> heap_unsynced;
  VkMappedMemoryRange* unsynced_ptr = stack_unsynced;
  if (b > 16) {
    heap_unsynced = AllocHostBuf<VkMappedMemoryRange>(b);
    if (!heap_unsynced) {
      return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    unsynced_ptr = heap_unsynced.get();
  }
  uint32_t unsynced_count = 0;
  for (uint32_t i = 0; i < b; ++i) {
    const VkMappedMemoryRange& r = ranges_ptr[i];
    if (!SyncHostGuestMapByMemory(a, r.memory, r.offset, r.size)) {
      unsynced_ptr[unsynced_count++] = r;
    }
  }
  if (unsynced_count == 0) {
    return VK_SUCCESS;
  }
  return ::fex_vkFlushMappedMemoryRanges(a, unsynced_count, unsynced_ptr);
}

static VkResult fexfn_impl_libvulkan_fex_vkUploadMappedRange(VkDevice a, VkDeviceMemory b, VkDeviceSize c, VkDeviceSize d, const void* e) {
  if (d == 0) {
    return ::fex_vkUploadMappedRange(a, b, c, 0, nullptr);
  }
  if (!e || d == VK_WHOLE_SIZE) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  constexpr VkDeviceSize kChunk = 256ull * 1024ull;
  uint8_t stack_src[32768];
  HostBuf<uint8_t> heap_src;
  uint8_t* src_buf = stack_src;
  if (d > sizeof(stack_src)) {
    const size_t buf_sz = static_cast<size_t>(std::min(d, kChunk));
    heap_src.reset(static_cast<uint8_t*>(std::malloc(buf_sz)));
    if (!heap_src) {
      return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    src_buf = heap_src.get();
  }
  for (VkDeviceSize off = 0; off < d;) {
    const VkDeviceSize chunk = std::min(d - off, kChunk);
    if (!FEXWasmReadThunkArguments(src_buf, reinterpret_cast<uint64_t>(e) + off,
                                   static_cast<size_t>(chunk))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    const VkResult rc = ::fex_vkUploadMappedRange(a, b, c + off, chunk, src_buf);
    if (rc != VK_SUCCESS) {
      return rc;
    }
    off += chunk;
  }
  return VK_SUCCESS;
}

static VkResult fexfn_impl_libvulkan_fex_vkBindBufferMemory(VkDevice a, VkBuffer b, VkDeviceMemory c, VkDeviceSize d) {
  return ::fex_vkBindBufferMemory(a, b, c, d);
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateDescriptorSetLayout(VkDevice a, const VkDescriptorSetLayoutCreateInfo* b, const void* c, VkDescriptorSetLayout* d) {
  (void)c;
  if (!b || !d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkDescriptorSetLayoutCreateInfo local_ci{};
  if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  HostBuf<VkDescriptorSetLayoutBinding> local_bindings;
  if (local_ci.bindingCount > 0 && local_ci.pBindings) {
    local_bindings = AllocHostBuf<VkDescriptorSetLayoutBinding>(local_ci.bindingCount);
    if (!local_bindings ||
        !FEXWasmReadThunkArguments(local_bindings.get(), reinterpret_cast<uint64_t>(local_ci.pBindings),
                                   static_cast<size_t>(local_ci.bindingCount) * sizeof(VkDescriptorSetLayoutBinding))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    local_ci.pBindings = local_bindings.get();
  }
  VkDescriptorSetLayout local_layout = nullptr;
  const VkResult rc = ::fex_vkCreateDescriptorSetLayout(a, &local_ci, nullptr, &local_layout);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_layout, sizeof(local_layout))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkDestroyDescriptorSetLayout(VkDevice a, VkDescriptorSetLayout b, const void* c) {
  (void)c;
  ::fex_vkDestroyDescriptorSetLayout(a, b, nullptr);
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateDescriptorPool(VkDevice a, const VkDescriptorPoolCreateInfo* b, const void* c, VkDescriptorPool* d) {
  (void)c;
  if (!b || !d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkDescriptorPoolCreateInfo local_ci{};
  if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  HostBuf<VkDescriptorPoolSize> local_sizes;
  if (local_ci.poolSizeCount > 0 && local_ci.pPoolSizes) {
    local_sizes = AllocHostBuf<VkDescriptorPoolSize>(local_ci.poolSizeCount);
    if (!local_sizes ||
        !FEXWasmReadThunkArguments(local_sizes.get(), reinterpret_cast<uint64_t>(local_ci.pPoolSizes),
                                   static_cast<size_t>(local_ci.poolSizeCount) * sizeof(VkDescriptorPoolSize))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    local_ci.pPoolSizes = local_sizes.get();
  }
  VkDescriptorPool local_pool = nullptr;
  const VkResult rc = ::fex_vkCreateDescriptorPool(a, &local_ci, nullptr, &local_pool);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_pool, sizeof(local_pool))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkDestroyDescriptorPool(VkDevice a, VkDescriptorPool b, const void* c) {
  (void)c;
  ::fex_vkDestroyDescriptorPool(a, b, nullptr);
}

static VkResult fexfn_impl_libvulkan_fex_vkAllocateDescriptorSets(VkDevice a, const VkDescriptorSetAllocateInfo* b, VkDescriptorSet* c) {
  if (!b || !c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkDescriptorSetAllocateInfo local_ai{};
  if (!FEXWasmReadThunkArguments(&local_ai, reinterpret_cast<uint64_t>(b), sizeof(local_ai))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  HostBuf<VkDescriptorSetLayout> local_layouts;
  if (local_ai.descriptorSetCount > 0 && local_ai.pSetLayouts) {
    local_layouts = AllocHostBuf<VkDescriptorSetLayout>(local_ai.descriptorSetCount);
    if (!local_layouts ||
        !FEXWasmReadThunkArguments(local_layouts.get(), reinterpret_cast<uint64_t>(local_ai.pSetLayouts),
                                   static_cast<size_t>(local_ai.descriptorSetCount) * sizeof(VkDescriptorSetLayout))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    local_ai.pSetLayouts = local_layouts.get();
  }
  auto local_sets = AllocHostBuf<VkDescriptorSet>(local_ai.descriptorSetCount);
  if (local_ai.descriptorSetCount > 0 && !local_sets) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  const VkResult rc = ::fex_vkAllocateDescriptorSets(a, &local_ai, local_sets ? local_sets.get() : nullptr);
  if (rc == VK_SUCCESS && local_ai.descriptorSetCount > 0 && local_sets &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), local_sets.get(),
                               static_cast<size_t>(local_ai.descriptorSetCount) * sizeof(VkDescriptorSet))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkUpdateDescriptorSets(VkDevice a, uint32_t b, const VkWriteDescriptorSet* c, uint32_t d, const void* e) {
  (void)d;
  (void)e;
  if (b == 0 || !c) {
    return;
  }
  auto local_writes = AllocHostBuf<VkWriteDescriptorSet>(b);
  if (!local_writes ||
      !FEXWasmReadThunkArguments(local_writes.get(), reinterpret_cast<uint64_t>(c),
                                 static_cast<size_t>(b) * sizeof(VkWriteDescriptorSet))) {
    return;
  }
  auto buf_storage = std::make_unique<HostBuf<VkDescriptorBufferInfo>[]>(b);
  auto img_storage = std::make_unique<HostBuf<VkDescriptorImageInfo>[]>(b);
  if (!buf_storage || !img_storage) {
    return;
  }
  for (uint32_t i = 0; i < b; ++i) {
    const uint32_t dt = local_writes[i].descriptorType;
    const bool is_buffer_desc = (dt == 6u || dt == 7u || dt == 8u || dt == 9u);
    const bool is_image_desc = (dt == 0u || dt == 1u || dt == 2u || dt == 3u || dt == 10u);
    if (is_buffer_desc && local_writes[i].pBufferInfo && local_writes[i].descriptorCount > 0) {
      buf_storage[i] = AllocHostBuf<VkDescriptorBufferInfo>(local_writes[i].descriptorCount);
      if (!buf_storage[i] ||
          !FEXWasmReadThunkArguments(buf_storage[i].get(),
                                     reinterpret_cast<uint64_t>(local_writes[i].pBufferInfo),
                                     static_cast<size_t>(local_writes[i].descriptorCount) * sizeof(VkDescriptorBufferInfo))) {
        return;
      }
      local_writes[i].pBufferInfo = buf_storage[i].get();
    } else {
      local_writes[i].pBufferInfo = nullptr;
    }
    if (is_image_desc && local_writes[i].pImageInfo && local_writes[i].descriptorCount > 0) {
      img_storage[i] = AllocHostBuf<VkDescriptorImageInfo>(local_writes[i].descriptorCount);
      if (!img_storage[i] ||
          !FEXWasmReadThunkArguments(img_storage[i].get(),
                                     reinterpret_cast<uint64_t>(local_writes[i].pImageInfo),
                                     static_cast<size_t>(local_writes[i].descriptorCount) * sizeof(VkDescriptorImageInfo))) {
        return;
      }
      local_writes[i].pImageInfo = img_storage[i].get();
    } else {
      local_writes[i].pImageInfo = nullptr;
    }
  }
  ::fex_vkUpdateDescriptorSets(a, b, local_writes.get(), 0, nullptr);
}

static VkResult fexfn_impl_libvulkan_fex_vkCreatePipelineLayout(VkDevice a, const VkPipelineLayoutCreateInfo* b, const void* c, VkPipelineLayout* d) {
  (void)c;
  if (!b || !d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkPipelineLayoutCreateInfo local_ci{};
  if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  HostBuf<VkDescriptorSetLayout> local_set_layouts;
  if (local_ci.setLayoutCount > 0 && local_ci.pSetLayouts) {
    local_set_layouts = AllocHostBuf<VkDescriptorSetLayout>(local_ci.setLayoutCount);
    if (!local_set_layouts ||
        !FEXWasmReadThunkArguments(local_set_layouts.get(),
                                   reinterpret_cast<uint64_t>(local_ci.pSetLayouts),
                                   static_cast<size_t>(local_ci.setLayoutCount) * sizeof(VkDescriptorSetLayout))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    local_ci.pSetLayouts = local_set_layouts.get();
  }
  VkPipelineLayout local_layout = nullptr;
  const VkResult rc = ::fex_vkCreatePipelineLayout(a, &local_ci, nullptr, &local_layout);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_layout, sizeof(local_layout))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateGraphicsPipelines(VkDevice a, void* b, uint32_t c, const VkGraphicsPipelineCreateInfo* d, const void* e, VkPipeline* f) {
  (void)e;
  if (!d || !f || c == 0) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto local_cis = AllocHostBuf<VkGraphicsPipelineCreateInfo>(c);
  if (!local_cis ||
      !FEXWasmReadThunkArguments(local_cis.get(), reinterpret_cast<uint64_t>(d),
                                 static_cast<size_t>(c) * sizeof(VkGraphicsPipelineCreateInfo))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  uint32_t total_stages = 0;
  for (uint32_t i = 0; i < c; ++i) {
    total_stages += local_cis[i].stageCount;
  }
  auto stage_storage = std::make_unique<HostBuf<VkPipelineShaderStageCreateInfo>[]>(c);
  auto spec_info_storage = std::make_unique<HostBuf<VkSpecializationInfo>[]>(total_stages ? total_stages : 1u);
  auto spec_entry_storage = std::make_unique<HostBuf<VkSpecializationMapEntry>[]>(total_stages ? total_stages : 1u);
  auto spec_data_storage = std::make_unique<HostBuf<uint8_t>[]>(total_stages ? total_stages : 1u);
  uint32_t spec_idx = 0;
  auto copy_spec_info = [&](VkPipelineShaderStageCreateInfo& st) -> bool {
    if (!st.pSpecializationInfo) {
      return true;
    }
    auto local_spec = AllocHostBuf<VkSpecializationInfo>(1);
    if (!local_spec ||
        !FEXWasmReadThunkArguments(local_spec.get(), reinterpret_cast<uint64_t>(st.pSpecializationInfo),
                                   sizeof(VkSpecializationInfo))) {
      return false;
    }
    auto* sp = local_spec.get();
    if (sp->mapEntryCount == 0 || !sp->pMapEntries ||
        sp->dataSize == 0 || !sp->pData ||
        sp->mapEntryCount > 256u || sp->dataSize > 65536u) {
      st.pSpecializationInfo = nullptr;
      return true;
    }
    auto local_entries = AllocHostBuf<VkSpecializationMapEntry>(sp->mapEntryCount);
    auto local_data = AllocHostBuf<uint8_t>(sp->dataSize);
    if (!local_entries || !local_data ||
        !FEXWasmReadThunkArguments(local_entries.get(),
                                   reinterpret_cast<uint64_t>(sp->pMapEntries),
                                   static_cast<size_t>(sp->mapEntryCount) *
                                       sizeof(VkSpecializationMapEntry)) ||
        !FEXWasmReadThunkArguments(local_data.get(), reinterpret_cast<uint64_t>(sp->pData),
                                   sp->dataSize)) {
      return false;
    }
    sp->pMapEntries = local_entries.get();
    sp->pData = local_data.get();
    st.pSpecializationInfo = sp;
    spec_info_storage[spec_idx] = std::move(local_spec);
    spec_entry_storage[spec_idx] = std::move(local_entries);
    spec_data_storage[spec_idx] = std::move(local_data);
    ++spec_idx;
    return true;
  };
  struct FexVkHostMultisampleStateCreateInfo {
    uint32_t sType;
    const void* pNext;
    uint32_t flags;
    uint32_t rasterizationSamples;
    uint32_t sampleShadingEnable;
    float minSampleShading;
    const uint32_t* pSampleMask;
    uint32_t alphaToCoverageEnable;
    uint32_t alphaToOneEnable;
  };
  static_assert(sizeof(FexVkHostMultisampleStateCreateInfo) == 48,
                "FexVkHostMultisampleStateCreateInfo ABI mismatch");
  auto vi_storage = std::make_unique<HostBuf<VkPipelineVertexInputStateCreateInfo>[]>(c);
  auto vb_storage = std::make_unique<HostBuf<VkVertexInputBindingDescription>[]>(c);
  auto va_storage = std::make_unique<HostBuf<VkVertexInputAttributeDescription>[]>(c);
  auto rs_storage = std::make_unique<HostBuf<VkPipelineRasterizationStateCreateInfo>[]>(c);
  auto ds_storage = std::make_unique<HostBuf<VkPipelineDepthStencilStateCreateInfo>[]>(c);
  auto ia_storage = std::make_unique<HostBuf<VkPipelineInputAssemblyStateCreateInfo>[]>(c);
  auto ms_storage = std::make_unique<HostBuf<FexVkHostMultisampleStateCreateInfo>[]>(c);
  auto cb_storage = std::make_unique<HostBuf<VkPipelineColorBlendStateCreateInfo>[]>(c);
  auto cba_storage = std::make_unique<HostBuf<VkPipelineColorBlendAttachmentState>[]>(c);
  if (!stage_storage || !vi_storage || !vb_storage || !va_storage || !rs_storage || !ds_storage ||
      !ia_storage || !ms_storage || !cb_storage || !cba_storage) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  for (uint32_t i = 0; i < c; ++i) {
    if (local_cis[i].stageCount > 0 && local_cis[i].pStages) {
      stage_storage[i] = AllocHostBuf<VkPipelineShaderStageCreateInfo>(local_cis[i].stageCount);
      if (!stage_storage[i] ||
          !FEXWasmReadThunkArguments(stage_storage[i].get(),
                                     reinterpret_cast<uint64_t>(local_cis[i].pStages),
                                     local_cis[i].stageCount * sizeof(VkPipelineShaderStageCreateInfo))) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      local_cis[i].pStages = stage_storage[i].get();
      for (uint32_t s = 0; s < local_cis[i].stageCount; ++s) {
        if (!copy_spec_info(stage_storage[i][s])) {
          return VK_ERROR_INITIALIZATION_FAILED;
        }
      }
    }
    if (local_cis[i].pVertexInputState) {
      vi_storage[i] = AllocHostBuf<VkPipelineVertexInputStateCreateInfo>(1);
      if (!vi_storage[i] ||
          !FEXWasmReadThunkArguments(vi_storage[i].get(),
                                     reinterpret_cast<uint64_t>(local_cis[i].pVertexInputState),
                                     sizeof(VkPipelineVertexInputStateCreateInfo))) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      auto* vi = vi_storage[i].get();
      if (vi->vertexBindingDescriptionCount > 0 && vi->pVertexBindingDescriptions) {
        vb_storage[i] = AllocHostBuf<VkVertexInputBindingDescription>(vi->vertexBindingDescriptionCount);
        if (!vb_storage[i] ||
            !FEXWasmReadThunkArguments(vb_storage[i].get(),
                                       reinterpret_cast<uint64_t>(vi->pVertexBindingDescriptions),
                                       static_cast<size_t>(vi->vertexBindingDescriptionCount) * sizeof(VkVertexInputBindingDescription))) {
          return VK_ERROR_INITIALIZATION_FAILED;
        }
        vi->pVertexBindingDescriptions = vb_storage[i].get();
      }
      if (vi->vertexAttributeDescriptionCount > 0 && vi->pVertexAttributeDescriptions) {
        va_storage[i] = AllocHostBuf<VkVertexInputAttributeDescription>(vi->vertexAttributeDescriptionCount);
        if (!va_storage[i] ||
            !FEXWasmReadThunkArguments(va_storage[i].get(),
                                       reinterpret_cast<uint64_t>(vi->pVertexAttributeDescriptions),
                                       static_cast<size_t>(vi->vertexAttributeDescriptionCount) * sizeof(VkVertexInputAttributeDescription))) {
          return VK_ERROR_INITIALIZATION_FAILED;
        }
        vi->pVertexAttributeDescriptions = va_storage[i].get();
      }
      local_cis[i].pVertexInputState = vi;
    }
    if (local_cis[i].pRasterizationState) {
      rs_storage[i] = AllocHostBuf<VkPipelineRasterizationStateCreateInfo>(1);
      if (!rs_storage[i] ||
          !FEXWasmReadThunkArguments(rs_storage[i].get(),
                                     reinterpret_cast<uint64_t>(local_cis[i].pRasterizationState),
                                     sizeof(VkPipelineRasterizationStateCreateInfo))) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      local_cis[i].pRasterizationState = rs_storage[i].get();
    }
    if (local_cis[i].pDepthStencilState) {
      ds_storage[i] = AllocHostBuf<VkPipelineDepthStencilStateCreateInfo>(1);
      if (!ds_storage[i] ||
          !FEXWasmReadThunkArguments(ds_storage[i].get(),
                                     reinterpret_cast<uint64_t>(local_cis[i].pDepthStencilState),
                                     sizeof(VkPipelineDepthStencilStateCreateInfo))) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      local_cis[i].pDepthStencilState = ds_storage[i].get();
    }
    if (local_cis[i].pInputAssemblyState) {
      ia_storage[i] = AllocHostBuf<VkPipelineInputAssemblyStateCreateInfo>(1);
      if (!ia_storage[i] ||
          !FEXWasmReadThunkArguments(ia_storage[i].get(),
                                     reinterpret_cast<uint64_t>(local_cis[i].pInputAssemblyState),
                                     sizeof(VkPipelineInputAssemblyStateCreateInfo))) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      local_cis[i].pInputAssemblyState = ia_storage[i].get();
    }
    if (local_cis[i].pMultisampleState) {
      ms_storage[i] = AllocHostBuf<FexVkHostMultisampleStateCreateInfo>(1);
      if (!ms_storage[i] ||
          !FEXWasmReadThunkArguments(ms_storage[i].get(),
                                     reinterpret_cast<uint64_t>(local_cis[i].pMultisampleState),
                                     sizeof(FexVkHostMultisampleStateCreateInfo))) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      auto* ms = ms_storage[i].get();
      ms->pNext = nullptr;
      ms->pSampleMask = nullptr;
      local_cis[i].pMultisampleState = ms;
    }
    if (local_cis[i].pColorBlendState) {
      cb_storage[i] = AllocHostBuf<VkPipelineColorBlendStateCreateInfo>(1);
      if (!cb_storage[i] ||
          !FEXWasmReadThunkArguments(cb_storage[i].get(),
                                     reinterpret_cast<uint64_t>(local_cis[i].pColorBlendState),
                                     sizeof(VkPipelineColorBlendStateCreateInfo))) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      auto* cb = cb_storage[i].get();
      if (cb->attachmentCount > 0 && cb->pAttachments) {
        cba_storage[i] = AllocHostBuf<VkPipelineColorBlendAttachmentState>(cb->attachmentCount);
        if (!cba_storage[i] ||
            !FEXWasmReadThunkArguments(cba_storage[i].get(),
                                       reinterpret_cast<uint64_t>(cb->pAttachments),
                                       static_cast<size_t>(cb->attachmentCount) * sizeof(VkPipelineColorBlendAttachmentState))) {
          return VK_ERROR_INITIALIZATION_FAILED;
        }
        cb->pAttachments = cba_storage[i].get();
      }
      local_cis[i].pColorBlendState = cb;
    }
  }
  auto local_pipes = AllocHostBuf<VkPipeline>(c);
  if (!local_pipes) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  const VkResult rc = ::fex_vkCreateGraphicsPipelines(a, b, c, local_cis.get(), nullptr, local_pipes.get());
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(f), local_pipes.get(),
                               static_cast<size_t>(c) * sizeof(VkPipeline))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateComputePipelines(VkDevice a, void* b, uint32_t c, const VkComputePipelineCreateInfo* d, const void* e, VkPipeline* f) {
  (void)e;
  if (!d || !f || c == 0) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto local_cis = AllocHostBuf<VkComputePipelineCreateInfo>(c);
  if (!local_cis ||
      !FEXWasmReadThunkArguments(local_cis.get(), reinterpret_cast<uint64_t>(d),
                                 static_cast<size_t>(c) * sizeof(VkComputePipelineCreateInfo))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto local_pipes = AllocHostBuf<VkPipeline>(c);
  if (!local_pipes) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  auto spec_info_storage = std::make_unique<HostBuf<VkSpecializationInfo>[]>(c);
  auto spec_entry_storage = std::make_unique<HostBuf<VkSpecializationMapEntry>[]>(c);
  auto spec_data_storage = std::make_unique<HostBuf<uint8_t>[]>(c);
  for (uint32_t i = 0; i < c; ++i) {
    if (!local_cis[i].stage.pSpecializationInfo) {
      continue;
    }
    auto local_spec = AllocHostBuf<VkSpecializationInfo>(1);
    if (!local_spec ||
        !FEXWasmReadThunkArguments(
            local_spec.get(), reinterpret_cast<uint64_t>(local_cis[i].stage.pSpecializationInfo),
            sizeof(VkSpecializationInfo))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    auto* sp = local_spec.get();
    if (sp->mapEntryCount == 0 || !sp->pMapEntries ||
        sp->dataSize == 0 || !sp->pData ||
        sp->mapEntryCount > 256u || sp->dataSize > 65536u) {
      local_cis[i].stage.pSpecializationInfo = nullptr;
      continue;
    }
    auto local_entries = AllocHostBuf<VkSpecializationMapEntry>(sp->mapEntryCount);
    auto local_data = AllocHostBuf<uint8_t>(sp->dataSize);
    if (!local_entries || !local_data ||
        !FEXWasmReadThunkArguments(local_entries.get(),
                                   reinterpret_cast<uint64_t>(sp->pMapEntries),
                                   static_cast<size_t>(sp->mapEntryCount) *
                                       sizeof(VkSpecializationMapEntry)) ||
        !FEXWasmReadThunkArguments(local_data.get(), reinterpret_cast<uint64_t>(sp->pData),
                                   sp->dataSize)) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    sp->pMapEntries = local_entries.get();
    sp->pData = local_data.get();
    local_cis[i].stage.pSpecializationInfo = sp;
    spec_info_storage[i] = std::move(local_spec);
    spec_entry_storage[i] = std::move(local_entries);
    spec_data_storage[i] = std::move(local_data);
  }
  const VkResult rc = ::fex_vkCreateComputePipelines(a, b, c, local_cis.get(), nullptr, local_pipes.get());
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(f), local_pipes.get(),
                               static_cast<size_t>(c) * sizeof(VkPipeline))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateCommandPool(VkDevice a, const VkCommandPoolCreateInfo* b, const void* c, VkCommandPool* d) {
  (void)c;
  if (!b || !d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkCommandPoolCreateInfo local_ci{};
  if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkCommandPool local_pool = nullptr;
  const VkResult rc = ::fex_vkCreateCommandPool(a, &local_ci, nullptr, &local_pool);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_pool, sizeof(local_pool))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkAllocateCommandBuffers(VkDevice a, const VkCommandBufferAllocateInfo* b, VkCommandBuffer* c) {
  if (!b || !c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkCommandBufferAllocateInfo local_ai{};
  if (!FEXWasmReadThunkArguments(&local_ai, reinterpret_cast<uint64_t>(b), sizeof(local_ai))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkCommandBuffer stack_cbs[16];
  HostBuf<VkCommandBuffer> heap_cbs;
  VkCommandBuffer* cbs_ptr = nullptr;
  if (local_ai.commandBufferCount > 0) {
    if (local_ai.commandBufferCount <= 16u) {
      cbs_ptr = stack_cbs;
    } else {
      heap_cbs = AllocHostBuf<VkCommandBuffer>(local_ai.commandBufferCount);
      if (!heap_cbs) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
      }
      cbs_ptr = heap_cbs.get();
    }
  }
  const VkResult rc = ::fex_vkAllocateCommandBuffers(a, &local_ai, cbs_ptr);
  if (rc == VK_SUCCESS && local_ai.commandBufferCount > 0 && cbs_ptr &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), cbs_ptr,
                               local_ai.commandBufferCount * sizeof(VkCommandBuffer))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkBeginCommandBuffer(VkCommandBuffer a, const VkCommandBufferBeginInfo* b) {
  VkCommandBufferBeginInfo local_bi{};
  const VkCommandBufferBeginInfo* bi_ptr = nullptr;
  if (b) {
    if (!FEXWasmReadThunkArguments(&local_bi, reinterpret_cast<uint64_t>(b), sizeof(local_bi))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    bi_ptr = &local_bi;
  }
  return ::fex_vkBeginCommandBuffer(a, bi_ptr);
}

static void fexfn_impl_libvulkan_fex_vkCmdBindPipeline(VkCommandBuffer a, uint32_t b, VkPipeline c) {
  ::fex_vkCmdBindPipeline(a, b, c);
}

static void fexfn_impl_libvulkan_fex_vkCmdBindDescriptorSets(VkCommandBuffer a, uint32_t b, VkPipelineLayout c, uint32_t d, uint32_t e, const VkDescriptorSet* f, uint32_t g, const uint32_t* h) {
  if (!f || e == 0) {
    return;
  }
  VkDescriptorSet stack_sets[16];
  HostBuf<VkDescriptorSet> heap_sets;
  const VkDescriptorSet* sets_ptr = ReadGuestArray(f, e, stack_sets, heap_sets);
  if (!sets_ptr) {
    return;
  }
  uint32_t stack_offsets[16];
  HostBuf<uint32_t> heap_offsets;
  const uint32_t* offsets_ptr = nullptr;
  if (g > 0 && h) {
    offsets_ptr = ReadGuestArray(h, g, stack_offsets, heap_offsets);
    if (!offsets_ptr) {
      return;
    }
  }
  ::fex_vkCmdBindDescriptorSets(a, b, c, d, e, sets_ptr, g, offsets_ptr);
}

static void fexfn_impl_libvulkan_fex_vkCmdBeginRenderPass(VkCommandBuffer a, const VkRenderPassBeginInfo* b, uint32_t c) {
  if (!b) {
    return;
  }
  VkRenderPassBeginInfo local_rp{};
  if (!FEXWasmReadThunkArguments(&local_rp, reinterpret_cast<uint64_t>(b), sizeof(local_rp))) {
    return;
  }
  VkClearValue stack_clears[16];
  HostBuf<VkClearValue> heap_clears;
  if (local_rp.clearValueCount > 0 && local_rp.pClearValues) {
    const VkClearValue* clears_ptr =
        ReadGuestArray(local_rp.pClearValues, local_rp.clearValueCount, stack_clears, heap_clears);
    if (!clears_ptr) {
      return;
    }
    local_rp.pClearValues = clears_ptr;
  }
  ::fex_vkCmdBeginRenderPass(a, &local_rp, c);
}

static void fexfn_impl_libvulkan_fex_vkCmdBindVertexBuffers(VkCommandBuffer a, uint32_t b, uint32_t c, const VkBuffer* d, const VkDeviceSize* e) {
  if (!d || c == 0) {
    return;
  }
  VkBuffer stack_bufs[16];
  HostBuf<VkBuffer> heap_bufs;
  const VkBuffer* bufs_ptr = ReadGuestArray(d, c, stack_bufs, heap_bufs);
  if (!bufs_ptr) {
    return;
  }
  VkDeviceSize stack_offsets[16];
  HostBuf<VkDeviceSize> heap_offsets;
  const VkDeviceSize* off_ptr = nullptr;
  if (e) {
    off_ptr = ReadGuestArray(e, c, stack_offsets, heap_offsets);
    if (!off_ptr) {
      return;
    }
  }
  ::fex_vkCmdBindVertexBuffers(a, b, c, bufs_ptr, off_ptr);
}

static void fexfn_impl_libvulkan_fex_vkCmdBindIndexBuffer(VkCommandBuffer a, VkBuffer b, VkDeviceSize c, uint32_t d) {
  ::fex_vkCmdBindIndexBuffer(a, b, c, d);
}

static void fexfn_impl_libvulkan_fex_vkCmdDraw(VkCommandBuffer a, uint32_t b, uint32_t c, uint32_t d, uint32_t e) {
  ::fex_vkCmdDraw(a, b, c, d, e);
}

static void fexfn_impl_libvulkan_fex_vkCmdDrawIndexed(VkCommandBuffer a, uint32_t b, uint32_t c, uint32_t d, int32_t e, uint32_t f) {
  ::fex_vkCmdDrawIndexed(a, b, c, d, e, f);
}

static void fexfn_impl_libvulkan_fex_vkCmdDispatch(VkCommandBuffer a, uint32_t b, uint32_t c, uint32_t d) {
  ::fex_vkCmdDispatch(a, b, c, d);
}

static void fexfn_impl_libvulkan_fex_vkCmdEndRenderPass(VkCommandBuffer a) {
  ::fex_vkCmdEndRenderPass(a);
}

static VkResult fexfn_impl_libvulkan_fex_vkEndCommandBuffer(VkCommandBuffer a) {
  return ::fex_vkEndCommandBuffer(a);
}

static VkResult fexfn_impl_libvulkan_fex_vkQueueSubmit(VkQueue a, uint32_t b, const VkSubmitInfo* c, VkFence d) {
  if (b > 0 && !c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  SyncAllHostGuestMaps();
  if (b == 0) {
    return ::fex_vkQueueSubmit(a, 0, nullptr, d);
  }
  if (b == 1) {
    VkSubmitInfo sub{};
    if (!FEXWasmReadThunkArguments(&sub, reinterpret_cast<uint64_t>(c), sizeof(sub))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkCommandBuffer stack_cbs[8];
    HostBuf<VkCommandBuffer> heap_cbs;
    if (sub.commandBufferCount > 0 && sub.pCommandBuffers) {
      const VkCommandBuffer* ptr = ReadGuestArray(sub.pCommandBuffers, sub.commandBufferCount, stack_cbs, heap_cbs);
      if (!ptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      sub.pCommandBuffers = ptr;
    }
    VkSemaphore stack_waits[8];
    HostBuf<VkSemaphore> heap_waits;
    if (sub.waitSemaphoreCount > 0 && sub.pWaitSemaphores) {
      const VkSemaphore* ptr = ReadGuestArray(sub.pWaitSemaphores, sub.waitSemaphoreCount, stack_waits, heap_waits);
      if (!ptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      sub.pWaitSemaphores = ptr;
    }
    VkSemaphore stack_sigs[8];
    HostBuf<VkSemaphore> heap_sigs;
    if (sub.signalSemaphoreCount > 0 && sub.pSignalSemaphores) {
      const VkSemaphore* ptr = ReadGuestArray(sub.pSignalSemaphores, sub.signalSemaphoreCount, stack_sigs, heap_sigs);
      if (!ptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      sub.pSignalSemaphores = ptr;
    }
    VkTimelineSemaphoreSubmitInfo ts{};
    uint64_t stack_wait_vals[8];
    HostBuf<uint64_t> heap_wait_vals;
    uint64_t stack_sig_vals[8];
    HostBuf<uint64_t> heap_sig_vals;
    const void* next_ptr = sub.pNext;
    sub.pNext = nullptr;
    while (next_ptr) {
      struct BaseHdr {
        uint32_t sType;
        const void* pNext;
      } hdr{};
      if (!FEXWasmReadThunkArguments(&hdr, reinterpret_cast<uint64_t>(next_ptr), sizeof(hdr))) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      if (hdr.sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) {
        if (!FEXWasmReadThunkArguments(&ts, reinterpret_cast<uint64_t>(next_ptr), sizeof(ts))) {
          return VK_ERROR_INITIALIZATION_FAILED;
        }
        ts.pNext = nullptr;
        if (ts.waitSemaphoreValueCount > 0 && ts.pWaitSemaphoreValues) {
          const uint64_t* ptr = ReadGuestArray(ts.pWaitSemaphoreValues, ts.waitSemaphoreValueCount, stack_wait_vals, heap_wait_vals);
          if (!ptr) {
            return VK_ERROR_INITIALIZATION_FAILED;
          }
          ts.pWaitSemaphoreValues = ptr;
        } else {
          ts.pWaitSemaphoreValues = nullptr;
        }
        if (ts.signalSemaphoreValueCount > 0 && ts.pSignalSemaphoreValues) {
          const uint64_t* ptr = ReadGuestArray(ts.pSignalSemaphoreValues, ts.signalSemaphoreValueCount, stack_sig_vals, heap_sig_vals);
          if (!ptr) {
            return VK_ERROR_INITIALIZATION_FAILED;
          }
          ts.pSignalSemaphoreValues = ptr;
        } else {
          ts.pSignalSemaphoreValues = nullptr;
        }
        sub.pNext = &ts;
        break;
      }
      next_ptr = hdr.pNext;
    }
    return ::fex_vkQueueSubmit(a, 1, &sub, d);
  }
  HostBuf<VkSubmitInfo> local_subs;
  HostBufArray<VkCommandBuffer> local_cbs;
  HostBufArray<VkSemaphore> local_waits;
  HostBufArray<VkSemaphore> local_sigs;
  HostBuf<VkTimelineSemaphoreSubmitInfo> local_ts;
  HostBufArray<uint64_t> local_wait_vals;
  HostBufArray<uint64_t> local_sig_vals;
  local_subs = AllocHostBuf<VkSubmitInfo>(b);
    local_cbs = AllocHostBufArray<VkCommandBuffer>(b);
    local_waits = AllocHostBufArray<VkSemaphore>(b);
    local_sigs = AllocHostBufArray<VkSemaphore>(b);
    local_ts = AllocHostBuf<VkTimelineSemaphoreSubmitInfo>(b);
    local_wait_vals = AllocHostBufArray<uint64_t>(b);
    local_sig_vals = AllocHostBufArray<uint64_t>(b);
    if (!local_subs || !local_cbs || !local_waits || !local_sigs || !local_ts ||
        !local_wait_vals || !local_sig_vals ||
        !FEXWasmReadThunkArguments(local_subs.get(), reinterpret_cast<uint64_t>(c),
                                   static_cast<size_t>(b) * sizeof(VkSubmitInfo))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    for (uint32_t s = 0; s < b; ++s) {
      if (local_subs[s].commandBufferCount > 0 && local_subs[s].pCommandBuffers) {
        local_cbs[s] = AllocHostBuf<VkCommandBuffer>(local_subs[s].commandBufferCount);
        if (!local_cbs[s] ||
            !FEXWasmReadThunkArguments(local_cbs[s].get(),
                                       reinterpret_cast<uint64_t>(local_subs[s].pCommandBuffers),
                                       local_subs[s].commandBufferCount * sizeof(VkCommandBuffer))) {
          return VK_ERROR_INITIALIZATION_FAILED;
        }
        local_subs[s].pCommandBuffers = local_cbs[s].get();
      }
      if (local_subs[s].waitSemaphoreCount > 0 && local_subs[s].pWaitSemaphores) {
        local_waits[s] = AllocHostBuf<VkSemaphore>(local_subs[s].waitSemaphoreCount);
        if (!local_waits[s] ||
            !FEXWasmReadThunkArguments(local_waits[s].get(),
                                       reinterpret_cast<uint64_t>(local_subs[s].pWaitSemaphores),
                                       local_subs[s].waitSemaphoreCount * sizeof(VkSemaphore))) {
          return VK_ERROR_INITIALIZATION_FAILED;
        }
        local_subs[s].pWaitSemaphores = local_waits[s].get();
      }
      if (local_subs[s].signalSemaphoreCount > 0 && local_subs[s].pSignalSemaphores) {
        local_sigs[s] = AllocHostBuf<VkSemaphore>(local_subs[s].signalSemaphoreCount);
        if (!local_sigs[s] ||
            !FEXWasmReadThunkArguments(local_sigs[s].get(),
                                       reinterpret_cast<uint64_t>(local_subs[s].pSignalSemaphores),
                                       local_subs[s].signalSemaphoreCount * sizeof(VkSemaphore))) {
          return VK_ERROR_INITIALIZATION_FAILED;
        }
        local_subs[s].pSignalSemaphores = local_sigs[s].get();
      }
      const void* next_ptr = local_subs[s].pNext;
      local_subs[s].pNext = nullptr;
      while (next_ptr) {
        struct BaseHdr {
          uint32_t sType;
          const void* pNext;
        } hdr{};
        if (!FEXWasmReadThunkArguments(&hdr, reinterpret_cast<uint64_t>(next_ptr), sizeof(hdr))) {
          return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (hdr.sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) {
          if (!FEXWasmReadThunkArguments(&local_ts[s], reinterpret_cast<uint64_t>(next_ptr),
                                         sizeof(VkTimelineSemaphoreSubmitInfo))) {
            return VK_ERROR_INITIALIZATION_FAILED;
          }
          local_ts[s].pNext = nullptr;
          if (local_ts[s].waitSemaphoreValueCount > 0 && local_ts[s].pWaitSemaphoreValues) {
            local_wait_vals[s] = AllocHostBuf<uint64_t>(local_ts[s].waitSemaphoreValueCount);
            if (!local_wait_vals[s] ||
                !FEXWasmReadThunkArguments(local_wait_vals[s].get(),
                                           reinterpret_cast<uint64_t>(local_ts[s].pWaitSemaphoreValues),
                                           local_ts[s].waitSemaphoreValueCount * sizeof(uint64_t))) {
              return VK_ERROR_INITIALIZATION_FAILED;
            }
            local_ts[s].pWaitSemaphoreValues = local_wait_vals[s].get();
          } else {
            local_ts[s].pWaitSemaphoreValues = nullptr;
          }
          if (local_ts[s].signalSemaphoreValueCount > 0 && local_ts[s].pSignalSemaphoreValues) {
            local_sig_vals[s] = AllocHostBuf<uint64_t>(local_ts[s].signalSemaphoreValueCount);
            if (!local_sig_vals[s] ||
                !FEXWasmReadThunkArguments(local_sig_vals[s].get(),
                                           reinterpret_cast<uint64_t>(local_ts[s].pSignalSemaphoreValues),
                                           local_ts[s].signalSemaphoreValueCount * sizeof(uint64_t))) {
              return VK_ERROR_INITIALIZATION_FAILED;
            }
            local_ts[s].pSignalSemaphoreValues = local_sig_vals[s].get();
          } else {
            local_ts[s].pSignalSemaphoreValues = nullptr;
          }
          local_subs[s].pNext = &local_ts[s];
          break;
        }
        next_ptr = hdr.pNext;
      }
    }
  return ::fex_vkQueueSubmit(a, b, local_subs ? local_subs.get() : nullptr, d);
}

static VkResult fexfn_impl_libvulkan_fex_vkQueueWaitIdle(VkQueue a) {
  const VkResult rc = ::fex_vkQueueWaitIdle(a);
  if (rc == VK_SUCCESS) {
    SyncHostGuestMapsForDevice(::fex_vkGetQueueDevice(a));
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkDeviceWaitIdle(VkDevice a) {
  const VkResult rc = ::fex_vkDeviceWaitIdle(a);
  if (rc == VK_SUCCESS) {
    SyncHostGuestMapsForDevice(a);
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkEnumerateInstanceExtensionProperties(const char* a, uint32_t* b, VkExtensionProperties* c) {
  (void)a;
  if (!b) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  uint32_t count = 0;
  if (!FEXWasmReadThunkArguments(&count, reinterpret_cast<uint64_t>(b), sizeof(count))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (!c) {
    const VkResult rc = ::fex_vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
    if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(b), &count, sizeof(count))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    return rc;
  }
  auto local_props = AllocHostBuf<VkExtensionProperties>(count);
  if (count > 0 && !local_props) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  const VkResult rc = ::fex_vkEnumerateInstanceExtensionProperties(nullptr, &count, local_props ? local_props.get() : nullptr);
  if ((rc == VK_SUCCESS || rc == VK_INCOMPLETE)) {
    if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(b), &count, sizeof(count))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (count > 0 && local_props &&
        !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), local_props.get(),
                                 static_cast<size_t>(count) * sizeof(VkExtensionProperties))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkEnumerateInstanceLayerProperties(uint32_t* a, VkLayerProperties* b) {
  if (!a) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  uint32_t count = 0;
  if (!FEXWasmReadThunkArguments(&count, reinterpret_cast<uint64_t>(a), sizeof(count))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  const VkResult rc = ::fex_vkEnumerateInstanceLayerProperties(&count, b ? nullptr : nullptr);
  if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(a), &count, sizeof(count))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkEnumerateDeviceExtensionProperties(VkPhysicalDevice a, const char* b, uint32_t* c, VkExtensionProperties* d) {
  (void)b;
  if (!c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  uint32_t count = 0;
  if (!FEXWasmReadThunkArguments(&count, reinterpret_cast<uint64_t>(c), sizeof(count))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (!d) {
    const VkResult rc = ::fex_vkEnumerateDeviceExtensionProperties(a, nullptr, &count, nullptr);
    if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &count, sizeof(count))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    return rc;
  }
  auto local_props = AllocHostBuf<VkExtensionProperties>(count);
  if (count > 0 && !local_props) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  const VkResult rc = ::fex_vkEnumerateDeviceExtensionProperties(a, nullptr, &count, local_props ? local_props.get() : nullptr);
  if ((rc == VK_SUCCESS || rc == VK_INCOMPLETE)) {
    if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &count, sizeof(count))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (count > 0 && local_props &&
        !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), local_props.get(),
                                 static_cast<size_t>(count) * sizeof(VkExtensionProperties))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceFeatures(VkPhysicalDevice a, VkPhysicalDeviceFeatures* b) {
  if (!b) {
    return;
  }
  VkPhysicalDeviceFeatures local_f{};
  ::fex_vkGetPhysicalDeviceFeatures(a, &local_f);
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(b), &local_f, sizeof(local_f));
}

static VkResult fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice a, uint32_t b, VkSurfaceKHR c, VkBool32* d) {
  if (!d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkBool32 supported = VK_FALSE;
  const VkResult rc = ::fex_vkGetPhysicalDeviceSurfaceSupportKHR(a, b, c, &supported);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &supported, sizeof(supported))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice a, VkSurfaceKHR b, VkSurfaceCapabilitiesKHR* c) {
  if (!c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkSurfaceCapabilitiesKHR local_caps{};
  const VkResult rc = ::fex_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(a, b, &local_caps);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &local_caps, sizeof(local_caps))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice a, VkSurfaceKHR b, uint32_t* c, VkSurfaceFormatKHR* d) {
  if (!c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  uint32_t count = 0;
  if (!FEXWasmReadThunkArguments(&count, reinterpret_cast<uint64_t>(c), sizeof(count))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (!d) {
    const VkResult rc = ::fex_vkGetPhysicalDeviceSurfaceFormatsKHR(a, b, &count, nullptr);
    if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &count, sizeof(count))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    return rc;
  }
  auto local_fmts = AllocHostBuf<VkSurfaceFormatKHR>(count);
  if (count > 0 && !local_fmts) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  const VkResult rc = ::fex_vkGetPhysicalDeviceSurfaceFormatsKHR(a, b, &count, local_fmts ? local_fmts.get() : nullptr);
  if (rc == VK_SUCCESS || rc == VK_INCOMPLETE) {
    if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &count, sizeof(count))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (count > 0 && local_fmts &&
        !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), local_fmts.get(),
                                 static_cast<size_t>(count) * sizeof(VkSurfaceFormatKHR))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice a, VkSurfaceKHR b, uint32_t* c, uint32_t* d) {
  if (!c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  uint32_t count = 0;
  if (!FEXWasmReadThunkArguments(&count, reinterpret_cast<uint64_t>(c), sizeof(count))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (!d) {
    const VkResult rc = ::fex_vkGetPhysicalDeviceSurfacePresentModesKHR(a, b, &count, nullptr);
    if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &count, sizeof(count))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    return rc;
  }
  auto local_modes = AllocHostBuf<uint32_t>(count);
  if (count > 0 && !local_modes) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  const VkResult rc = ::fex_vkGetPhysicalDeviceSurfacePresentModesKHR(a, b, &count, local_modes ? local_modes.get() : nullptr);
  if (rc == VK_SUCCESS || rc == VK_INCOMPLETE) {
    if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &count, sizeof(count))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (count > 0 && local_modes &&
        !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), local_modes.get(),
                                 static_cast<size_t>(count) * sizeof(uint32_t))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateHeadlessSurfaceEXT(VkInstance a, const VkHeadlessSurfaceCreateInfoEXT* b, const void* c, VkSurfaceKHR* d) {
  (void)b;
  (void)c;
  if (!d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkSurfaceKHR local_s = nullptr;
  const VkResult rc = ::fex_vkCreateHeadlessSurfaceEXT(a, nullptr, nullptr, &local_s);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_s, sizeof(local_s))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateXcbSurfaceKHR(VkInstance a, const VkXcbSurfaceCreateInfoKHR* b, const void* c, VkSurfaceKHR* d) {
  (void)b;
  (void)c;
  if (!d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkSurfaceKHR local_s = nullptr;
  const VkResult rc = ::fex_vkCreateXcbSurfaceKHR(a, nullptr, nullptr, &local_s);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_s, sizeof(local_s))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateXlibSurfaceKHR(VkInstance a, const VkXlibSurfaceCreateInfoKHR* b, const void* c, VkSurfaceKHR* d) {
  (void)b;
  (void)c;
  if (!d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkSurfaceKHR local_s = nullptr;
  const VkResult rc = ::fex_vkCreateXlibSurfaceKHR(a, nullptr, nullptr, &local_s);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_s, sizeof(local_s))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateWaylandSurfaceKHR(VkInstance a, const VkWaylandSurfaceCreateInfoKHR* b, const void* c, VkSurfaceKHR* d) {
  (void)b;
  (void)c;
  if (!d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkSurfaceKHR local_s = nullptr;
  const VkResult rc = ::fex_vkCreateWaylandSurfaceKHR(a, nullptr, nullptr, &local_s);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_s, sizeof(local_s))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkDestroySurfaceKHR(VkInstance a, VkSurfaceKHR b, const void* c) {
  (void)c;
  ::fex_vkDestroySurfaceKHR(a, b, nullptr);
}

static VkResult fexfn_impl_libvulkan_fex_vkGetSwapchainImagesKHR(VkDevice a, VkSwapchainKHR b, uint32_t* c, VkImage* d) {
  if (!c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  uint32_t count = 0;
  if (!FEXWasmReadThunkArguments(&count, reinterpret_cast<uint64_t>(c), sizeof(count))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (!d) {
    const VkResult rc = ::fex_vkGetSwapchainImagesKHR(a, b, &count, nullptr);
    if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &count, sizeof(count))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    return rc;
  }
  auto local_imgs = AllocHostBuf<VkImage>(count);
  if (count > 0 && !local_imgs) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  const VkResult rc = ::fex_vkGetSwapchainImagesKHR(a, b, &count, local_imgs ? local_imgs.get() : nullptr);
  if (rc == VK_SUCCESS || rc == VK_INCOMPLETE) {
    if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &count, sizeof(count))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (count > 0 && local_imgs &&
        !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), local_imgs.get(),
                                 static_cast<size_t>(count) * sizeof(VkImage))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateImage(VkDevice a, const VkImageCreateInfo* b, const void* c, VkImage* d) {
  (void)c;
  if (!b || !d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkImageCreateInfo local_ci{};
  if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkImage local_img = nullptr;
  const VkResult rc = ::fex_vkCreateImage(a, &local_ci, nullptr, &local_img);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_img, sizeof(local_img))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkDestroyImage(VkDevice a, VkImage b, const void* c) {
  (void)c;
  ::fex_vkDestroyImage(a, b, nullptr);
}

static void fexfn_impl_libvulkan_fex_vkGetImageMemoryRequirements(VkDevice a, VkImage b, VkMemoryRequirements* c) {
  if (!c) {
    return;
  }
  VkMemoryRequirements local_req{};
  ::fex_vkGetImageMemoryRequirements(a, b, &local_req);
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &local_req, sizeof(local_req));
}

static VkResult fexfn_impl_libvulkan_fex_vkBindImageMemory(VkDevice a, VkImage b, VkDeviceMemory c, VkDeviceSize d) {
  return ::fex_vkBindImageMemory(a, b, c, d);
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateImageView(VkDevice a, const VkImageViewCreateInfo* b, const void* c, VkImageView* d) {
  (void)c;
  if (!b || !d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkImageViewCreateInfo local_ci{};
  if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkImageView local_view = nullptr;
  const VkResult rc = ::fex_vkCreateImageView(a, &local_ci, nullptr, &local_view);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_view, sizeof(local_view))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkDestroyImageView(VkDevice a, VkImageView b, const void* c) {
  (void)c;
  ::fex_vkDestroyImageView(a, b, nullptr);
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateSampler(VkDevice a, const VkSamplerCreateInfo* b, const void* c, VkSampler* d) {
  (void)c;
  if (!b || !d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkSamplerCreateInfo local_ci{};
  if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkSampler local_smp = nullptr;
  const VkResult rc = ::fex_vkCreateSampler(a, &local_ci, nullptr, &local_smp);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_smp, sizeof(local_smp))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkDestroySampler(VkDevice a, VkSampler b, const void* c) {
  (void)c;
  ::fex_vkDestroySampler(a, b, nullptr);
}

static void fexfn_impl_libvulkan_fex_vkGetBufferMemoryRequirements(VkDevice a, VkBuffer b, VkMemoryRequirements* c) {
  if (!c) {
    return;
  }
  VkMemoryRequirements local_req{};
  ::fex_vkGetBufferMemoryRequirements(a, b, &local_req);
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &local_req, sizeof(local_req));
}

static void fexfn_impl_libvulkan_fex_vkCmdSetViewport(VkCommandBuffer a, uint32_t b, uint32_t c, const VkViewport* d) {
  if (!d || c == 0) {
    return;
  }
  VkViewport stack_vps[8];
  HostBuf<VkViewport> heap_vps;
  const VkViewport* vps_ptr = ReadGuestArray(d, c, stack_vps, heap_vps);
  if (!vps_ptr) {
    return;
  }
  ::fex_vkCmdSetViewport(a, b, c, vps_ptr);
}

static void fexfn_impl_libvulkan_fex_vkCmdSetScissor(VkCommandBuffer a, uint32_t b, uint32_t c, const VkRect2D* d) {
  if (!d || c == 0) {
    return;
  }
  VkRect2D stack_sc[8];
  HostBuf<VkRect2D> heap_sc;
  const VkRect2D* sc_ptr = ReadGuestArray(d, c, stack_sc, heap_sc);
  if (!sc_ptr) {
    return;
  }
  ::fex_vkCmdSetScissor(a, b, c, sc_ptr);
}

static void fexfn_impl_libvulkan_fex_vkCmdPipelineBarrier(VkCommandBuffer a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, const void* f, uint32_t g, const void* h, uint32_t i, const VkImageMemoryBarrier* j) {
  (void)f;
  (void)h;
  (void)j;
  ::fex_vkCmdPipelineBarrier(a, b, c, d, e, nullptr, g, nullptr, i, nullptr);
}

static void fexfn_impl_libvulkan_fex_vkCmdCopyBufferToImage(VkCommandBuffer a, VkBuffer b, VkImage c, uint32_t d, uint32_t e, const VkBufferImageCopy* f) {
  if (!f || e == 0) {
    return;
  }
  VkBufferImageCopy stack_regs[16];
  HostBuf<VkBufferImageCopy> heap_regs;
  const VkBufferImageCopy* regs_ptr = ReadGuestArray(f, e, stack_regs, heap_regs);
  if (!regs_ptr) {
    return;
  }
  ::fex_vkCmdCopyBufferToImage(a, b, c, d, e, regs_ptr);
}

static VkResult fexfn_impl_libvulkan_fex_vkWaitForFences(VkDevice a, uint32_t b, const VkFence* c, VkBool32 d, uint64_t e) {
  VkResult rc = VK_SUCCESS;
  if (b == 0) {
    rc = ::fex_vkWaitForFences(a, 0, nullptr, d, e);
  } else {
    if (!c) return VK_ERROR_INITIALIZATION_FAILED;
    VkFence stack_fences[16];
    HostBuf<VkFence> heap_fences;
    const VkFence* fences_ptr = ReadGuestArray(c, b, stack_fences, heap_fences);
    if (!fences_ptr) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    rc = ::fex_vkWaitForFences(a, b, fences_ptr, d, e);
  }
  if (rc == VK_SUCCESS) {
    SyncHostGuestMapsForDevice(a);
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkResetFences(VkDevice a, uint32_t b, const VkFence* c) {
  if (b == 0) {
    return ::fex_vkResetFences(a, 0, nullptr);
  }
  if (!c) return VK_ERROR_INITIALIZATION_FAILED;
  VkFence stack_fences[16];
  HostBuf<VkFence> heap_fences;
  const VkFence* fences_ptr = ReadGuestArray(c, b, stack_fences, heap_fences);
  if (!fences_ptr) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return ::fex_vkResetFences(a, b, fences_ptr);
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateFence(VkDevice a, const VkFenceCreateInfo* b, const void* c, VkFence* d) {
  (void)c;
  if (!d) return VK_ERROR_INITIALIZATION_FAILED;
  VkFenceCreateInfo local_ci{};
  if (b && !FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkFence local_f = nullptr;
  const VkResult rc = ::fex_vkCreateFence(a, b ? &local_ci : nullptr, nullptr, &local_f);
  if (rc == VK_SUCCESS && !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_f, sizeof(local_f))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkDestroyFence(VkDevice a, VkFence b, const void* c) {
  (void)c;
  ::fex_vkDestroyFence(a, b, nullptr);
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateSemaphore(VkDevice a, const VkSemaphoreCreateInfo* b, const void* c, VkSemaphore* d) {
  (void)c;
  if (!d) return VK_ERROR_INITIALIZATION_FAILED;
  VkSemaphoreCreateInfo local_ci{};
  VkSemaphoreTypeCreateInfo local_type{};
  const VkSemaphoreCreateInfo* ci_ptr = nullptr;
  if (b) {
    if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    const void* next_ptr = local_ci.pNext;
    local_ci.pNext = nullptr;
    while (next_ptr) {
      struct BaseHdr {
        uint32_t sType;
        const void* pNext;
      } hdr{};
      if (!FEXWasmReadThunkArguments(&hdr, reinterpret_cast<uint64_t>(next_ptr), sizeof(hdr))) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      if (hdr.sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO) {
        if (!FEXWasmReadThunkArguments(&local_type, reinterpret_cast<uint64_t>(next_ptr),
                                       sizeof(local_type))) {
          return VK_ERROR_INITIALIZATION_FAILED;
        }
        local_type.pNext = nullptr;
        local_ci.pNext = &local_type;
        break;
      }
      next_ptr = hdr.pNext;
    }
    ci_ptr = &local_ci;
  }
  VkSemaphore local_s = nullptr;
  const VkResult rc = ::fex_vkCreateSemaphore(a, ci_ptr, nullptr, &local_s);
  if (rc == VK_SUCCESS && !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_s, sizeof(local_s))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkDestroySemaphore(VkDevice a, VkSemaphore b, const void* c) {
  (void)c;
  ::fex_vkDestroySemaphore(a, b, nullptr);
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateRenderPass(VkDevice a, const VkRenderPassCreateInfo* b, const void* c, VkRenderPass* d) {
  (void)c;
  if (!d) return VK_ERROR_INITIALIZATION_FAILED;
  VkRenderPassCreateInfo local_ci{};
  HostBuf<VkAttachmentDescription> local_atts;
  const VkRenderPassCreateInfo* ci_ptr = nullptr;
  if (b) {
    if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (local_ci.attachmentCount > 0 && local_ci.pAttachments) {
      local_atts = AllocHostBuf<VkAttachmentDescription>(local_ci.attachmentCount);
      if (!local_atts ||
          !FEXWasmReadThunkArguments(local_atts.get(),
                                     reinterpret_cast<uint64_t>(local_ci.pAttachments),
                                     static_cast<size_t>(local_ci.attachmentCount) * sizeof(VkAttachmentDescription))) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      local_ci.pAttachments = local_atts.get();
    } else {
      local_ci.pAttachments = nullptr;
    }
    ci_ptr = &local_ci;
  }
  VkRenderPass local_rp = nullptr;
  const VkResult rc = ::fex_vkCreateRenderPass(a, ci_ptr, nullptr, &local_rp);
  if (rc == VK_SUCCESS && !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_rp, sizeof(local_rp))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkDestroyRenderPass(VkDevice a, VkRenderPass b, const void* c) {
  (void)c;
  ::fex_vkDestroyRenderPass(a, b, nullptr);
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateFramebuffer(VkDevice a, const VkFramebufferCreateInfo* b, const void* c, VkFramebuffer* d) {
  (void)c;
  if (!d) return VK_ERROR_INITIALIZATION_FAILED;
  VkFramebufferCreateInfo local_ci{};
  HostBuf<VkImageView> local_atts;
  const VkFramebufferCreateInfo* ci_ptr = nullptr;
  if (b) {
    if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (local_ci.attachmentCount > 0 && local_ci.pAttachments) {
      local_atts = AllocHostBuf<VkImageView>(local_ci.attachmentCount);
      if (!local_atts ||
          !FEXWasmReadThunkArguments(local_atts.get(),
                                     reinterpret_cast<uint64_t>(local_ci.pAttachments),
                                     static_cast<size_t>(local_ci.attachmentCount) * sizeof(VkImageView))) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      local_ci.pAttachments = local_atts.get();
    }
    ci_ptr = &local_ci;
  }
  VkFramebuffer local_fb = nullptr;
  const VkResult rc = ::fex_vkCreateFramebuffer(a, ci_ptr, nullptr, &local_fb);
  if (rc == VK_SUCCESS && !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_fb, sizeof(local_fb))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkDestroyFramebuffer(VkDevice a, VkFramebuffer b, const void* c) {
  (void)c;
  ::fex_vkDestroyFramebuffer(a, b, nullptr);
}

static VkResult fexfn_impl_libvulkan_fex_vkCreatePipelineCache(VkDevice a, const VkPipelineCacheCreateInfo* b, const void* c, VkPipelineCache* d) {
  (void)b;
  (void)c;
  if (!d) return VK_ERROR_INITIALIZATION_FAILED;
  VkPipelineCache local_pc = nullptr;
  const VkResult rc = ::fex_vkCreatePipelineCache(a, nullptr, nullptr, &local_pc);
  if (rc == VK_SUCCESS && !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_pc, sizeof(local_pc))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkDestroyPipelineCache(VkDevice a, VkPipelineCache b, const void* c) {
  (void)c;
  ::fex_vkDestroyPipelineCache(a, b, nullptr);
}

static void fexfn_impl_libvulkan_fex_vkDestroyPipeline(VkDevice a, VkPipeline b, const void* c) {
  (void)c;
  ::fex_vkDestroyPipeline(a, b, nullptr);
}

static void fexfn_impl_libvulkan_fex_vkDestroyPipelineLayout(VkDevice a, VkPipelineLayout b, const void* c) {
  (void)c;
  ::fex_vkDestroyPipelineLayout(a, b, nullptr);
}

static void fexfn_impl_libvulkan_fex_vkDestroySwapchainKHR(VkDevice a, VkSwapchainKHR b, const void* c) {
  (void)c;
  ::fex_vkDestroySwapchainKHR(a, b, nullptr);
}

static void fexfn_impl_libvulkan_fex_vkDestroyBuffer(VkDevice a, VkBuffer b, const void* c) {
  (void)c;
  ::fex_vkDestroyBuffer(a, b, nullptr);
}

static void fexfn_impl_libvulkan_fex_vkDestroyCommandPool(VkDevice a, VkCommandPool b, const void* c) {
  (void)c;
  ::fex_vkDestroyCommandPool(a, b, nullptr);
}

static void fexfn_impl_libvulkan_fex_vkFreeMemory(VkDevice a, VkDeviceMemory b, const void* c) {
  (void)c;
  RemoveHostGuestMap(b);
  ::fex_vkFreeMemory(a, b, nullptr);
}

static void fexfn_impl_libvulkan_fex_vkFreeCommandBuffers(VkDevice a, VkCommandPool b, uint32_t c, const VkCommandBuffer* d) {
  if (!d || c == 0) {
    return;
  }
  VkCommandBuffer stack_cbs[16];
  HostBuf<VkCommandBuffer> heap_cbs;
  const VkCommandBuffer* cbs_ptr = ReadGuestArray(d, c, stack_cbs, heap_cbs);
  if (!cbs_ptr) {
    return;
  }
  ::fex_vkFreeCommandBuffers(a, b, c, cbs_ptr);
}

static VkResult fexfn_impl_libvulkan_fex_vkResetCommandBuffer(VkCommandBuffer a, VkFlags b) {
  return ::fex_vkResetCommandBuffer(a, b);
}

static VkResult fexfn_impl_libvulkan_fex_vkResetCommandPool(VkDevice a, VkCommandPool b, VkFlags c) {
  return ::fex_vkResetCommandPool(a, b, c);
}

static void fexfn_impl_libvulkan_fex_vkGetImageSubresourceLayout(VkDevice a, VkImage b, const VkImageSubresource* c, VkSubresourceLayout* d) {
  if (!d) {
    return;
  }
  VkImageSubresource local_sub{};
  const VkImageSubresource* sub_ptr = nullptr;
  if (c) {
    if (!FEXWasmReadThunkArguments(&local_sub, reinterpret_cast<uint64_t>(c), sizeof(local_sub))) {
      return;
    }
    sub_ptr = &local_sub;
  }
  VkSubresourceLayout local_layout{};
  ::fex_vkGetImageSubresourceLayout(a, b, sub_ptr, &local_layout);
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_layout, sizeof(local_layout));
}

static void fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceFormatProperties(VkPhysicalDevice a, uint32_t b, VkFormatProperties* c) {
  if (!c) {
    return;
  }
  VkFormatProperties local_fp{};
  ::fex_vkGetPhysicalDeviceFormatProperties(a, b, &local_fp);
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &local_fp, sizeof(local_fp));
}

static VkBool32 fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceXcbPresentationSupportKHR(VkPhysicalDevice a, uint32_t b, void* c, uint32_t d) {
  return ::fex_vkGetPhysicalDeviceXcbPresentationSupportKHR(a, b, c, d);
}

static VkBool32 fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceXlibPresentationSupportKHR(VkPhysicalDevice a, uint32_t b, void* c, unsigned long d) {
  return ::fex_vkGetPhysicalDeviceXlibPresentationSupportKHR(a, b, c, d);
}

static VkBool32 fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceWaylandPresentationSupportKHR(VkPhysicalDevice a, uint32_t b, void* c) {
  return ::fex_vkGetPhysicalDeviceWaylandPresentationSupportKHR(a, b, c);
}

static VkResult fexfn_impl_libvulkan_fex_vkEnumerateInstanceVersion(uint32_t* a) {
  if (!a) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  uint32_t ver = 0;
  const VkResult rc = ::fex_vkEnumerateInstanceVersion(&ver);
  if (rc == VK_SUCCESS && !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(a), &ver, sizeof(ver))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkEnumerateDeviceLayerProperties(VkPhysicalDevice a, uint32_t* b, VkLayerProperties* c) {
  (void)c;
  if (!b) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  uint32_t count = 0;
  if (!FEXWasmReadThunkArguments(&count, reinterpret_cast<uint64_t>(b), sizeof(count))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  const VkResult rc = ::fex_vkEnumerateDeviceLayerProperties(a, &count, nullptr);
  if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(b), &count, sizeof(count))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkCmdCopyBuffer(VkCommandBuffer a, VkBuffer b, VkBuffer c, uint32_t d, const VkBufferCopy* e) {
  if (!e || d == 0) {
    return;
  }
  auto local_regs = AllocHostBuf<VkBufferCopy>(d);
  if (!local_regs ||
      !FEXWasmReadThunkArguments(local_regs.get(), reinterpret_cast<uint64_t>(e),
                                 static_cast<size_t>(d) * sizeof(VkBufferCopy))) {
    return;
  }
  ::fex_vkCmdCopyBuffer(a, b, c, d, local_regs.get());
}

static void fexfn_impl_libvulkan_fex_vkCmdCopyImage(VkCommandBuffer a, VkImage b, uint32_t c, VkImage d, uint32_t e, uint32_t f, const VkImageCopy* g) {
  if (!g || f == 0) {
    return;
  }
  auto local_regs = AllocHostBuf<VkImageCopy>(f);
  if (!local_regs ||
      !FEXWasmReadThunkArguments(local_regs.get(), reinterpret_cast<uint64_t>(g),
                                 static_cast<size_t>(f) * sizeof(VkImageCopy))) {
    return;
  }
  ::fex_vkCmdCopyImage(a, b, c, d, e, f, local_regs.get());
}

static void fexfn_impl_libvulkan_fex_vkCmdPushConstants(VkCommandBuffer a, VkPipelineLayout b,
                                                        VkFlags c, uint32_t d, uint32_t e,
                                                        const void* f) {
  if (e == 0 || !f) {
    return;
  }
  auto buf = AllocHostBuf<uint8_t>(e);
  if (!buf || !FEXWasmReadThunkArguments(buf.get(), reinterpret_cast<uint64_t>(f), e)) {
    return;
  }
  ::fex_vkCmdPushConstants(a, b, c, d, e, buf.get());
}

static void fexfn_impl_libvulkan_fex_vkCmdUpdateBuffer(VkCommandBuffer a, VkBuffer b, uint64_t c,
                                                       uint64_t d, const void* e) {
  if (d == 0 || !e) {
    return;
  }
  auto buf = AllocHostBuf<uint8_t>(static_cast<size_t>(d));
  if (!buf || !FEXWasmReadThunkArguments(buf.get(), reinterpret_cast<uint64_t>(e),
                                         static_cast<size_t>(d))) {
    return;
  }
  ::fex_vkCmdUpdateBuffer(a, b, c, d, buf.get());
}

static void fexfn_impl_libvulkan_fex_vkGetDeviceQueue2(VkDevice a, const VkDeviceQueueInfo2* b,
                                                       VkQueue* c) {
  if (!b || !c) {
    return;
  }
  VkDeviceQueueInfo2 local_qi{};
  if (!FEXWasmReadThunkArguments(&local_qi, reinterpret_cast<uint64_t>(b), sizeof(local_qi))) {
    return;
  }
  VkQueue local_q = nullptr;
  ::fex_vkGetDeviceQueue2(a, &local_qi, &local_q);
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &local_q, sizeof(local_q));
}

static void fexfn_impl_libvulkan_fex_vkCmdBlitImage(VkCommandBuffer a, VkImage b, uint32_t c, VkImage d,
                                                   uint32_t e, uint32_t f, const VkImageBlit* g,
                                                   uint32_t h) {
  if (!g || f == 0) {
    return;
  }
  auto local_regs = AllocHostBuf<VkImageBlit>(f);
  if (!local_regs ||
      !FEXWasmReadThunkArguments(local_regs.get(), reinterpret_cast<uint64_t>(g),
                                 static_cast<size_t>(f) * sizeof(VkImageBlit))) {
    return;
  }
  ::fex_vkCmdBlitImage(a, b, c, d, e, f, local_regs.get(), h);
}

static void fexfn_impl_libvulkan_fex_vkCmdBeginRendering(VkCommandBuffer a, const VkRenderingInfo* b) {
  if (!b) {
    return;
  }
  VkRenderingInfo local_ri{};
  if (!FEXWasmReadThunkArguments(&local_ri, reinterpret_cast<uint64_t>(b), sizeof(local_ri))) {
    return;
  }
  HostBuf<VkRenderingAttachmentInfo> local_colors;
  if (local_ri.colorAttachmentCount > 0 && local_ri.pColorAttachments) {
    local_colors = AllocHostBuf<VkRenderingAttachmentInfo>(local_ri.colorAttachmentCount);
    if (!local_colors ||
        !FEXWasmReadThunkArguments(local_colors.get(),
                                   reinterpret_cast<uint64_t>(local_ri.pColorAttachments),
                                   static_cast<size_t>(local_ri.colorAttachmentCount) *
                                       sizeof(VkRenderingAttachmentInfo))) {
      return;
    }
    local_ri.pColorAttachments = local_colors.get();
  } else {
    local_ri.pColorAttachments = nullptr;
  }
  VkRenderingAttachmentInfo local_depth{};
  if (local_ri.pDepthAttachment) {
    if (!FEXWasmReadThunkArguments(&local_depth, reinterpret_cast<uint64_t>(local_ri.pDepthAttachment),
                                   sizeof(local_depth))) {
      return;
    }
    local_ri.pDepthAttachment = &local_depth;
  }
  ::fex_vkCmdBeginRendering(a, &local_ri);
}

static void fexfn_impl_libvulkan_fex_vkCmdEndRendering(VkCommandBuffer a) {
  ::fex_vkCmdEndRendering(a);
}

static void fexfn_impl_libvulkan_fex_vkCmdDrawIndirect(VkCommandBuffer a, VkBuffer b, VkDeviceSize c,
                                                       uint32_t d, uint32_t e) {
  ::fex_vkCmdDrawIndirect(a, b, c, d, e);
}

static void fexfn_impl_libvulkan_fex_vkCmdDrawIndexedIndirect(VkCommandBuffer a, VkBuffer b,
                                                              VkDeviceSize c, uint32_t d,
                                                              uint32_t e) {
  ::fex_vkCmdDrawIndexedIndirect(a, b, c, d, e);
}

static void fexfn_impl_libvulkan_fex_vkCmdDispatchIndirect(VkCommandBuffer a, VkBuffer b,
                                                           VkDeviceSize c) {
  ::fex_vkCmdDispatchIndirect(a, b, c);
}

static void fexfn_impl_libvulkan_fex_vkCmdSetBlendConstants(VkCommandBuffer a, const float b[4]) {
  if (!b) {
    return;
  }
  float local_c[4]{};
  if (!FEXWasmReadThunkArguments(local_c, reinterpret_cast<uint64_t>(b), sizeof(local_c))) {
    return;
  }
  ::fex_vkCmdSetBlendConstants(a, local_c);
}

static void fexfn_impl_libvulkan_fex_vkCmdSetStencilReference(VkCommandBuffer a, VkFlags b,
                                                              uint32_t c) {
  ::fex_vkCmdSetStencilReference(a, b, c);
}

static VkResult fexfn_impl_libvulkan_fex_vkGetSemaphoreCounterValue(VkDevice a, VkSemaphore b,
                                                                    uint64_t* c) {
  if (!c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  uint64_t val = 0;
  const VkResult rc = ::fex_vkGetSemaphoreCounterValue(a, b, &val);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &val, sizeof(val))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkSignalSemaphore(VkDevice a,
                                                           const VkSemaphoreSignalInfo* b) {
  if (!b) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkSemaphoreSignalInfo local_si{};
  if (!FEXWasmReadThunkArguments(&local_si, reinterpret_cast<uint64_t>(b), sizeof(local_si))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return ::fex_vkSignalSemaphore(a, &local_si);
}

static VkResult fexfn_impl_libvulkan_fex_vkWaitSemaphores(VkDevice a, const VkSemaphoreWaitInfo* b,
                                                          uint64_t c) {
  if (!b) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkSemaphoreWaitInfo local_wi{};
  if (!FEXWasmReadThunkArguments(&local_wi, reinterpret_cast<uint64_t>(b), sizeof(local_wi))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  HostBuf<VkSemaphore> local_sems;
  HostBuf<uint64_t> local_vals;
  if (local_wi.semaphoreCount > 0) {
    if (!local_wi.pSemaphores || !local_wi.pValues) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    local_sems = AllocHostBuf<VkSemaphore>(local_wi.semaphoreCount);
    local_vals = AllocHostBuf<uint64_t>(local_wi.semaphoreCount);
    if (!local_sems || !local_vals ||
        !FEXWasmReadThunkArguments(local_sems.get(),
                                   reinterpret_cast<uint64_t>(local_wi.pSemaphores),
                                   local_wi.semaphoreCount * sizeof(VkSemaphore)) ||
        !FEXWasmReadThunkArguments(local_vals.get(),
                                   reinterpret_cast<uint64_t>(local_wi.pValues),
                                   local_wi.semaphoreCount * sizeof(uint64_t))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    local_wi.pSemaphores = local_sems.get();
    local_wi.pValues = local_vals.get();
  }
  return ::fex_vkWaitSemaphores(a, &local_wi, c);
}

static void fexfn_impl_libvulkan_fex_vkCmdSetCullMode(VkCommandBuffer a, VkFlags b) {
  ::fex_vkCmdSetCullMode(a, b);
}

static void fexfn_impl_libvulkan_fex_vkCmdSetFrontFace(VkCommandBuffer a, uint32_t b) {
  ::fex_vkCmdSetFrontFace(a, b);
}

static void fexfn_impl_libvulkan_fex_vkCmdSetPrimitiveTopology(VkCommandBuffer a, uint32_t b) {
  ::fex_vkCmdSetPrimitiveTopology(a, b);
}

static void fexfn_impl_libvulkan_fex_vkCmdSetDepthTestEnable(VkCommandBuffer a, VkBool32 b) {
  ::fex_vkCmdSetDepthTestEnable(a, b);
}

static void fexfn_impl_libvulkan_fex_vkCmdSetDepthWriteEnable(VkCommandBuffer a, VkBool32 b) {
  ::fex_vkCmdSetDepthWriteEnable(a, b);
}

static void fexfn_impl_libvulkan_fex_vkCmdSetDepthCompareOp(VkCommandBuffer a, uint32_t b) {
  ::fex_vkCmdSetDepthCompareOp(a, b);
}

static void fexfn_impl_libvulkan_fex_vkCmdSetStencilTestEnable(VkCommandBuffer a, VkBool32 b) {
  ::fex_vkCmdSetStencilTestEnable(a, b);
}

static void fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice a,
                                                                 VkPhysicalDeviceFeatures2* b) {
  if (!b) {
    return;
  }
  VkPhysicalDeviceFeatures2 local_f2{};
  if (!FEXWasmReadThunkArguments(&local_f2, reinterpret_cast<uint64_t>(b), sizeof(local_f2))) {
    return;
  }
  void* const guest_pnext = local_f2.pNext;
  local_f2.pNext = nullptr;
  ::fex_vkGetPhysicalDeviceFeatures2(a, &local_f2);
  local_f2.pNext = guest_pnext;
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(b), &local_f2, sizeof(local_f2));

  uint64_t cur_addr = reinterpret_cast<uint64_t>(guest_pnext);
  while (cur_addr) {
    struct BaseOut {
      uint32_t sType;
      void* pNext;
    } hdr{};
    if (!FEXWasmReadThunkArguments(&hdr, cur_addr, sizeof(hdr))) {
      break;
    }
    if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
      VkPhysicalDeviceVulkan12Features f12{};
      if (FEXWasmReadThunkArguments(&f12, cur_addr, sizeof(f12))) {
        void* saved = f12.pNext;
        f12.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        f12.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &f12, sizeof(f12));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES) {
      VkPhysicalDeviceDynamicRenderingFeatures dr{};
      if (FEXWasmReadThunkArguments(&dr, cur_addr, sizeof(dr))) {
        void* saved = dr.pNext;
        dr.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &dr, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        dr.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &dr, sizeof(dr));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES) {
      VkPhysicalDeviceTimelineSemaphoreFeatures ts{};
      if (FEXWasmReadThunkArguments(&ts, cur_addr, sizeof(ts))) {
        void* saved = ts.pNext;
        ts.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &ts, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        ts.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &ts, sizeof(ts));
      }
    } else if (hdr.sType ==
               VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT) {
      VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds{};
      if (FEXWasmReadThunkArguments(&eds, cur_addr, sizeof(eds))) {
        void* saved = eds.pNext;
        eds.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &eds, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        eds.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &eds, sizeof(eds));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES) {
      VkPhysicalDeviceSynchronization2Features s2{};
      if (FEXWasmReadThunkArguments(&s2, cur_addr, sizeof(s2))) {
        void* saved = s2.pNext;
        s2.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &s2, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        s2.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &s2, sizeof(s2));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT) {
      VkPhysicalDeviceDepthClipEnableFeaturesEXT dc{};
      if (FEXWasmReadThunkArguments(&dc, cur_addr, sizeof(dc))) {
        void* saved = dc.pNext;
        dc.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &dc, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        dc.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &dc, sizeof(dc));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT) {
      VkPhysicalDeviceCustomBorderColorFeaturesEXT cb{};
      if (FEXWasmReadThunkArguments(&cb, cur_addr, sizeof(cb))) {
        void* saved = cb.pNext;
        cb.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &cb, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        cb.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &cb, sizeof(cb));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT) {
      VkPhysicalDeviceRobustness2FeaturesEXT r2{};
      if (FEXWasmReadThunkArguments(&r2, cur_addr, sizeof(r2))) {
        void* saved = r2.pNext;
        r2.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &r2, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        r2.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &r2, sizeof(r2));
      }
    } else if (hdr.sType ==
               VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT) {
      VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT vad{};
      if (FEXWasmReadThunkArguments(&vad, cur_addr, sizeof(vad))) {
        void* saved = vad.pNext;
        vad.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &vad, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        vad.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &vad, sizeof(vad));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES) {
      VkPhysicalDeviceVulkan11Features f11{};
      if (FEXWasmReadThunkArguments(&f11, cur_addr, sizeof(f11))) {
        void* saved = f11.pNext;
        f11.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        f11.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &f11, sizeof(f11));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES) {
      VkPhysicalDeviceHostQueryResetFeatures hqr{};
      if (FEXWasmReadThunkArguments(&hqr, cur_addr, sizeof(hqr))) {
        void* saved = hqr.pNext;
        hqr.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &hqr, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        hqr.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &hqr, sizeof(hqr));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES) {
      VkPhysicalDeviceScalarBlockLayoutFeatures sbl{};
      if (FEXWasmReadThunkArguments(&sbl, cur_addr, sizeof(sbl))) {
        void* saved = sbl.pNext;
        sbl.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &sbl, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        sbl.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &sbl, sizeof(sbl));
      }
    } else if (hdr.sType ==
               VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES) {
      VkPhysicalDeviceUniformBufferStandardLayoutFeatures ubs{};
      if (FEXWasmReadThunkArguments(&ubs, cur_addr, sizeof(ubs))) {
        void* saved = ubs.pNext;
        ubs.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &ubs, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        ubs.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &ubs, sizeof(ubs));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES) {
      VkPhysicalDeviceImagelessFramebufferFeatures ilf{};
      if (FEXWasmReadThunkArguments(&ilf, cur_addr, sizeof(ilf))) {
        void* saved = ilf.pNext;
        ilf.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &ilf, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        ilf.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &ilf, sizeof(ilf));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT) {
      VkPhysicalDeviceLineRasterizationFeaturesEXT lr{};
      if (FEXWasmReadThunkArguments(&lr, cur_addr, sizeof(lr))) {
        void* saved = lr.pNext;
        lr.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &lr, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        lr.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &lr, sizeof(lr));
      }
    } else if (hdr.sType ==
               VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT) {
      VkPhysicalDeviceTransformFeedbackFeaturesEXT tf{};
      if (FEXWasmReadThunkArguments(&tf, cur_addr, sizeof(tf))) {
        void* saved = tf.pNext;
        tf.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &tf, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        tf.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &tf, sizeof(tf));
      }
    } else if (hdr.sType ==
               VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES) {
      VkPhysicalDeviceSamplerYcbcrConversionFeatures yc{};
      if (FEXWasmReadThunkArguments(&yc, cur_addr, sizeof(yc))) {
        void* saved = yc.pNext;
        yc.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &yc, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        yc.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &yc, sizeof(yc));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES) {
      VkPhysicalDeviceDescriptorIndexingFeatures di{};
      if (FEXWasmReadThunkArguments(&di, cur_addr, sizeof(di))) {
        void* saved = di.pNext;
        di.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &di, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        di.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &di, sizeof(di));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES) {
      VkPhysicalDeviceBufferDeviceAddressFeatures bda{};
      if (FEXWasmReadThunkArguments(&bda, cur_addr, sizeof(bda))) {
        void* saved = bda.pNext;
        bda.pNext = nullptr;
        VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &bda, {}};
        ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
        bda.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &bda, sizeof(bda));
      }
    } else {
      auto marshal_feat = [&](auto& st) {
        if (FEXWasmReadThunkArguments(&st, cur_addr, sizeof(st))) {
          void* saved = st.pNext;
          st.pNext = nullptr;
          VkPhysicalDeviceFeatures2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &st, {}};
          ::fex_vkGetPhysicalDeviceFeatures2(a, &tmp);
          st.pNext = saved;
          (void)FEXWasmWriteThunkResult(cur_addr, &st, sizeof(st));
        }
      };
      if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) {
        VkPhysicalDeviceVulkan13Features f13{};
        marshal_feat(f13);
      } else if (hdr.sType ==
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT) {
        VkPhysicalDeviceExtendedDynamicState2FeaturesEXT eds2{};
        marshal_feat(eds2);
      } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES) {
        VkPhysicalDeviceMaintenance4Features m4{};
        marshal_feat(m4);
      }
    }
    cur_addr = reinterpret_cast<uint64_t>(hdr.pNext);
  }
}

static void fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceProperties2(
    VkPhysicalDevice a, VkPhysicalDeviceProperties2* b) {
  if (!b) {
    return;
  }
  VkPhysicalDeviceProperties2 local_p2{};
  if (!FEXWasmReadThunkArguments(&local_p2, reinterpret_cast<uint64_t>(b), sizeof(local_p2))) {
    return;
  }
  void* const guest_pnext = local_p2.pNext;
  local_p2.pNext = nullptr;
  ::fex_vkGetPhysicalDeviceProperties2(a, &local_p2);
  local_p2.pNext = guest_pnext;
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(b), &local_p2, sizeof(local_p2));

  uint64_t cur_addr = reinterpret_cast<uint64_t>(guest_pnext);
  while (cur_addr) {
    struct BaseOut {
      uint32_t sType;
      void* pNext;
    } hdr{};
    if (!FEXWasmReadThunkArguments(&hdr, cur_addr, sizeof(hdr))) {
      break;
    }
    if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT) {
      VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT vad{};
      if (FEXWasmReadThunkArguments(&vad, cur_addr, sizeof(vad))) {
        void* saved = vad.pNext;
        vad.pNext = nullptr;
        VkPhysicalDeviceProperties2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &vad, {}};
        ::fex_vkGetPhysicalDeviceProperties2(a, &tmp);
        vad.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &vad, sizeof(vad));
      }
    } else if (hdr.sType ==
               VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT) {
      VkPhysicalDeviceCustomBorderColorPropertiesEXT cb{};
      if (FEXWasmReadThunkArguments(&cb, cur_addr, sizeof(cb))) {
        void* saved = cb.pNext;
        cb.pNext = nullptr;
        VkPhysicalDeviceProperties2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &cb, {}};
        ::fex_vkGetPhysicalDeviceProperties2(a, &tmp);
        cb.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &cb, sizeof(cb));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_PROPERTIES_EXT) {
      VkPhysicalDeviceRobustness2PropertiesEXT r2{};
      if (FEXWasmReadThunkArguments(&r2, cur_addr, sizeof(r2))) {
        void* saved = r2.pNext;
        r2.pNext = nullptr;
        VkPhysicalDeviceProperties2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &r2, {}};
        ::fex_vkGetPhysicalDeviceProperties2(a, &tmp);
        r2.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &r2, sizeof(r2));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES) {
      VkPhysicalDeviceVulkan11Properties p11{};
      if (FEXWasmReadThunkArguments(&p11, cur_addr, sizeof(p11))) {
        void* saved = p11.pNext;
        p11.pNext = nullptr;
        VkPhysicalDeviceProperties2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &p11, {}};
        ::fex_vkGetPhysicalDeviceProperties2(a, &tmp);
        p11.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &p11, sizeof(p11));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES) {
      VkPhysicalDeviceVulkan12Properties p12{};
      if (FEXWasmReadThunkArguments(&p12, cur_addr, sizeof(p12))) {
        void* saved = p12.pNext;
        p12.pNext = nullptr;
        VkPhysicalDeviceProperties2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &p12, {}};
        ::fex_vkGetPhysicalDeviceProperties2(a, &tmp);
        p12.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &p12, sizeof(p12));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES) {
      VkPhysicalDeviceDriverProperties dp{};
      if (FEXWasmReadThunkArguments(&dp, cur_addr, sizeof(dp))) {
        void* saved = dp.pNext;
        dp.pNext = nullptr;
        VkPhysicalDeviceProperties2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &dp, {}};
        ::fex_vkGetPhysicalDeviceProperties2(a, &tmp);
        dp.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &dp, sizeof(dp));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES) {
      VkPhysicalDeviceIDProperties idp{};
      if (FEXWasmReadThunkArguments(&idp, cur_addr, sizeof(idp))) {
        void* saved = idp.pNext;
        idp.pNext = nullptr;
        VkPhysicalDeviceProperties2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &idp, {}};
        ::fex_vkGetPhysicalDeviceProperties2(a, &tmp);
        idp.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &idp, sizeof(idp));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES) {
      VkPhysicalDeviceMaintenance3Properties m3{};
      if (FEXWasmReadThunkArguments(&m3, cur_addr, sizeof(m3))) {
        void* saved = m3.pNext;
        m3.pNext = nullptr;
        VkPhysicalDeviceProperties2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &m3, {}};
        ::fex_vkGetPhysicalDeviceProperties2(a, &tmp);
        m3.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &m3, sizeof(m3));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES) {
      VkPhysicalDeviceSubgroupProperties sg{};
      if (FEXWasmReadThunkArguments(&sg, cur_addr, sizeof(sg))) {
        void* saved = sg.pNext;
        sg.pNext = nullptr;
        VkPhysicalDeviceProperties2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &sg, {}};
        ::fex_vkGetPhysicalDeviceProperties2(a, &tmp);
        sg.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &sg, sizeof(sg));
      }
    } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES) {
      VkPhysicalDeviceDescriptorIndexingProperties di{};
      if (FEXWasmReadThunkArguments(&di, cur_addr, sizeof(di))) {
        void* saved = di.pNext;
        di.pNext = nullptr;
        VkPhysicalDeviceProperties2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &di, {}};
        ::fex_vkGetPhysicalDeviceProperties2(a, &tmp);
        di.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &di, sizeof(di));
      }
    } else {
      auto marshal_prop = [&](auto& st) {
        if (FEXWasmReadThunkArguments(&st, cur_addr, sizeof(st))) {
          void* saved = st.pNext;
          st.pNext = nullptr;
          VkPhysicalDeviceProperties2 tmp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &st, {}};
          ::fex_vkGetPhysicalDeviceProperties2(a, &tmp);
          st.pNext = saved;
          (void)FEXWasmWriteThunkResult(cur_addr, &st, sizeof(st));
        }
      };
      if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES) {
        VkPhysicalDeviceVulkan13Properties p13{};
        marshal_prop(p13);
      } else if (hdr.sType ==
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT) {
        VkPhysicalDeviceTransformFeedbackPropertiesEXT tfp{};
        marshal_prop(tfp);
      } else if (hdr.sType ==
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES) {
        VkPhysicalDeviceDepthStencilResolveProperties dsr{};
        marshal_prop(dsr);
      } else if (hdr.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES) {
        VkPhysicalDeviceMaintenance4Properties m4p{};
        marshal_prop(m4p);
      }
    }
    cur_addr = reinterpret_cast<uint64_t>(hdr.pNext);
  }
}

static void fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceFormatProperties2(
    VkPhysicalDevice a, uint32_t b, VkFormatProperties2* c) {
  if (!c) {
    return;
  }
  VkFormatProperties2 local_fp2{};
  if (!FEXWasmReadThunkArguments(&local_fp2, reinterpret_cast<uint64_t>(c), sizeof(local_fp2))) {
    return;
  }
  void* const guest_pnext = local_fp2.pNext;
  local_fp2.pNext = nullptr;
  ::fex_vkGetPhysicalDeviceFormatProperties2(a, b, &local_fp2);
  local_fp2.pNext = guest_pnext;
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &local_fp2, sizeof(local_fp2));

  uint64_t cur_addr = reinterpret_cast<uint64_t>(guest_pnext);
  for (uint32_t steps = 0; cur_addr != 0 && steps < 64u; ++steps) {
    struct BaseOut {
      uint32_t sType;
      void* pNext;
    } hdr{};
    if (!FEXWasmReadThunkArguments(&hdr, cur_addr, sizeof(hdr))) {
      break;
    }
    if (hdr.sType == 1000360000u /* VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3 */) {
      struct FormatProperties3Local {
        uint32_t sType;
        void* pNext;
        uint64_t linearTilingFeatures;
        uint64_t optimalTilingFeatures;
        uint64_t bufferFeatures;
      } fp3{};
      static_assert(sizeof(FormatProperties3Local) == 40, "VkFormatProperties3 ABI mismatch");
      if (FEXWasmReadThunkArguments(&fp3, cur_addr, sizeof(fp3))) {
        void* saved = fp3.pNext;
        fp3.pNext = nullptr;
        VkFormatProperties2 tmp{local_fp2.sType, &fp3, {}};
        ::fex_vkGetPhysicalDeviceFormatProperties2(a, b, &tmp);
        fp3.pNext = saved;
        (void)FEXWasmWriteThunkResult(cur_addr, &fp3, sizeof(fp3));
      }
    }
    cur_addr = reinterpret_cast<uint64_t>(hdr.pNext);
  }
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateDescriptorUpdateTemplate(
    VkDevice a, const VkDescriptorUpdateTemplateCreateInfo* b, const void* c,
    VkDescriptorUpdateTemplate* d) {
  (void)c;
  if (!b || !d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkDescriptorUpdateTemplateCreateInfo local_ci{};
  if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  HostBuf<VkDescriptorUpdateTemplateEntry> local_entries;
  if (local_ci.descriptorUpdateEntryCount > 0 && local_ci.pDescriptorUpdateEntries) {
    local_entries =
        AllocHostBuf<VkDescriptorUpdateTemplateEntry>(local_ci.descriptorUpdateEntryCount);
    if (!local_entries ||
        !FEXWasmReadThunkArguments(local_entries.get(),
                                   reinterpret_cast<uint64_t>(local_ci.pDescriptorUpdateEntries),
                                   static_cast<size_t>(local_ci.descriptorUpdateEntryCount) *
                                       sizeof(VkDescriptorUpdateTemplateEntry))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    local_ci.pDescriptorUpdateEntries = local_entries.get();
  } else {
    local_ci.pDescriptorUpdateEntries = nullptr;
  }
  VkDescriptorUpdateTemplate local_tmpl = nullptr;
  const VkResult rc = ::fex_vkCreateDescriptorUpdateTemplate(a, &local_ci, nullptr, &local_tmpl);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_tmpl, sizeof(local_tmpl))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkDestroyDescriptorUpdateTemplate(
    VkDevice a, VkDescriptorUpdateTemplate b, const void* c) {
  (void)c;
  ::fex_vkDestroyDescriptorUpdateTemplate(a, b, nullptr);
}

static void fexfn_impl_libvulkan_fex_vkUpdateDescriptorSetWithTemplate(
    VkDevice a, VkDescriptorSet b, VkDescriptorUpdateTemplate c, const void* d) {
  if (!d) {
    return;
  }
  const size_t data_sz = ::fex_vkGetDescriptorUpdateTemplateDataSize(c);
  if (data_sz == 0) {
    return;
  }
  auto local_data = AllocHostBuf<uint8_t>(data_sz);
  if (!local_data ||
      !FEXWasmReadThunkArguments(local_data.get(), reinterpret_cast<uint64_t>(d), data_sz)) {
    return;
  }
  ::fex_vkUpdateDescriptorSetWithTemplate(a, b, c, local_data.get());
}

static void fexfn_impl_libvulkan_fex_vkCmdCopyBufferToImage2(
    VkCommandBuffer a, const VkCopyBufferToImageInfo2* b) {
  if (!b) {
    return;
  }
  VkCopyBufferToImageInfo2 local_info{};
  if (!FEXWasmReadThunkArguments(&local_info, reinterpret_cast<uint64_t>(b), sizeof(local_info))) {
    return;
  }
  VkBufferImageCopy2 stack_regs[16];
  HostBuf<VkBufferImageCopy2> heap_regs;
  if (local_info.regionCount > 0 && local_info.pRegions) {
    const VkBufferImageCopy2* regs_ptr =
        ReadGuestArray(local_info.pRegions, local_info.regionCount, stack_regs, heap_regs);
    if (!regs_ptr) {
      return;
    }
    local_info.pRegions = regs_ptr;
  } else {
    local_info.pRegions = nullptr;
  }
  ::fex_vkCmdCopyBufferToImage2(a, &local_info);
}

static void fexfn_impl_libvulkan_fex_vkCmdCopyBuffer2(VkCommandBuffer a,
                                                      const VkCopyBufferInfo2* b) {
  if (!b) {
    return;
  }
  VkCopyBufferInfo2 local_info{};
  if (!FEXWasmReadThunkArguments(&local_info, reinterpret_cast<uint64_t>(b), sizeof(local_info))) {
    return;
  }
  VkBufferCopy2 stack_regs[16];
  HostBuf<VkBufferCopy2> heap_regs;
  if (local_info.regionCount > 0 && local_info.pRegions) {
    const VkBufferCopy2* regs_ptr =
        ReadGuestArray(local_info.pRegions, local_info.regionCount, stack_regs, heap_regs);
    if (!regs_ptr) {
      return;
    }
    local_info.pRegions = regs_ptr;
  } else {
    local_info.pRegions = nullptr;
  }
  ::fex_vkCmdCopyBuffer2(a, &local_info);
}

static void fexfn_impl_libvulkan_fex_vkCmdBlitImage2(VkCommandBuffer a, const VkBlitImageInfo2* b) {
  if (!b) {
    return;
  }
  VkBlitImageInfo2 local_info{};
  if (!FEXWasmReadThunkArguments(&local_info, reinterpret_cast<uint64_t>(b), sizeof(local_info))) {
    return;
  }
  VkImageBlit2 stack_regs[16];
  HostBuf<VkImageBlit2> heap_regs;
  if (local_info.regionCount > 0 && local_info.pRegions) {
    const VkImageBlit2* regs_ptr =
        ReadGuestArray(local_info.pRegions, local_info.regionCount, stack_regs, heap_regs);
    if (!regs_ptr) {
      return;
    }
    local_info.pRegions = regs_ptr;
  } else {
    local_info.pRegions = nullptr;
  }
  ::fex_vkCmdBlitImage2(a, &local_info);
}

static void fexfn_impl_libvulkan_fex_vkCmdPipelineBarrier2(VkCommandBuffer a,
                                                           const VkDependencyInfo* b) {
  ::fex_vkCmdPipelineBarrier2(a, b);
}

static VkResult fexfn_impl_libvulkan_fex_vkQueueSubmit2(VkQueue a, uint32_t b,
                                                        const VkSubmitInfo2* c, VkFence d) {
  if (b > 0 && !c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  SyncAllHostGuestMaps();
  if (b == 0) {
    return ::fex_vkQueueSubmit2(a, 0, nullptr, d);
  }
  if (b == 1) {
    VkSubmitInfo2 sub{};
    if (!FEXWasmReadThunkArguments(&sub, reinterpret_cast<uint64_t>(c), sizeof(sub))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkCommandBufferSubmitInfo stack_cbs[8];
    HostBuf<VkCommandBufferSubmitInfo> heap_cbs;
    if (sub.commandBufferInfoCount > 0 && sub.pCommandBufferInfos) {
      const VkCommandBufferSubmitInfo* ptr = ReadGuestArray(sub.pCommandBufferInfos, sub.commandBufferInfoCount, stack_cbs, heap_cbs);
      if (!ptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      sub.pCommandBufferInfos = ptr;
    }
    VkSemaphoreSubmitInfo stack_waits[8];
    HostBuf<VkSemaphoreSubmitInfo> heap_waits;
    if (sub.waitSemaphoreInfoCount > 0 && sub.pWaitSemaphoreInfos) {
      const VkSemaphoreSubmitInfo* ptr = ReadGuestArray(sub.pWaitSemaphoreInfos, sub.waitSemaphoreInfoCount, stack_waits, heap_waits);
      if (!ptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      sub.pWaitSemaphoreInfos = ptr;
    }
    VkSemaphoreSubmitInfo stack_sigs[8];
    HostBuf<VkSemaphoreSubmitInfo> heap_sigs;
    if (sub.signalSemaphoreInfoCount > 0 && sub.pSignalSemaphoreInfos) {
      const VkSemaphoreSubmitInfo* ptr = ReadGuestArray(sub.pSignalSemaphoreInfos, sub.signalSemaphoreInfoCount, stack_sigs, heap_sigs);
      if (!ptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      sub.pSignalSemaphoreInfos = ptr;
    }
    return ::fex_vkQueueSubmit2(a, 1, &sub, d);
  }
  HostBuf<VkSubmitInfo2> local_subs;
  HostBufArray<VkCommandBufferSubmitInfo> local_cbs;
  HostBufArray<VkSemaphoreSubmitInfo> local_waits;
  HostBufArray<VkSemaphoreSubmitInfo> local_sigs;
  local_subs = AllocHostBuf<VkSubmitInfo2>(b);
    local_cbs = AllocHostBufArray<VkCommandBufferSubmitInfo>(b);
    local_waits = AllocHostBufArray<VkSemaphoreSubmitInfo>(b);
    local_sigs = AllocHostBufArray<VkSemaphoreSubmitInfo>(b);
    if (!local_subs || !local_cbs || !local_waits || !local_sigs ||
        !FEXWasmReadThunkArguments(local_subs.get(), reinterpret_cast<uint64_t>(c),
                                   static_cast<size_t>(b) * sizeof(VkSubmitInfo2))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    for (uint32_t s = 0; s < b; ++s) {
      if (local_subs[s].commandBufferInfoCount > 0 && local_subs[s].pCommandBufferInfos) {
        local_cbs[s] = AllocHostBuf<VkCommandBufferSubmitInfo>(local_subs[s].commandBufferInfoCount);
        if (!local_cbs[s] ||
            !FEXWasmReadThunkArguments(local_cbs[s].get(),
                                       reinterpret_cast<uint64_t>(local_subs[s].pCommandBufferInfos),
                                       local_subs[s].commandBufferInfoCount *
                                           sizeof(VkCommandBufferSubmitInfo))) {
          return VK_ERROR_INITIALIZATION_FAILED;
        }
        local_subs[s].pCommandBufferInfos = local_cbs[s].get();
      }
      if (local_subs[s].waitSemaphoreInfoCount > 0 && local_subs[s].pWaitSemaphoreInfos) {
        local_waits[s] = AllocHostBuf<VkSemaphoreSubmitInfo>(local_subs[s].waitSemaphoreInfoCount);
        if (!local_waits[s] ||
            !FEXWasmReadThunkArguments(local_waits[s].get(),
                                       reinterpret_cast<uint64_t>(local_subs[s].pWaitSemaphoreInfos),
                                       local_subs[s].waitSemaphoreInfoCount *
                                           sizeof(VkSemaphoreSubmitInfo))) {
          return VK_ERROR_INITIALIZATION_FAILED;
        }
        local_subs[s].pWaitSemaphoreInfos = local_waits[s].get();
      }
      if (local_subs[s].signalSemaphoreInfoCount > 0 && local_subs[s].pSignalSemaphoreInfos) {
        local_sigs[s] = AllocHostBuf<VkSemaphoreSubmitInfo>(local_subs[s].signalSemaphoreInfoCount);
        if (!local_sigs[s] ||
            !FEXWasmReadThunkArguments(local_sigs[s].get(),
                                       reinterpret_cast<uint64_t>(local_subs[s].pSignalSemaphoreInfos),
                                       local_subs[s].signalSemaphoreInfoCount *
                                           sizeof(VkSemaphoreSubmitInfo))) {
          return VK_ERROR_INITIALIZATION_FAILED;
        }
        local_subs[s].pSignalSemaphoreInfos = local_sigs[s].get();
    }
  }
  return ::fex_vkQueueSubmit2(a, b, local_subs ? local_subs.get() : nullptr, d);
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateRenderPass2(
    VkDevice a, const VkRenderPassCreateInfo2* b, const void* c, VkRenderPass* d) {
  (void)c;
  if (!d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkRenderPassCreateInfo2 local_ci{};
  HostBuf<VkAttachmentDescription2> local_atts;
  const VkRenderPassCreateInfo2* ci_ptr = nullptr;
  if (b) {
    if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (local_ci.attachmentCount > 0 && local_ci.pAttachments) {
      local_atts = AllocHostBuf<VkAttachmentDescription2>(local_ci.attachmentCount);
      if (!local_atts ||
          !FEXWasmReadThunkArguments(local_atts.get(),
                                     reinterpret_cast<uint64_t>(local_ci.pAttachments),
                                     static_cast<size_t>(local_ci.attachmentCount) *
                                         sizeof(VkAttachmentDescription2))) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
      local_ci.pAttachments = local_atts.get();
    } else {
      local_ci.pAttachments = nullptr;
    }
    ci_ptr = &local_ci;
  }
  VkRenderPass local_rp = nullptr;
  const VkResult rc = ::fex_vkCreateRenderPass2(a, ci_ptr, nullptr, &local_rp);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_rp, sizeof(local_rp))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkCmdBeginRenderPass2(VkCommandBuffer a,
                                                           const VkRenderPassBeginInfo* b,
                                                           const VkSubpassBeginInfo* c) {
  VkSubpassBeginInfo local_sb{};
  if (c && FEXWasmReadThunkArguments(&local_sb, reinterpret_cast<uint64_t>(c), sizeof(local_sb))) {
    fexfn_impl_libvulkan_fex_vkCmdBeginRenderPass(a, b, local_sb.contents);
  } else {
    fexfn_impl_libvulkan_fex_vkCmdBeginRenderPass(a, b, 0u);
  }
}

static void fexfn_impl_libvulkan_fex_vkCmdNextSubpass2(VkCommandBuffer a,
                                                         const VkSubpassBeginInfo* b,
                                                         const VkSubpassEndInfo* c) {
  ::fex_vkCmdNextSubpass2(a, b, c);
}

static void fexfn_impl_libvulkan_fex_vkCmdEndRenderPass2(VkCommandBuffer a,
                                                         const VkSubpassEndInfo* b) {
  (void)b;
  ::fex_vkCmdEndRenderPass2(a, nullptr);
}

static void fexfn_impl_libvulkan_fex_vkCmdCopyImageToBuffer(
    VkCommandBuffer a, VkImage b, uint32_t c, VkBuffer d, uint32_t e,
    const VkBufferImageCopy* f) {
  if (!f || e == 0) {
    return;
  }
  auto local_regs = AllocHostBuf<VkBufferImageCopy>(e);
  if (!local_regs ||
      !FEXWasmReadThunkArguments(local_regs.get(), reinterpret_cast<uint64_t>(f),
                                 static_cast<size_t>(e) * sizeof(VkBufferImageCopy))) {
    return;
  }
  ::fex_vkCmdCopyImageToBuffer(a, b, c, d, e, local_regs.get());
}

static void fexfn_impl_libvulkan_fex_vkCmdCopyImageToBuffer2(
    VkCommandBuffer a, const VkCopyImageToBufferInfo2* b) {
  if (!b) {
    return;
  }
  VkCopyImageToBufferInfo2 local_info{};
  if (!FEXWasmReadThunkArguments(&local_info, reinterpret_cast<uint64_t>(b), sizeof(local_info))) {
    return;
  }
  HostBuf<VkBufferImageCopy2> local_regs;
  if (local_info.regionCount > 0 && local_info.pRegions) {
    local_regs = AllocHostBuf<VkBufferImageCopy2>(local_info.regionCount);
    if (!local_regs ||
        !FEXWasmReadThunkArguments(local_regs.get(),
                                   reinterpret_cast<uint64_t>(local_info.pRegions),
                                   static_cast<size_t>(local_info.regionCount) *
                                       sizeof(VkBufferImageCopy2))) {
      return;
    }
    local_info.pRegions = local_regs.get();
  } else {
    local_info.pRegions = nullptr;
  }
  ::fex_vkCmdCopyImageToBuffer2(a, &local_info);
}

static void fexfn_impl_libvulkan_fex_vkCmdClearColorImage(
    VkCommandBuffer a, VkImage b, uint32_t c, const VkClearColorValue* d, uint32_t e,
    const VkImageSubresourceRange* f) {
  if (!d || !f || e == 0) {
    return;
  }
  VkClearColorValue local_c{};
  auto local_r = AllocHostBuf<VkImageSubresourceRange>(e);
  if (!local_r ||
      !FEXWasmReadThunkArguments(&local_c, reinterpret_cast<uint64_t>(d), sizeof(local_c)) ||
      !FEXWasmReadThunkArguments(local_r.get(), reinterpret_cast<uint64_t>(f),
                                 static_cast<size_t>(e) * sizeof(VkImageSubresourceRange))) {
    return;
  }
  ::fex_vkCmdClearColorImage(a, b, c, &local_c, e, local_r.get());
}

static void fexfn_impl_libvulkan_fex_vkCmdClearDepthStencilImage(
    VkCommandBuffer a, VkImage b, uint32_t c, const VkClearDepthStencilValue* d, uint32_t e,
    const VkImageSubresourceRange* f) {
  if (!d || !f || e == 0) {
    return;
  }
  VkClearDepthStencilValue local_ds{};
  auto local_r = AllocHostBuf<VkImageSubresourceRange>(e);
  if (!local_r ||
      !FEXWasmReadThunkArguments(&local_ds, reinterpret_cast<uint64_t>(d), sizeof(local_ds)) ||
      !FEXWasmReadThunkArguments(local_r.get(), reinterpret_cast<uint64_t>(f),
                                 static_cast<size_t>(e) * sizeof(VkImageSubresourceRange))) {
    return;
  }
  ::fex_vkCmdClearDepthStencilImage(a, b, c, &local_ds, e, local_r.get());
}

static void fexfn_impl_libvulkan_fex_vkCmdClearAttachments(
    VkCommandBuffer a, uint32_t b, const VkClearAttachment* c, uint32_t d,
    const VkClearRect* e) {
  if (b == 0 || !c || d == 0 || !e) {
    return;
  }
  auto local_atts = AllocHostBuf<VkClearAttachment>(b);
  auto local_rects = AllocHostBuf<VkClearRect>(d);
  if (!local_atts || !local_rects ||
      !FEXWasmReadThunkArguments(local_atts.get(), reinterpret_cast<uint64_t>(c),
                                 static_cast<size_t>(b) * sizeof(VkClearAttachment)) ||
      !FEXWasmReadThunkArguments(local_rects.get(), reinterpret_cast<uint64_t>(e),
                                 static_cast<size_t>(d) * sizeof(VkClearRect))) {
    return;
  }
  ::fex_vkCmdClearAttachments(a, b, local_atts.get(), d, local_rects.get());
}

static void fexfn_impl_libvulkan_fex_vkCmdResolveImage(
    VkCommandBuffer a, VkImage b, uint32_t c, VkImage d, uint32_t e, uint32_t f,
    const VkImageResolve* g) {
  if (!g || f == 0) {
    return;
  }
  auto local_regs = AllocHostBuf<VkImageResolve>(f);
  if (!local_regs ||
      !FEXWasmReadThunkArguments(local_regs.get(), reinterpret_cast<uint64_t>(g),
                                 static_cast<size_t>(f) * sizeof(VkImageResolve))) {
    return;
  }
  ::fex_vkCmdResolveImage(a, b, c, d, e, f, local_regs.get());
}

static void fexfn_impl_libvulkan_fex_vkCmdResolveImage2(VkCommandBuffer a,
                                                        const VkResolveImageInfo2* b) {
  if (!b) {
    return;
  }
  VkResolveImageInfo2 local_info{};
  if (!FEXWasmReadThunkArguments(&local_info, reinterpret_cast<uint64_t>(b), sizeof(local_info))) {
    return;
  }
  HostBuf<VkImageResolve2> local_regs;
  if (local_info.regionCount > 0 && local_info.pRegions) {
    local_regs = AllocHostBuf<VkImageResolve2>(local_info.regionCount);
    if (!local_regs ||
        !FEXWasmReadThunkArguments(local_regs.get(),
                                   reinterpret_cast<uint64_t>(local_info.pRegions),
                                   static_cast<size_t>(local_info.regionCount) *
                                       sizeof(VkImageResolve2))) {
      return;
    }
    local_info.pRegions = local_regs.get();
  } else {
    local_info.pRegions = nullptr;
  }
  ::fex_vkCmdResolveImage2(a, &local_info);
}

static void fexfn_impl_libvulkan_fex_vkCmdSetDepthBias(VkCommandBuffer a, float b, float c,
                                                       float d) {
  ::fex_vkCmdSetDepthBias(a, b, c, d);
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateQueryPool(
    VkDevice a, const VkQueryPoolCreateInfo* b, const void* c, VkQueryPool* d) {
  (void)c;
  if (!b || !d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkQueryPoolCreateInfo local_ci{};
  if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkQueryPool local_qp = nullptr;
  const VkResult rc = ::fex_vkCreateQueryPool(a, &local_ci, nullptr, &local_qp);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_qp, sizeof(local_qp))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkDestroyQueryPool(VkDevice a, VkQueryPool b, const void* c) {
  (void)c;
  ::fex_vkDestroyQueryPool(a, b, nullptr);
}

static void fexfn_impl_libvulkan_fex_vkCmdResetQueryPool(VkCommandBuffer a, VkQueryPool b,
                                                         uint32_t c, uint32_t d) {
  ::fex_vkCmdResetQueryPool(a, b, c, d);
}

static void fexfn_impl_libvulkan_fex_vkResetQueryPool(VkDevice a, VkQueryPool b, uint32_t c,
                                                      uint32_t d) {
  ::fex_vkResetQueryPool(a, b, c, d);
}

static void fexfn_impl_libvulkan_fex_vkCmdBeginQuery(VkCommandBuffer a, VkQueryPool b, uint32_t c,
                                                     VkFlags d) {
  ::fex_vkCmdBeginQuery(a, b, c, d);
}

static void fexfn_impl_libvulkan_fex_vkCmdEndQuery(VkCommandBuffer a, VkQueryPool b, uint32_t c) {
  ::fex_vkCmdEndQuery(a, b, c);
}

static void fexfn_impl_libvulkan_fex_vkCmdWriteTimestamp(VkCommandBuffer a, uint32_t b,
                                                         VkQueryPool c, uint32_t d) {
  ::fex_vkCmdWriteTimestamp(a, b, c, d);
}

static void fexfn_impl_libvulkan_fex_vkCmdWriteTimestamp2(VkCommandBuffer a, uint64_t b,
                                                          VkQueryPool c, uint32_t d) {
  ::fex_vkCmdWriteTimestamp2(a, b, c, d);
}

static VkResult fexfn_impl_libvulkan_fex_vkGetQueryPoolResults(
    VkDevice a, VkQueryPool b, uint32_t c, uint32_t d, size_t e, void* f, VkDeviceSize g,
    VkFlags h) {
  if (!f || e == 0) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto local_data = AllocHostBuf<uint8_t>(e);
  if (!local_data) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  const VkResult rc = ::fex_vkGetQueryPoolResults(a, b, c, d, e, local_data.get(), g, h);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(f), local_data.get(), e)) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceMemoryProperties2(
    VkPhysicalDevice a, VkPhysicalDeviceMemoryProperties2* b) {
  if (!b) {
    return;
  }
  VkPhysicalDeviceMemoryProperties2 local_mp2{};
  if (!FEXWasmReadThunkArguments(&local_mp2, reinterpret_cast<uint64_t>(b), sizeof(local_mp2))) {
    return;
  }
  void* const guest_pnext = local_mp2.pNext;
  local_mp2.pNext = nullptr;
  ::fex_vkGetPhysicalDeviceMemoryProperties2(a, &local_mp2);
  local_mp2.pNext = guest_pnext;
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(b), &local_mp2, sizeof(local_mp2));
}

static void fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceQueueFamilyProperties2(
    VkPhysicalDevice a, uint32_t* b, VkQueueFamilyProperties2* c) {
  if (!b) {
    return;
  }
  uint32_t count = 0;
  if (c) {
    if (!FEXWasmReadThunkArguments(&count, reinterpret_cast<uint64_t>(b), sizeof(count))) {
      return;
    }
    auto local_props = AllocHostBuf<VkQueueFamilyProperties2>(count);
    if (!local_props) {
      return;
    }
    ::fex_vkGetPhysicalDeviceQueueFamilyProperties2(a, &count, local_props.get());
    (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), local_props.get(),
                                  static_cast<size_t>(count) * sizeof(VkQueueFamilyProperties2));
    (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(b), &count, sizeof(count));
  } else {
    ::fex_vkGetPhysicalDeviceQueueFamilyProperties2(a, &count, nullptr);
    (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(b), &count, sizeof(count));
  }
}

static void MarshalMemoryRequirements2PNext(void* guest_pnext) {
  struct PNextHeader {
    uint32_t sType;
    void* pNext;
  };
  uint64_t cur_addr = reinterpret_cast<uint64_t>(guest_pnext);
  for (int i = 0; i < 16 && cur_addr != 0; ++i) {
    PNextHeader hdr{};
    if (!FEXWasmReadThunkArguments(&hdr, cur_addr, sizeof(hdr))) {
      break;
    }
    if (hdr.sType == 1000127000u /* VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS */) {
      struct DedicatedRequirementsLocal {
        uint32_t sType;
        void* pNext;
        uint32_t prefersDedicatedAllocation;
        uint32_t requiresDedicatedAllocation;
      } req{};
      static_assert(sizeof(DedicatedRequirementsLocal) == 24, "VkMemoryDedicatedRequirements ABI mismatch");
      if (FEXWasmReadThunkArguments(&req, cur_addr, sizeof(req))) {
        req.prefersDedicatedAllocation = 0u;
        req.requiresDedicatedAllocation = 0u;
        (void)FEXWasmWriteThunkResult(cur_addr, &req, sizeof(req));
      }
    }
    cur_addr = reinterpret_cast<uint64_t>(hdr.pNext);
  }
}

static VkResult fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceImageFormatProperties2(
    VkPhysicalDevice a, const VkPhysicalDeviceImageFormatInfo2* b, VkImageFormatProperties2* c) {
  if (!b || !c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkPhysicalDeviceImageFormatInfo2 local_info{};
  VkImageFormatProperties2 local_props{};
  if (!FEXWasmReadThunkArguments(&local_info, reinterpret_cast<uint64_t>(b), sizeof(local_info)) ||
      !FEXWasmReadThunkArguments(&local_props, reinterpret_cast<uint64_t>(c),
                                 sizeof(local_props))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  local_info.pNext = nullptr;
  void* const guest_pnext = local_props.pNext;
  local_props.pNext = nullptr;
  const VkResult rc = ::fex_vkGetPhysicalDeviceImageFormatProperties2(a, &local_info, &local_props);
  local_props.pNext = guest_pnext;
  if (rc == VK_SUCCESS) {
    struct PNextHeader {
      uint32_t sType;
      void* pNext;
    };
    uint64_t cur_addr = reinterpret_cast<uint64_t>(guest_pnext);
    for (int i = 0; i < 16 && cur_addr != 0; ++i) {
      PNextHeader hdr{};
      if (!FEXWasmReadThunkArguments(&hdr, cur_addr, sizeof(hdr))) {
        break;
      }
      if (hdr.sType == 1000071001u /* VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES */) {
        struct ExternalImageFormatPropertiesLocal {
          uint32_t sType;
          void* pNext;
          uint32_t externalMemoryFeatures;
          uint32_t exportFromImportedHandleTypes;
          uint32_t compatibleHandleTypes;
          uint32_t pad;
        } ext{};
        static_assert(sizeof(ExternalImageFormatPropertiesLocal) == 32, "VkExternalImageFormatProperties ABI mismatch");
        if (FEXWasmReadThunkArguments(&ext, cur_addr, sizeof(ext))) {
          void* saved = ext.pNext;
          ext.pNext = nullptr;
          VkImageFormatProperties2 tmp{local_props.sType, &ext, {}};
          ::fex_vkGetPhysicalDeviceImageFormatProperties2(a, &local_info, &tmp);
          ext.pNext = saved;
          (void)FEXWasmWriteThunkResult(cur_addr, &ext, sizeof(ext));
        }
      } else if (hdr.sType == 1000156005u /* VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES */) {
        struct YcbcrImageFormatPropertiesLocal {
          uint32_t sType;
          void* pNext;
          uint32_t combinedImageSamplerDescriptorCount;
          uint32_t pad;
        } ycbcr{};
        static_assert(sizeof(YcbcrImageFormatPropertiesLocal) == 24,
                      "VkSamplerYcbcrConversionImageFormatProperties ABI mismatch");
        if (FEXWasmReadThunkArguments(&ycbcr, cur_addr, sizeof(ycbcr))) {
          void* saved = ycbcr.pNext;
          ycbcr.pNext = nullptr;
          VkImageFormatProperties2 tmp{local_props.sType, &ycbcr, {}};
          ::fex_vkGetPhysicalDeviceImageFormatProperties2(a, &local_info, &tmp);
          ycbcr.pNext = saved;
          (void)FEXWasmWriteThunkResult(cur_addr, &ycbcr, sizeof(ycbcr));
        }
      }
      cur_addr = reinterpret_cast<uint64_t>(hdr.pNext);
    }
    if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &local_props, sizeof(local_props))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkGetBufferMemoryRequirements2(
    VkDevice a, const VkBufferMemoryRequirementsInfo2* b, VkMemoryRequirements2* c) {
  if (!b || !c) {
    return;
  }
  VkBufferMemoryRequirementsInfo2 local_info{};
  VkMemoryRequirements2 local_req{};
  if (!FEXWasmReadThunkArguments(&local_info, reinterpret_cast<uint64_t>(b), sizeof(local_info)) ||
      !FEXWasmReadThunkArguments(&local_req, reinterpret_cast<uint64_t>(c), sizeof(local_req))) {
    return;
  }
  local_info.pNext = nullptr;
  void* const guest_pnext = local_req.pNext;
  local_req.pNext = nullptr;
  ::fex_vkGetBufferMemoryRequirements2(a, &local_info, &local_req);
  MarshalMemoryRequirements2PNext(guest_pnext);
  local_req.pNext = guest_pnext;
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &local_req, sizeof(local_req));
}

static void fexfn_impl_libvulkan_fex_vkGetImageMemoryRequirements2(
    VkDevice a, const VkImageMemoryRequirementsInfo2* b, VkMemoryRequirements2* c) {
  if (!b || !c) {
    return;
  }
  VkImageMemoryRequirementsInfo2 local_info{};
  VkMemoryRequirements2 local_req{};
  if (!FEXWasmReadThunkArguments(&local_info, reinterpret_cast<uint64_t>(b), sizeof(local_info)) ||
      !FEXWasmReadThunkArguments(&local_req, reinterpret_cast<uint64_t>(c), sizeof(local_req))) {
    return;
  }
  local_info.pNext = nullptr;
  void* const guest_pnext = local_req.pNext;
  local_req.pNext = nullptr;
  ::fex_vkGetImageMemoryRequirements2(a, &local_info, &local_req);
  MarshalMemoryRequirements2PNext(guest_pnext);
  local_req.pNext = guest_pnext;
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &local_req, sizeof(local_req));
}

static VkResult fexfn_impl_libvulkan_fex_vkBindBufferMemory2(
    VkDevice a, uint32_t b, const VkBindBufferMemoryInfo* c) {
  if (b == 0) {
    return VK_SUCCESS;
  }
  if (!c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto local_infos = AllocHostBuf<VkBindBufferMemoryInfo>(b);
  if (!local_infos ||
      !FEXWasmReadThunkArguments(local_infos.get(), reinterpret_cast<uint64_t>(c),
                                 static_cast<size_t>(b) * sizeof(VkBindBufferMemoryInfo))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return ::fex_vkBindBufferMemory2(a, b, local_infos.get());
}

static VkResult fexfn_impl_libvulkan_fex_vkBindImageMemory2(
    VkDevice a, uint32_t b, const VkBindImageMemoryInfo* c) {
  if (b == 0) {
    return VK_SUCCESS;
  }
  if (!c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  auto local_infos = AllocHostBuf<VkBindImageMemoryInfo>(b);
  if (!local_infos ||
      !FEXWasmReadThunkArguments(local_infos.get(), reinterpret_cast<uint64_t>(c),
                                 static_cast<size_t>(b) * sizeof(VkBindImageMemoryInfo))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return ::fex_vkBindImageMemory2(a, b, local_infos.get());
}

static void fexfn_impl_libvulkan_fex_vkGetDescriptorSetLayoutSupport(
    VkDevice a, const VkDescriptorSetLayoutCreateInfo* b, VkDescriptorSetLayoutSupport* c) {
  if (!c) {
    return;
  }
  VkDescriptorSetLayoutSupport local_sup{};
  if (!FEXWasmReadThunkArguments(&local_sup, reinterpret_cast<uint64_t>(c), sizeof(local_sup))) {
    return;
  }
  void* const guest_pnext = local_sup.pNext;
  ::fex_vkGetDescriptorSetLayoutSupport(a, b, &local_sup);
  local_sup.pNext = guest_pnext;
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &local_sup, sizeof(local_sup));
}

static void fexfn_impl_libvulkan_fex_vkTrimCommandPool(VkDevice a, VkCommandPool b, VkFlags c) {
  ::fex_vkTrimCommandPool(a, b, c);
}

static VkResult fexfn_impl_libvulkan_fex_vkGetPipelineCacheData(VkDevice a, VkPipelineCache b,
                                                               size_t* c, void* d) {
  if (!c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  size_t data_size = 0u;
  if (!FEXWasmReadThunkArguments(&data_size, reinterpret_cast<uint64_t>(c), sizeof(data_size))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (!d) {
    const VkResult rc = ::fex_vkGetPipelineCacheData(a, b, &data_size, nullptr);
    (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &data_size, sizeof(data_size));
    return rc;
  }
  HostBuf<uint8_t> local_data;
  if (data_size > 0u) {
    local_data = AllocHostBuf<uint8_t>(data_size);
    if (!local_data) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
  }
  const VkResult rc =
      ::fex_vkGetPipelineCacheData(a, b, &data_size, local_data ? local_data.get() : nullptr);
  if (!FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &data_size, sizeof(data_size))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (rc == VK_SUCCESS && data_size > 0u && local_data &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), local_data.get(), data_size)) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkMergePipelineCaches(VkDevice a, VkPipelineCache b,
                                                                uint32_t c,
                                                                const VkPipelineCache* d) {
  return ::fex_vkMergePipelineCaches(a, b, c, d);
}

static VkResult fexfn_impl_libvulkan_fex_vkGetFenceStatus(VkDevice a, VkFence b) {
  const VkResult rc = ::fex_vkGetFenceStatus(a, b);
  if (rc == VK_SUCCESS) {
    SyncHostGuestMapsForDevice(a);
  }
  return rc;
}

static VkResult fexfn_impl_libvulkan_fex_vkResetDescriptorPool(VkDevice a, VkDescriptorPool b,
                                                                VkFlags c) {
  return ::fex_vkResetDescriptorPool(a, b, c);
}

static void fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceExternalSemaphoreProperties(
    VkPhysicalDevice a, const VkPhysicalDeviceExternalSemaphoreInfo* b,
    VkExternalSemaphoreProperties* c) {
  if (!c) {
    return;
  }
  VkExternalSemaphoreProperties local_p{};
  if (!FEXWasmReadThunkArguments(&local_p, reinterpret_cast<uint64_t>(c), sizeof(local_p))) {
    return;
  }
  void* const guest_pnext = local_p.pNext;
  ::fex_vkGetPhysicalDeviceExternalSemaphoreProperties(a, b, &local_p);
  local_p.pNext = guest_pnext;
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &local_p, sizeof(local_p));
}

static void fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceExternalBufferProperties(
    VkPhysicalDevice a, const VkPhysicalDeviceExternalBufferInfo* b,
    VkExternalBufferProperties* c) {
  if (!c) {
    return;
  }
  VkExternalBufferProperties local_p{};
  if (!FEXWasmReadThunkArguments(&local_p, reinterpret_cast<uint64_t>(c), sizeof(local_p))) {
    return;
  }
  void* const guest_pnext = local_p.pNext;
  ::fex_vkGetPhysicalDeviceExternalBufferProperties(a, b, &local_p);
  local_p.pNext = guest_pnext;
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &local_p, sizeof(local_p));
}

static void fexfn_impl_libvulkan_fex_vkGetPhysicalDeviceExternalFenceProperties(
    VkPhysicalDevice a, const VkPhysicalDeviceExternalFenceInfo* b,
    VkExternalFenceProperties* c) {
  if (!c) {
    return;
  }
  VkExternalFenceProperties local_p{};
  if (!FEXWasmReadThunkArguments(&local_p, reinterpret_cast<uint64_t>(c), sizeof(local_p))) {
    return;
  }
  void* const guest_pnext = local_p.pNext;
  ::fex_vkGetPhysicalDeviceExternalFenceProperties(a, b, &local_p);
  local_p.pNext = guest_pnext;
  (void)FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(c), &local_p, sizeof(local_p));
}

static VkResult fexfn_impl_libvulkan_fex_vkCreateSamplerYcbcrConversion(
    VkDevice a, const VkSamplerYcbcrConversionCreateInfo* b, const void* c,
    VkSamplerYcbcrConversion* d) {
  (void)c;
  if (!d) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkSamplerYcbcrConversionCreateInfo local_ci{};
  const VkSamplerYcbcrConversionCreateInfo* ci_ptr = nullptr;
  if (b) {
    if (!FEXWasmReadThunkArguments(&local_ci, reinterpret_cast<uint64_t>(b), sizeof(local_ci))) {
      return VK_ERROR_INITIALIZATION_FAILED;
    }
    ci_ptr = &local_ci;
  }
  VkSamplerYcbcrConversion local_conv = nullptr;
  const VkResult rc = ::fex_vkCreateSamplerYcbcrConversion(a, ci_ptr, nullptr, &local_conv);
  if (rc == VK_SUCCESS &&
      !FEXWasmWriteThunkResult(reinterpret_cast<uint64_t>(d), &local_conv, sizeof(local_conv))) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return rc;
}

static void fexfn_impl_libvulkan_fex_vkDestroySamplerYcbcrConversion(
    VkDevice a, VkSamplerYcbcrConversion b, const void* c) {
  (void)c;
  ::fex_vkDestroySamplerYcbcrConversion(a, b, nullptr);
}

static void fexfn_impl_libvulkan_fex_vkCmdBindVertexBuffers2(
    VkCommandBuffer a, uint32_t b, uint32_t c, const VkBuffer* d, const VkDeviceSize* e,
    const VkDeviceSize* f, const VkDeviceSize* g) {
  if (!d || c == 0) {
    return;
  }
  auto local_bufs = AllocHostBuf<VkBuffer>(c);
  if (!local_bufs ||
      !FEXWasmReadThunkArguments(local_bufs.get(), reinterpret_cast<uint64_t>(d),
                                 static_cast<size_t>(c) * sizeof(VkBuffer))) {
    return;
  }
  HostBuf<VkDeviceSize> local_offsets;
  const VkDeviceSize* off_ptr = nullptr;
  if (e) {
    local_offsets = AllocHostBuf<VkDeviceSize>(c);
    if (!local_offsets ||
        !FEXWasmReadThunkArguments(local_offsets.get(), reinterpret_cast<uint64_t>(e),
                                   static_cast<size_t>(c) * sizeof(VkDeviceSize))) {
      return;
    }
    off_ptr = local_offsets.get();
  }
  HostBuf<VkDeviceSize> local_sizes;
  const VkDeviceSize* sz_ptr = nullptr;
  if (f) {
    local_sizes = AllocHostBuf<VkDeviceSize>(c);
    if (!local_sizes ||
        !FEXWasmReadThunkArguments(local_sizes.get(), reinterpret_cast<uint64_t>(f),
                                   static_cast<size_t>(c) * sizeof(VkDeviceSize))) {
      return;
    }
    sz_ptr = local_sizes.get();
  }
  HostBuf<VkDeviceSize> local_strides;
  const VkDeviceSize* str_ptr = nullptr;
  if (g) {
    local_strides = AllocHostBuf<VkDeviceSize>(c);
    if (!local_strides ||
        !FEXWasmReadThunkArguments(local_strides.get(), reinterpret_cast<uint64_t>(g),
                                   static_cast<size_t>(c) * sizeof(VkDeviceSize))) {
      return;
    }
    str_ptr = local_strides.get();
  }
  ::fex_vkCmdBindVertexBuffers2(a, b, c, local_bufs.get(), off_ptr, sz_ptr, str_ptr);
}

static void fexfn_impl_libvulkan_fex_vkCmdSetPatchControlPointsEXT(VkCommandBuffer a, uint32_t b) {
  ::fex_vkCmdSetPatchControlPointsEXT(a, b);
}

static void fexfn_impl_libvulkan_fex_vkCmdSetRasterizerDiscardEnable(VkCommandBuffer a,
                                                                     VkBool32 b) {
  ::fex_vkCmdSetRasterizerDiscardEnable(a, b);
}

static void fexfn_impl_libvulkan_fex_vkCmdSetDepthBiasEnable(VkCommandBuffer a, VkBool32 b) {
  ::fex_vkCmdSetDepthBiasEnable(a, b);
}

static void fexfn_impl_libvulkan_fex_vkCmdSetLogicOpEXT(VkCommandBuffer a, uint32_t b) {
  ::fex_vkCmdSetLogicOpEXT(a, b);
}

static void fexfn_impl_libvulkan_fex_vkCmdSetPrimitiveRestartEnable(VkCommandBuffer a,
                                                                    VkBool32 b) {
  ::fex_vkCmdSetPrimitiveRestartEnable(a, b);
}

extern "C" __attribute__((visibility("default"))) ExportEntry* fexthunks_exports_libvulkan() {
  return exports;
}
