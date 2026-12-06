// SPDX-License-Identifier: MIT
#include "VulkanBridgeRuntime.h"
#include "VulkanDirtyPageDiff.h"
#include "VulkanGuestMapAlloc.h"
#include "common/Guest.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string_view>

#include "thunkgen_guest_libvulkan.inl"

LOAD_LIB(libvulkan)

namespace {

struct GuestAllocEntry {
  VkDeviceMemory memory;
  VkDeviceSize size;
  GuestAllocEntry* next;
};

struct GuestMapEntry {
  VkDevice device;
  VkDeviceMemory memory;
  VkDeviceSize offset;
  VkDeviceSize size;
  void* ptr;
  void* shadow;
  size_t mmap_len;
  bool used_mmap;
  GuestMapEntry* next;
};

struct GuestBufferEntry {
  VkBuffer buffer;
  VkDeviceSize size;
  GuestBufferEntry* next;
};

pthread_mutex_t g_guest_map_mutex = PTHREAD_MUTEX_INITIALIZER;
GuestAllocEntry* g_guest_allocs = nullptr;
GuestMapEntry* g_guest_maps = nullptr;
GuestBufferEntry* g_guest_buffers = nullptr;

VkDeviceSize LookupBufferSizeLocked(VkBuffer buffer) {
  for (GuestBufferEntry* it = g_guest_buffers; it != nullptr; it = it->next) {
    if (it->buffer == buffer) {
      return it->size;
    }
  }
  return 0;
}

VkDeviceSize LookupAllocSizeLocked(VkDeviceMemory memory) {
  for (GuestAllocEntry* it = g_guest_allocs; it != nullptr; it = it->next) {
    if (it->memory == memory) {
      return it->size;
    }
  }
  return 0;
}

bool VkDebugEnabled() {
  static int enabled = -1;
  if (enabled < 0) {
    const char* v = getenv("FEX_VK_DEBUG");
    enabled = (v && v[0] == '1' && v[1] == '\0') ? 1 : 0;
  }
  return enabled != 0;
}

void FlushAllGuestMaps() {
  uint32_t map_count = 0;
  uint32_t dirty_pages = 0;
  uint32_t upload_calls = 0;
  uint64_t uploaded_bytes = 0;
  uint64_t total_bytes = 0;
  pthread_mutex_lock(&g_guest_map_mutex);
  for (GuestMapEntry* it = g_guest_maps; it != nullptr; it = it->next) {
    if (it->size > 0 && it->ptr != nullptr) {
      ++map_count;
      total_bytes += static_cast<uint64_t>(it->size);
      if (it->shadow != nullptr) {
        uint32_t entry_dirty_pages = 0;
        uint32_t entry_upload_calls = 0;
        uploaded_bytes += FlushDirtyPageRuns4K(
            static_cast<const uint8_t*>(it->ptr),
            static_cast<uint8_t*>(it->shadow),
            static_cast<size_t>(it->size),
            [&](size_t run_off, size_t run_sz) -> bool {
              return fex_vkUploadMappedRange(
                         it->device, it->memory,
                         it->offset + static_cast<VkDeviceSize>(run_off),
                         static_cast<VkDeviceSize>(run_sz),
                         static_cast<const uint8_t*>(it->ptr) + run_off) == VK_SUCCESS;
            },
            &entry_dirty_pages,
            &entry_upload_calls);
        dirty_pages += entry_dirty_pages;
        upload_calls += entry_upload_calls;
      } else {
        ++upload_calls;
        uploaded_bytes += static_cast<uint64_t>(it->size);
        (void)fex_vkUploadMappedRange(it->device, it->memory, it->offset, it->size, it->ptr);
      }
    }
  }
  pthread_mutex_unlock(&g_guest_map_mutex);
  if (VkDebugEnabled()) {
    static uint32_t flush_count = 0;
    if (flush_count < 8u) {
      ++flush_count;
      fprintf(stderr,
              "[fex-vk] FlushAllGuestMaps #%u maps=%u dirtyPages=%u uploadCalls=%u uploadedBytes=%llu totalBytes=%llu\n",
              flush_count, map_count, dirty_pages, upload_calls,
              static_cast<unsigned long long>(uploaded_bytes),
              static_cast<unsigned long long>(total_bytes));
    }
  }
}

} // namespace

extern "C" {

#define VK_FWD(name) \
  decltype(&fex_##name) name __attribute__((alias("fex_" #name)))

VkResult vkCreateInstance(const VkInstanceCreateInfo* a, const void* b, VkInstance* c) {
  const VkResult rc = fex_vkCreateInstance(a, b, c);
  if (VkDebugEnabled()) {
    fprintf(stderr, "[fex-vk] vkCreateInstance rc=%d instance=%p\n", static_cast<int>(rc),
            c ? static_cast<void*>(*c) : nullptr);
  }
  return rc;
}
void vkDestroyInstance(VkInstance a, const void* b) { fex_vkDestroyInstance(a, b); }
VkResult vkEnumeratePhysicalDevices(VkInstance a, uint32_t* b, VkPhysicalDevice* c) { return fex_vkEnumeratePhysicalDevices(a, b, c); }
void vkGetPhysicalDeviceProperties(VkPhysicalDevice a, VkPhysicalDeviceProperties* b) { fex_vkGetPhysicalDeviceProperties(a, b); }
void vkGetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice a, uint32_t* b, VkQueueFamilyProperties* c) { fex_vkGetPhysicalDeviceQueueFamilyProperties(a, b, c); }
void vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice a, VkPhysicalDeviceMemoryProperties* b) { fex_vkGetPhysicalDeviceMemoryProperties(a, b); }
VkResult vkCreateDevice(VkPhysicalDevice a, const VkDeviceCreateInfo* b, const void* c, VkDevice* d) {
  const VkResult rc = fex_vkCreateDevice(a, b, c, d);
  if (VkDebugEnabled()) {
    fprintf(stderr, "[fex-vk] vkCreateDevice rc=%d phys=%p dev=%p\n", static_cast<int>(rc),
            static_cast<void*>(a), d ? static_cast<void*>(*d) : nullptr);
  }
  return rc;
}
void vkDestroyDevice(VkDevice a, const void* b) { fex_vkDestroyDevice(a, b); }
void vkGetDeviceQueue(VkDevice a, uint32_t b, uint32_t c, VkQueue* d) { fex_vkGetDeviceQueue(a, b, c, d); }
VkResult vkCreateSwapchainKHR(VkDevice a, const VkSwapchainCreateInfoKHR* b, const void* c, VkSwapchainKHR* d) {
  const VkResult rc = fex_vkCreateSwapchainKHR(a, b, c, d);
  if (VkDebugEnabled()) {
    fprintf(stderr, "[fex-vk] vkCreateSwapchainKHR rc=%d dev=%p swapchain=%p\n",
            static_cast<int>(rc), static_cast<void*>(a),
            static_cast<const void*>(d ? *d : nullptr));
  }
  return rc;
}
VkResult vkAcquireNextImageKHR(VkDevice a, VkSwapchainKHR b, uint64_t c, VkSemaphore d, VkFence e, uint32_t* f) { return fex_vkAcquireNextImageKHR(a, b, c, d, e, f); }
VkResult vkQueuePresentKHR(VkQueue a, const VkPresentInfoKHR* b) {
  const VkResult rc = fex_vkQueuePresentKHR(a, b);
  if (VkDebugEnabled()) {
    static uint32_t present_count = 0;
    if (present_count < 5u || rc != VK_SUCCESS) {
      ++present_count;
      fprintf(stderr, "[fex-vk] vkQueuePresentKHR #%u rc=%d queue=%p\n", present_count,
              static_cast<int>(rc), static_cast<void*>(a));
    }
  }
  return rc;
}
VkResult vkCreateShaderModule(VkDevice a, const VkShaderModuleCreateInfo* b, const void* c, VkShaderModule* d) { return fex_vkCreateShaderModule(a, b, c, d); }
void vkDestroyShaderModule(VkDevice a, VkShaderModule b, const void* c) { fex_vkDestroyShaderModule(a, b, c); }
VkResult vkCreateBuffer(VkDevice a, const VkBufferCreateInfo* b, const void* c, VkBuffer* d) {
  const VkResult rc = fex_vkCreateBuffer(a, b, c, d);
  if (rc == VK_SUCCESS && b && d && *d) {
    GuestBufferEntry* node = static_cast<GuestBufferEntry*>(calloc(1, sizeof(GuestBufferEntry)));
    if (node) {
      node->buffer = *d;
      node->size = b->size;
      pthread_mutex_lock(&g_guest_map_mutex);
      node->next = g_guest_buffers;
      g_guest_buffers = node;
      pthread_mutex_unlock(&g_guest_map_mutex);
    }
  }
  return rc;
}
VkResult vkAllocateMemory(VkDevice a, const VkMemoryAllocateInfo* b, const void* c, VkDeviceMemory* d) {
  if (VkDebugEnabled()) {
    static uint32_t alloc_count = 0;
    if (alloc_count < 4u) {
      ++alloc_count;
      fprintf(stderr, "[fex-vk] vkAllocateMemory #%u size=%llu memType=%u\n",
              alloc_count,
              static_cast<unsigned long long>(b ? b->allocationSize : 0ull),
              b ? b->memoryTypeIndex : 0u);
    }
  }
  const VkResult rc = fex_vkAllocateMemory(a, b, c, d);
  if (rc == VK_SUCCESS && d && *d && b) {
    GuestAllocEntry* node = static_cast<GuestAllocEntry*>(calloc(1, sizeof(GuestAllocEntry)));
    if (node) {
      node->memory = *d;
      node->size = b->allocationSize;
      pthread_mutex_lock(&g_guest_map_mutex);
      node->next = g_guest_allocs;
      g_guest_allocs = node;
      pthread_mutex_unlock(&g_guest_map_mutex);
    }
  }
  return rc;
}

VkResult vkMapMemory(VkDevice a, VkDeviceMemory b, VkDeviceSize c, VkDeviceSize d, VkFlags e, void** f) {
  if (!f) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkDeviceSize map_size = d;
  if (map_size == VK_WHOLE_SIZE) {
    pthread_mutex_lock(&g_guest_map_mutex);
    const VkDeviceSize alloc_sz = LookupAllocSizeLocked(b);
    pthread_mutex_unlock(&g_guest_map_mutex);
    map_size = (alloc_sz >= c) ? (alloc_sz - c) : 0;
  }
  const size_t alloc_bytes = static_cast<size_t>(map_size > 0 ? map_size : 1);
  size_t mmap_len = 0;
  bool used_mmap = false;
  void* guest_buf = AllocGuestVkMapBuffer(alloc_bytes, &mmap_len, &used_mmap);
  const size_t shadow_len = AlignGuestVkMapLen(alloc_bytes);
  void* shadow_raw = mmap(nullptr, shadow_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  void* shadow = (shadow_raw == MAP_FAILED) ? nullptr : shadow_raw;
  GuestMapEntry* node = static_cast<GuestMapEntry*>(calloc(1, sizeof(GuestMapEntry)));
  if (!guest_buf || !shadow || !node) {
    FreeGuestVkMapBuffer(guest_buf, mmap_len, used_mmap);
    FreeGuestVkMapBuffer(shadow, shadow_len, true);
    free(node);
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  void* host_inout = guest_buf;
  const VkResult rc = fex_vkMapMemory(a, b, c, map_size, e, &host_inout);
  if (rc != VK_SUCCESS) {
    FreeGuestVkMapBuffer(guest_buf, mmap_len, used_mmap);
    FreeGuestVkMapBuffer(shadow, shadow_len, true);
    free(node);
    return rc;
  }
  memcpy(shadow, guest_buf, alloc_bytes);
  node->device = a;
  node->memory = b;
  node->offset = c;
  node->size = map_size;
  node->ptr = guest_buf;
  node->shadow = shadow;
  node->mmap_len = mmap_len;
  node->used_mmap = used_mmap;
  if (VkDebugEnabled()) {
    static uint32_t map_count = 0;
    if (map_count < 4u) {
      ++map_count;
      fprintf(stderr, "[fex-vk] vkMapMemory #%u size=%llu offset=%llu\n",
              map_count,
              static_cast<unsigned long long>(map_size),
              static_cast<unsigned long long>(c));
    }
  }
  pthread_mutex_lock(&g_guest_map_mutex);
  node->next = g_guest_maps;
  g_guest_maps = node;
  pthread_mutex_unlock(&g_guest_map_mutex);
  *f = guest_buf;
  return VK_SUCCESS;
}

void vkUnmapMemory(VkDevice a, VkDeviceMemory b) {
  GuestMapEntry* found = nullptr;
  pthread_mutex_lock(&g_guest_map_mutex);
  GuestMapEntry** prev = &g_guest_maps;
  while (*prev) {
    if ((*prev)->memory == b) {
      found = *prev;
      *prev = found->next;
      break;
    }
    prev = &(*prev)->next;
  }
  pthread_mutex_unlock(&g_guest_map_mutex);
  if (found) {
    if (found->size > 0 && found->ptr) {
      if (found->shadow) {
        (void)FlushDirtyPageRuns4K(
            static_cast<const uint8_t*>(found->ptr),
            static_cast<uint8_t*>(found->shadow),
            static_cast<size_t>(found->size),
            [&](size_t run_off, size_t run_sz) -> bool {
              return fex_vkUploadMappedRange(
                         a, b,
                         found->offset + static_cast<VkDeviceSize>(run_off),
                         static_cast<VkDeviceSize>(run_sz),
                         static_cast<const uint8_t*>(found->ptr) + run_off) == VK_SUCCESS;
            });
      } else {
        (void)fex_vkUploadMappedRange(a, b, found->offset, found->size, found->ptr);
      }
    }
    FreeGuestVkMapBuffer(found->shadow, found->mmap_len, true);
    FreeGuestVkMapBuffer(found->ptr, found->mmap_len, found->used_mmap);
    free(found);
  }
  fex_vkUnmapMemory(a, b);
}

struct FexVkMemoryMapInfoKHR {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  VkDeviceMemory memory;
  VkDeviceSize offset;
  VkDeviceSize size;
};

struct FexVkMemoryUnmapInfoKHR {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  VkDeviceMemory memory;
};

VkResult vkMapMemory2KHR(VkDevice a, const FexVkMemoryMapInfoKHR* b, void** c) {
  if (!b || !c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return vkMapMemory(a, b->memory, b->offset, b->size, b->flags, c);
}

VkResult vkUnmapMemory2KHR(VkDevice a, const FexVkMemoryUnmapInfoKHR* b) {
  if (!b) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  vkUnmapMemory(a, b->memory);
  return VK_SUCCESS;
}

VkResult vkFlushMappedMemoryRanges(VkDevice a, uint32_t b, const VkMappedMemoryRange* c) {
  if (b > 0 && !c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  for (uint32_t i = 0; i < b; ++i) {
    const VkMappedMemoryRange r = c[i];
    void* mapped_ptr = nullptr;
    void* mapped_shadow = nullptr;
    VkDeviceSize mapped_off = 0;
    VkDeviceSize mapped_sz = 0;
    bool found = false;
    pthread_mutex_lock(&g_guest_map_mutex);
    for (GuestMapEntry* it = g_guest_maps; it != nullptr; it = it->next) {
      if (it->memory == r.memory) {
        mapped_ptr = it->ptr;
        mapped_shadow = it->shadow;
        mapped_off = it->offset;
        mapped_sz = it->size;
        found = true;
        break;
      }
    }
    pthread_mutex_unlock(&g_guest_map_mutex);
    if (!found || !mapped_ptr || r.offset < mapped_off) {
      continue;
    }
    const VkDeviceSize rel_off = r.offset - mapped_off;
    if (rel_off >= mapped_sz) {
      continue;
    }
    const VkDeviceSize avail = mapped_sz - rel_off;
    const VkDeviceSize upload_sz = (r.size == VK_WHOLE_SIZE) ? avail : (r.size < avail ? r.size : avail);
    if (upload_sz > 0) {
      const VkResult rc = fex_vkUploadMappedRange(
          a, r.memory, r.offset, upload_sz,
          static_cast<const uint8_t*>(mapped_ptr) + rel_off);
      if (rc != VK_SUCCESS) {
        return rc;
      }
      if (mapped_shadow) {
        memcpy(static_cast<uint8_t*>(mapped_shadow) + rel_off,
               static_cast<const uint8_t*>(mapped_ptr) + rel_off,
               static_cast<size_t>(upload_sz));
      }
    }
  }
  return VK_SUCCESS;
}
VkResult vkBindBufferMemory(VkDevice a, VkBuffer b, VkDeviceMemory c, VkDeviceSize d) { return fex_vkBindBufferMemory(a, b, c, d); }
VkResult vkCreateDescriptorSetLayout(VkDevice a, const VkDescriptorSetLayoutCreateInfo* b, const void* c, VkDescriptorSetLayout* d) { return fex_vkCreateDescriptorSetLayout(a, b, c, d); }
void vkDestroyDescriptorSetLayout(VkDevice a, VkDescriptorSetLayout b, const void* c) { fex_vkDestroyDescriptorSetLayout(a, b, c); }
VkResult vkCreateDescriptorPool(VkDevice a, const VkDescriptorPoolCreateInfo* b, const void* c, VkDescriptorPool* d) { return fex_vkCreateDescriptorPool(a, b, c, d); }
void vkDestroyDescriptorPool(VkDevice a, VkDescriptorPool b, const void* c) { fex_vkDestroyDescriptorPool(a, b, c); }
VkResult vkAllocateDescriptorSets(VkDevice a, const VkDescriptorSetAllocateInfo* b, VkDescriptorSet* c) { return fex_vkAllocateDescriptorSets(a, b, c); }
void vkUpdateDescriptorSets(VkDevice a, uint32_t b, const VkWriteDescriptorSet* c, uint32_t d, const void* e) { fex_vkUpdateDescriptorSets(a, b, c, d, e); }
VkResult vkCreatePipelineLayout(VkDevice a, const VkPipelineLayoutCreateInfo* b, const void* c, VkPipelineLayout* d) { return fex_vkCreatePipelineLayout(a, b, c, d); }
VkResult vkCreateGraphicsPipelines(VkDevice a, void* b, uint32_t c, const VkGraphicsPipelineCreateInfo* d, const void* e, VkPipeline* f) { return fex_vkCreateGraphicsPipelines(a, b, c, d, e, f); }
VkResult vkCreateComputePipelines(VkDevice a, void* b, uint32_t c, const VkComputePipelineCreateInfo* d, const void* e, VkPipeline* f) { return fex_vkCreateComputePipelines(a, b, c, d, e, f); }
VkResult vkCreateCommandPool(VkDevice a, const VkCommandPoolCreateInfo* b, const void* c, VkCommandPool* d) { return fex_vkCreateCommandPool(a, b, c, d); }
VkResult vkAllocateCommandBuffers(VkDevice a, const VkCommandBufferAllocateInfo* b, VkCommandBuffer* c) { return fex_vkAllocateCommandBuffers(a, b, c); }
VkResult vkBeginCommandBuffer(VkCommandBuffer a, const VkCommandBufferBeginInfo* b) { return fex_vkBeginCommandBuffer(a, b); }
void vkCmdBindPipeline(VkCommandBuffer a, uint32_t b, VkPipeline c) { fex_vkCmdBindPipeline(a, b, c); }
void vkCmdBindDescriptorSets(VkCommandBuffer a, uint32_t b, VkPipelineLayout c, uint32_t d, uint32_t e, const VkDescriptorSet* f, uint32_t g, const uint32_t* h) { fex_vkCmdBindDescriptorSets(a, b, c, d, e, f, g, h); }
void vkCmdBeginRenderPass(VkCommandBuffer a, const VkRenderPassBeginInfo* b, uint32_t c) { fex_vkCmdBeginRenderPass(a, b, c); }
void vkCmdBindVertexBuffers(VkCommandBuffer a, uint32_t b, uint32_t c, const VkBuffer* d, const VkDeviceSize* e) { fex_vkCmdBindVertexBuffers(a, b, c, d, e); }
void vkCmdBindIndexBuffer(VkCommandBuffer a, VkBuffer b, VkDeviceSize c, uint32_t d) { fex_vkCmdBindIndexBuffer(a, b, c, d); }
void vkCmdDraw(VkCommandBuffer a, uint32_t b, uint32_t c, uint32_t d, uint32_t e) { fex_vkCmdDraw(a, b, c, d, e); }
void vkCmdDrawIndexed(VkCommandBuffer a, uint32_t b, uint32_t c, uint32_t d, int32_t e, uint32_t f) { fex_vkCmdDrawIndexed(a, b, c, d, e, f); }
void vkCmdDispatch(VkCommandBuffer a, uint32_t b, uint32_t c, uint32_t d) { fex_vkCmdDispatch(a, b, c, d); }
void vkCmdEndRenderPass(VkCommandBuffer a) { fex_vkCmdEndRenderPass(a); }
VkResult vkEndCommandBuffer(VkCommandBuffer a) { return fex_vkEndCommandBuffer(a); }
VkResult vkQueueSubmit(VkQueue a, uint32_t b, const VkSubmitInfo* c, VkFence d) {
  if (VkDebugEnabled()) {
    static uint32_t submit_count = 0;
    if (submit_count < 4u) {
      ++submit_count;
      fprintf(stderr, "[fex-vk] vkQueueSubmit #%u submitCount=%u\n", submit_count, b);
    }
  }
  FlushAllGuestMaps();
  return fex_vkQueueSubmit(a, b, c, d);
}
void SyncGuestShadowsForDevice(VkDevice dev) {
  pthread_mutex_lock(&g_guest_map_mutex);
  for (GuestMapEntry* it = g_guest_maps; it != nullptr; it = it->next) {
    if ((!dev || it->device == dev) && it->ptr && it->shadow && it->size > 0) {
      memcpy(it->shadow, it->ptr, static_cast<size_t>(it->size));
    }
  }
  pthread_mutex_unlock(&g_guest_map_mutex);
}

VkResult vkQueueWaitIdle(VkQueue a) {
  const VkResult rc = fex_vkQueueWaitIdle(a);
  if (rc == VK_SUCCESS) {
    SyncGuestShadowsForDevice(nullptr);
  }
  return rc;
}
VkResult vkDeviceWaitIdle(VkDevice a) {
  const VkResult rc = fex_vkDeviceWaitIdle(a);
  if (rc == VK_SUCCESS) {
    SyncGuestShadowsForDevice(a);
  }
  return rc;
}
VkResult vkEnumerateInstanceExtensionProperties(const char* a, uint32_t* b, VkExtensionProperties* c) { return fex_vkEnumerateInstanceExtensionProperties(a, b, c); }
VkResult vkEnumerateInstanceLayerProperties(uint32_t* a, VkLayerProperties* b) { return fex_vkEnumerateInstanceLayerProperties(a, b); }
VkResult vkEnumerateDeviceExtensionProperties(VkPhysicalDevice a, const char* b, uint32_t* c, VkExtensionProperties* d) { return fex_vkEnumerateDeviceExtensionProperties(a, b, c, d); }
void vkGetPhysicalDeviceFeatures(VkPhysicalDevice a, VkPhysicalDeviceFeatures* b) { fex_vkGetPhysicalDeviceFeatures(a, b); }
VkResult vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice a, uint32_t b, VkSurfaceKHR c, VkBool32* d) {
  const VkResult rc = fex_vkGetPhysicalDeviceSurfaceSupportKHR(a, b, c, d);
  if (VkDebugEnabled()) {
    fprintf(stderr, "[fex-vk] vkGetPhysicalDeviceSurfaceSupportKHR rc=%d qf=%u supported=%u\n",
            static_cast<int>(rc), b, d ? *d : 0u);
  }
  return rc;
}
VkResult vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice a, VkSurfaceKHR b, VkSurfaceCapabilitiesKHR* c) { return fex_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(a, b, c); }
VkResult vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice a, VkSurfaceKHR b, uint32_t* c, VkSurfaceFormatKHR* d) { return fex_vkGetPhysicalDeviceSurfaceFormatsKHR(a, b, c, d); }
VkResult vkGetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice a, VkSurfaceKHR b, uint32_t* c, uint32_t* d) { return fex_vkGetPhysicalDeviceSurfacePresentModesKHR(a, b, c, d); }

struct VkPhysicalDeviceSurfaceInfo2KHR {
  uint32_t sType;
  const void* pNext;
  VkSurfaceKHR surface;
};

struct VkSurfaceCapabilities2KHR {
  uint32_t sType;
  void* pNext;
  VkSurfaceCapabilitiesKHR surfaceCapabilities;
};

struct VkSurfaceFormat2KHR {
  uint32_t sType;
  void* pNext;
  VkSurfaceFormatKHR surfaceFormat;
};

VkResult vkGetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice physicalDevice,
                                                   const VkPhysicalDeviceSurfaceInfo2KHR* pSurfaceInfo,
                                                   VkSurfaceCapabilities2KHR* pSurfaceCapabilities) {
  if (!pSurfaceInfo || !pSurfaceCapabilities) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return fex_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice, pSurfaceInfo->surface,
                                                       &pSurfaceCapabilities->surfaceCapabilities);
}

VkResult vkGetPhysicalDeviceSurfaceFormats2KHR(VkPhysicalDevice physicalDevice,
                                              const VkPhysicalDeviceSurfaceInfo2KHR* pSurfaceInfo,
                                              uint32_t* pSurfaceFormatCount,
                                              VkSurfaceFormat2KHR* pSurfaceFormats) {
  if (!pSurfaceInfo || !pSurfaceFormatCount) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (!pSurfaceFormats) {
    return fex_vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, pSurfaceInfo->surface, pSurfaceFormatCount, nullptr);
  }
  VkSurfaceFormatKHR tmp[16];
  uint32_t count = *pSurfaceFormatCount < 16u ? *pSurfaceFormatCount : 16u;
  const VkResult res = fex_vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, pSurfaceInfo->surface, &count, tmp);
  for (uint32_t i = 0; i < count; ++i) {
    pSurfaceFormats[i].sType = 1000119002u; // VK_STRUCTURE_TYPE_SURFACE_FORMAT_2_KHR
    pSurfaceFormats[i].surfaceFormat = tmp[i];
  }
  *pSurfaceFormatCount = count;
  return res;
}

VkResult vkCreateDebugUtilsMessengerEXT(VkInstance, const void*, const void*, void** pMessenger) {
  if (pMessenger) {
    *pMessenger = reinterpret_cast<void*>(1);
  }
  return VK_SUCCESS;
}

void vkDestroyDebugUtilsMessengerEXT(VkInstance, void*, const void*) {}

void vkSubmitDebugUtilsMessageEXT(VkInstance, uint32_t, uint32_t, const void*) {}
VkResult vkCreateHeadlessSurfaceEXT(VkInstance a, const VkHeadlessSurfaceCreateInfoEXT* b, const void* c, VkSurfaceKHR* d) { return fex_vkCreateHeadlessSurfaceEXT(a, b, c, d); }
VkResult vkCreateXcbSurfaceKHR(VkInstance a, const VkXcbSurfaceCreateInfoKHR* b, const void* c, VkSurfaceKHR* d) {
  const VkResult rc = fex_vkCreateXcbSurfaceKHR(a, b, c, d);
  if (VkDebugEnabled()) {
    fprintf(stderr, "[fex-vk] vkCreateXcbSurfaceKHR rc=%d surface=%p\n", static_cast<int>(rc),
            static_cast<const void*>(d ? *d : nullptr));
  }
  return rc;
}
VkResult vkCreateXlibSurfaceKHR(VkInstance a, const VkXlibSurfaceCreateInfoKHR* b, const void* c, VkSurfaceKHR* d) {
  const VkResult rc = fex_vkCreateXlibSurfaceKHR(a, b, c, d);
  if (VkDebugEnabled()) {
    fprintf(stderr, "[fex-vk] vkCreateXlibSurfaceKHR rc=%d surface=%p\n", static_cast<int>(rc),
            static_cast<const void*>(d ? *d : nullptr));
  }
  return rc;
}
VkResult vkCreateWaylandSurfaceKHR(VkInstance a, const VkWaylandSurfaceCreateInfoKHR* b, const void* c, VkSurfaceKHR* d) { return fex_vkCreateWaylandSurfaceKHR(a, b, c, d); }
void vkDestroySurfaceKHR(VkInstance a, VkSurfaceKHR b, const void* c) { fex_vkDestroySurfaceKHR(a, b, c); }
VkResult vkGetSwapchainImagesKHR(VkDevice a, VkSwapchainKHR b, uint32_t* c, VkImage* d) { return fex_vkGetSwapchainImagesKHR(a, b, c, d); }
VkResult vkCreateImage(VkDevice a, const VkImageCreateInfo* b, const void* c, VkImage* d) { return fex_vkCreateImage(a, b, c, d); }
void vkDestroyImage(VkDevice a, VkImage b, const void* c) { fex_vkDestroyImage(a, b, c); }
void vkGetImageMemoryRequirements(VkDevice a, VkImage b, VkMemoryRequirements* c) { fex_vkGetImageMemoryRequirements(a, b, c); }
VkResult vkBindImageMemory(VkDevice a, VkImage b, VkDeviceMemory c, VkDeviceSize d) { return fex_vkBindImageMemory(a, b, c, d); }
VkResult vkCreateImageView(VkDevice a, const VkImageViewCreateInfo* b, const void* c, VkImageView* d) { return fex_vkCreateImageView(a, b, c, d); }
void vkDestroyImageView(VkDevice a, VkImageView b, const void* c) { fex_vkDestroyImageView(a, b, c); }
VkResult vkCreateSampler(VkDevice a, const VkSamplerCreateInfo* b, const void* c, VkSampler* d) { return fex_vkCreateSampler(a, b, c, d); }
void vkDestroySampler(VkDevice a, VkSampler b, const void* c) { fex_vkDestroySampler(a, b, c); }
void vkGetBufferMemoryRequirements(VkDevice a, VkBuffer b, VkMemoryRequirements* c) { fex_vkGetBufferMemoryRequirements(a, b, c); }
void vkCmdSetViewport(VkCommandBuffer a, uint32_t b, uint32_t c, const VkViewport* d) { fex_vkCmdSetViewport(a, b, c, d); }
void vkCmdSetScissor(VkCommandBuffer a, uint32_t b, uint32_t c, const VkRect2D* d) { fex_vkCmdSetScissor(a, b, c, d); }
void vkCmdPipelineBarrier(VkCommandBuffer a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, const void* f, uint32_t g, const void* h, uint32_t i, const VkImageMemoryBarrier* j) { fex_vkCmdPipelineBarrier(a, b, c, d, e, f, g, h, i, j); }
void vkCmdCopyBufferToImage(VkCommandBuffer a, VkBuffer b, VkImage c, uint32_t d, uint32_t e, const VkBufferImageCopy* f) { fex_vkCmdCopyBufferToImage(a, b, c, d, e, f); }
VkResult vkWaitForFences(VkDevice a, uint32_t b, const VkFence* c, VkBool32 d, uint64_t e) {
  const VkResult rc = fex_vkWaitForFences(a, b, c, d, e);
  if (rc == VK_SUCCESS) {
    SyncGuestShadowsForDevice(a);
  }
  return rc;
}
VkResult vkResetFences(VkDevice a, uint32_t b, const VkFence* c) { return fex_vkResetFences(a, b, c); }
VkResult vkCreateFence(VkDevice a, const VkFenceCreateInfo* b, const void* c, VkFence* d) { return fex_vkCreateFence(a, b, c, d); }
void vkDestroyFence(VkDevice a, VkFence b, const void* c) { fex_vkDestroyFence(a, b, c); }
VkResult vkCreateSemaphore(VkDevice a, const VkSemaphoreCreateInfo* b, const void* c, VkSemaphore* d) { return fex_vkCreateSemaphore(a, b, c, d); }
void vkDestroySemaphore(VkDevice a, VkSemaphore b, const void* c) { fex_vkDestroySemaphore(a, b, c); }
VkResult vkCreateRenderPass(VkDevice a, const VkRenderPassCreateInfo* b, const void* c, VkRenderPass* d) { return fex_vkCreateRenderPass(a, b, c, d); }
void vkDestroyRenderPass(VkDevice a, VkRenderPass b, const void* c) { fex_vkDestroyRenderPass(a, b, c); }
VkResult vkCreateFramebuffer(VkDevice a, const VkFramebufferCreateInfo* b, const void* c, VkFramebuffer* d) { return fex_vkCreateFramebuffer(a, b, c, d); }
void vkDestroyFramebuffer(VkDevice a, VkFramebuffer b, const void* c) { fex_vkDestroyFramebuffer(a, b, c); }
VkResult vkCreatePipelineCache(VkDevice a, const VkPipelineCacheCreateInfo* b, const void* c, VkPipelineCache* d) { return fex_vkCreatePipelineCache(a, b, c, d); }
void vkDestroyPipelineCache(VkDevice a, VkPipelineCache b, const void* c) { fex_vkDestroyPipelineCache(a, b, c); }
void vkDestroyPipeline(VkDevice a, VkPipeline b, const void* c) { fex_vkDestroyPipeline(a, b, c); }
void vkDestroyPipelineLayout(VkDevice a, VkPipelineLayout b, const void* c) { fex_vkDestroyPipelineLayout(a, b, c); }
void vkDestroySwapchainKHR(VkDevice a, VkSwapchainKHR b, const void* c) { fex_vkDestroySwapchainKHR(a, b, c); }
void vkDestroyBuffer(VkDevice a, VkBuffer b, const void* c) {
  if (b) {
    pthread_mutex_lock(&g_guest_map_mutex);
    GuestBufferEntry** prev = &g_guest_buffers;
    while (*prev) {
      if ((*prev)->buffer == b) {
        GuestBufferEntry* dead = *prev;
        *prev = dead->next;
        free(dead);
        break;
      }
      prev = &(*prev)->next;
    }
    pthread_mutex_unlock(&g_guest_map_mutex);
  }
  fex_vkDestroyBuffer(a, b, c);
}
void vkDestroyCommandPool(VkDevice a, VkCommandPool b, const void* c) { fex_vkDestroyCommandPool(a, b, c); }
void vkFreeMemory(VkDevice a, VkDeviceMemory b, const void* c) {
  pthread_mutex_lock(&g_guest_map_mutex);
  GuestMapEntry** map_prev = &g_guest_maps;
  while (*map_prev) {
    if ((*map_prev)->memory == b) {
      GuestMapEntry* dead_map = *map_prev;
      *map_prev = dead_map->next;
      FreeGuestVkMapBuffer(dead_map->shadow, dead_map->mmap_len, true);
      FreeGuestVkMapBuffer(dead_map->ptr, dead_map->mmap_len, dead_map->used_mmap);
      free(dead_map);
    } else {
      map_prev = &(*map_prev)->next;
    }
  }
  GuestAllocEntry** prev = &g_guest_allocs;
  while (*prev) {
    if ((*prev)->memory == b) {
      GuestAllocEntry* dead = *prev;
      *prev = dead->next;
      free(dead);
      break;
    }
    prev = &(*prev)->next;
  }
  pthread_mutex_unlock(&g_guest_map_mutex);
  fex_vkFreeMemory(a, b, c);
}
void vkFreeCommandBuffers(VkDevice a, VkCommandPool b, uint32_t c, const VkCommandBuffer* d) { fex_vkFreeCommandBuffers(a, b, c, d); }
VkResult vkResetCommandBuffer(VkCommandBuffer a, VkFlags b) { return fex_vkResetCommandBuffer(a, b); }
VkResult vkResetCommandPool(VkDevice a, VkCommandPool b, VkFlags c) { return fex_vkResetCommandPool(a, b, c); }
void vkGetImageSubresourceLayout(VkDevice a, VkImage b, const VkImageSubresource* c, VkSubresourceLayout* d) { fex_vkGetImageSubresourceLayout(a, b, c, d); }
void vkGetPhysicalDeviceFormatProperties(VkPhysicalDevice a, uint32_t b, VkFormatProperties* c) { fex_vkGetPhysicalDeviceFormatProperties(a, b, c); }
void vkCmdPushConstants(VkCommandBuffer a, VkPipelineLayout b, VkFlags c, uint32_t d, uint32_t e, const void* f) {
  fex_vkCmdPushConstants(a, b, c, d, e, f);
}
void vkCmdUpdateBuffer(VkCommandBuffer a, VkBuffer b, uint64_t c, uint64_t d, const void* e) {
  fex_vkCmdUpdateBuffer(a, b, c, d, e);
}
void vkGetDeviceQueue2(VkDevice a, const VkDeviceQueueInfo2* b, VkQueue* c) {
  fex_vkGetDeviceQueue2(a, b, c);
}
VkBool32 vkGetPhysicalDeviceXcbPresentationSupportKHR(VkPhysicalDevice a, uint32_t b, void* c, uint32_t d) {
  const VkBool32 ok = fex_vkGetPhysicalDeviceXcbPresentationSupportKHR(a, b, c, d);
  if (VkDebugEnabled()) {
    fprintf(stderr, "[fex-vk] vkGetPhysicalDeviceXcbPresentationSupportKHR qf=%u ok=%u\n", b, ok);
  }
  return ok;
}
VkBool32 vkGetPhysicalDeviceXlibPresentationSupportKHR(VkPhysicalDevice a, uint32_t b, void* c, unsigned long d) {
  const VkBool32 ok = fex_vkGetPhysicalDeviceXlibPresentationSupportKHR(a, b, c, d);
  if (VkDebugEnabled()) {
    fprintf(stderr, "[fex-vk] vkGetPhysicalDeviceXlibPresentationSupportKHR qf=%u ok=%u\n", b, ok);
  }
  return ok;
}
VkBool32 vkGetPhysicalDeviceWaylandPresentationSupportKHR(VkPhysicalDevice a, uint32_t b, void* c) { return fex_vkGetPhysicalDeviceWaylandPresentationSupportKHR(a, b, c); }
VkResult vkEnumerateInstanceVersion(uint32_t* a) { return fex_vkEnumerateInstanceVersion(a); }
VkResult vkEnumerateDeviceLayerProperties(VkPhysicalDevice a, uint32_t* b, VkLayerProperties* c) { return fex_vkEnumerateDeviceLayerProperties(a, b, c); }
void vkCmdCopyBuffer(VkCommandBuffer a, VkBuffer b, VkBuffer c, uint32_t d, const VkBufferCopy* e) { fex_vkCmdCopyBuffer(a, b, c, d, e); }
void vkCmdCopyImage(VkCommandBuffer a, VkImage b, uint32_t c, VkImage d, uint32_t e, uint32_t f, const VkImageCopy* g) { fex_vkCmdCopyImage(a, b, c, d, e, f, g); }
void vkCmdBlitImage(VkCommandBuffer a, VkImage b, uint32_t c, VkImage d, uint32_t e, uint32_t f, const VkImageBlit* g, uint32_t h) { fex_vkCmdBlitImage(a, b, c, d, e, f, g, h); }
void vkCmdBeginRendering(VkCommandBuffer a, const VkRenderingInfo* b) { fex_vkCmdBeginRendering(a, b); }
void vkCmdBeginRenderingKHR(VkCommandBuffer a, const VkRenderingInfo* b) { fex_vkCmdBeginRendering(a, b); }
void vkCmdEndRendering(VkCommandBuffer a) { fex_vkCmdEndRendering(a); }
void vkCmdEndRenderingKHR(VkCommandBuffer a) { fex_vkCmdEndRendering(a); }
void vkCmdDrawIndirect(VkCommandBuffer a, VkBuffer b, VkDeviceSize c, uint32_t d, uint32_t e) {
  fex_vkCmdDrawIndirect(a, b, c, d, e);
}
void vkCmdDrawIndexedIndirect(VkCommandBuffer a, VkBuffer b, VkDeviceSize c, uint32_t d, uint32_t e) {
  fex_vkCmdDrawIndexedIndirect(a, b, c, d, e);
}
void vkCmdDispatchIndirect(VkCommandBuffer a, VkBuffer b, VkDeviceSize c) {
  fex_vkCmdDispatchIndirect(a, b, c);
}
void vkCmdSetBlendConstants(VkCommandBuffer a, const float b[4]) {
  fex_vkCmdSetBlendConstants(a, b);
}
void vkCmdSetStencilReference(VkCommandBuffer a, VkFlags b, uint32_t c) {
  fex_vkCmdSetStencilReference(a, b, c);
}
VkResult vkGetSemaphoreCounterValue(VkDevice a, VkSemaphore b, uint64_t* c) {
  return fex_vkGetSemaphoreCounterValue(a, b, c);
}
VkResult vkGetSemaphoreCounterValueKHR(VkDevice a, VkSemaphore b, uint64_t* c) {
  return fex_vkGetSemaphoreCounterValue(a, b, c);
}
VkResult vkSignalSemaphore(VkDevice a, const VkSemaphoreSignalInfo* b) {
  return fex_vkSignalSemaphore(a, b);
}
VkResult vkSignalSemaphoreKHR(VkDevice a, const VkSemaphoreSignalInfo* b) {
  return fex_vkSignalSemaphore(a, b);
}
VkResult vkWaitSemaphores(VkDevice a, const VkSemaphoreWaitInfo* b, uint64_t c) {
  return fex_vkWaitSemaphores(a, b, c);
}
VkResult vkWaitSemaphoresKHR(VkDevice a, const VkSemaphoreWaitInfo* b, uint64_t c) {
  return fex_vkWaitSemaphores(a, b, c);
}
void vkCmdSetCullMode(VkCommandBuffer a, VkFlags b) { fex_vkCmdSetCullMode(a, b); }
void vkCmdSetCullModeEXT(VkCommandBuffer a, VkFlags b) { fex_vkCmdSetCullMode(a, b); }
void vkCmdSetFrontFace(VkCommandBuffer a, uint32_t b) { fex_vkCmdSetFrontFace(a, b); }
void vkCmdSetFrontFaceEXT(VkCommandBuffer a, uint32_t b) { fex_vkCmdSetFrontFace(a, b); }
void vkCmdSetPrimitiveTopology(VkCommandBuffer a, uint32_t b) { fex_vkCmdSetPrimitiveTopology(a, b); }
void vkCmdSetPrimitiveTopologyEXT(VkCommandBuffer a, uint32_t b) { fex_vkCmdSetPrimitiveTopology(a, b); }
void vkCmdSetDepthTestEnable(VkCommandBuffer a, VkBool32 b) { fex_vkCmdSetDepthTestEnable(a, b); }
void vkCmdSetDepthTestEnableEXT(VkCommandBuffer a, VkBool32 b) { fex_vkCmdSetDepthTestEnable(a, b); }
void vkCmdSetDepthWriteEnable(VkCommandBuffer a, VkBool32 b) { fex_vkCmdSetDepthWriteEnable(a, b); }
void vkCmdSetDepthWriteEnableEXT(VkCommandBuffer a, VkBool32 b) { fex_vkCmdSetDepthWriteEnable(a, b); }
void vkCmdSetDepthCompareOp(VkCommandBuffer a, uint32_t b) { fex_vkCmdSetDepthCompareOp(a, b); }
void vkCmdSetDepthCompareOpEXT(VkCommandBuffer a, uint32_t b) { fex_vkCmdSetDepthCompareOp(a, b); }
void vkCmdSetStencilTestEnable(VkCommandBuffer a, VkBool32 b) { fex_vkCmdSetStencilTestEnable(a, b); }
void vkCmdSetStencilTestEnableEXT(VkCommandBuffer a, VkBool32 b) { fex_vkCmdSetStencilTestEnable(a, b); }
void vkCmdSetViewportWithCount(VkCommandBuffer a, uint32_t b, const VkViewport* c) {
  fex_vkCmdSetViewport(a, 0u, b, c);
}
void vkCmdSetViewportWithCountEXT(VkCommandBuffer a, uint32_t b, const VkViewport* c) {
  fex_vkCmdSetViewport(a, 0u, b, c);
}
void vkCmdSetScissorWithCount(VkCommandBuffer a, uint32_t b, const VkRect2D* c) {
  fex_vkCmdSetScissor(a, 0u, b, c);
}
void vkCmdSetScissorWithCountEXT(VkCommandBuffer a, uint32_t b, const VkRect2D* c) {
  fex_vkCmdSetScissor(a, 0u, b, c);
}
struct GuestVkBaseOut {
  uint32_t sType;
  void* pNext;
};

struct GuestVkPhysicalDeviceVulkan13Features {
  uint32_t sType;
  void* pNext;
  VkBool32 fields[16];
};

static void HardenGuestFeatures2(VkPhysicalDeviceFeatures2* pFeatures) noexcept {
  if (!pFeatures) return;
  pFeatures->features.features[0] = VK_TRUE;  // robustBufferAccess
  pFeatures->features.features[1] = VK_TRUE;  // fullDrawIndexUint32
  pFeatures->features.features[2] = VK_TRUE;  // imageCubeArray
  pFeatures->features.features[3] = VK_TRUE;  // independentBlend
  pFeatures->features.features[4] = VK_TRUE;  // geometryShader
  pFeatures->features.features[5] = VK_TRUE;  // tessellationShader
  pFeatures->features.features[6] = VK_TRUE;  // sampleRateShading
  pFeatures->features.features[7] = VK_TRUE;  // dualSrcBlend
  pFeatures->features.features[8] = VK_TRUE;  // logicOp
  pFeatures->features.features[9] = VK_TRUE;  // multiDrawIndirect
  pFeatures->features.features[10] = VK_TRUE; // drawIndirectFirstInstance
  pFeatures->features.features[11] = VK_TRUE; // depthClamp
  pFeatures->features.features[12] = VK_TRUE; // depthBiasClamp
  pFeatures->features.features[13] = VK_TRUE; // fillModeNonSolid
  pFeatures->features.features[14] = VK_TRUE; // depthBounds
  pFeatures->features.features[18] = VK_TRUE; // multiViewport
  pFeatures->features.features[19] = VK_TRUE; // samplerAnisotropy
  pFeatures->features.features[22] = VK_TRUE; // textureCompressionBC
  pFeatures->features.features[23] = VK_TRUE; // occlusionQueryPrecise
  pFeatures->features.features[24] = VK_TRUE; // pipelineStatisticsQuery
  pFeatures->features.features[25] = VK_TRUE; // vertexPipelineStoresAndAtomics
  pFeatures->features.features[26] = VK_TRUE; // fragmentStoresAndAtomics
  pFeatures->features.features[27] = VK_TRUE; // shaderTessellationAndGeometryPointSize
  pFeatures->features.features[28] = VK_TRUE; // shaderImageGatherExtended
  pFeatures->features.features[31] = VK_TRUE; // shaderStorageImageReadWithoutFormat
  pFeatures->features.features[32] = VK_TRUE; // shaderStorageImageWriteWithoutFormat
  pFeatures->features.features[37] = VK_TRUE; // shaderClipDistance
  pFeatures->features.features[38] = VK_TRUE; // shaderCullDistance
  pFeatures->features.features[39] = VK_TRUE; // shaderFloat64
  pFeatures->features.features[40] = VK_TRUE; // shaderInt64
  pFeatures->features.features[50] = VK_TRUE; // shaderInt16

  int depth = 0;
  for (void* cur = pFeatures->pNext; cur && depth < 64; ++depth) {
    auto* hdr = static_cast<GuestVkBaseOut*>(cur);
    if (hdr->sType == 51u /* VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES */) {
      auto* f12 = static_cast<VkPhysicalDeviceVulkan12Features*>(cur);
      f12->fields[0] = VK_TRUE;  // samplerMirrorClampToEdge
      f12->fields[1] = VK_TRUE;  // drawIndirectCount
      f12->fields[9] = VK_TRUE;  // descriptorIndexing
      f12->fields[31] = VK_TRUE; // scalarBlockLayout
      f12->fields[32] = VK_TRUE; // imagelessFramebuffer
      f12->fields[33] = VK_TRUE; // uniformBufferStandardLayout
      f12->fields[35] = VK_TRUE; // separateDepthStencilLayouts
      f12->fields[36] = VK_TRUE; // hostQueryReset
      f12->fields[37] = VK_TRUE; // timelineSemaphore
      f12->fields[38] = VK_TRUE; // bufferDeviceAddress
    } else if (hdr->sType == 53u /* VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES */) {
      auto* f13 = static_cast<GuestVkPhysicalDeviceVulkan13Features*>(cur);
      f13->fields[0] = VK_TRUE;  // robustImageAccess
      f13->fields[1] = VK_TRUE;  // inlineUniformBlock
      f13->fields[2] = VK_TRUE;  // descriptorBindingInlineUniformBlockUpdateAfterBind
      f13->fields[3] = VK_TRUE;  // pipelineCreationCacheControl
      f13->fields[4] = VK_TRUE;  // privateData
      f13->fields[5] = VK_TRUE;  // shaderDemoteToHelperInvocation
      f13->fields[6] = VK_TRUE;  // shaderTerminateInvocation
      f13->fields[7] = VK_TRUE;  // subgroupSizeControl
      f13->fields[8] = VK_TRUE;  // computeFullSubgroups
      f13->fields[9] = VK_TRUE;  // synchronization2
      f13->fields[11] = VK_TRUE; // shaderZeroInitializeWorkgroupMemory
      f13->fields[12] = VK_TRUE; // dynamicRendering
      f13->fields[13] = VK_TRUE; // shaderIntegerDotProduct
      f13->fields[14] = VK_TRUE; // maintenance4
    } else if (hdr->sType == 49u /* VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES */) {
      auto* f11 = static_cast<VkPhysicalDeviceVulkan11Features*>(cur);
      f11->fields[11] = VK_TRUE; // shaderDrawParameters
    } else if (hdr->sType == 1000267000u /* VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT */) {
      auto* eds = static_cast<VkPhysicalDeviceExtendedDynamicStateFeaturesEXT*>(cur);
      eds->extendedDynamicState = VK_TRUE;
    } else if (hdr->sType == 1000286000u /* VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT */) {
      auto* r2 = static_cast<VkPhysicalDeviceRobustness2FeaturesEXT*>(cur);
      r2->robustBufferAccess2 = VK_TRUE;
      r2->robustImageAccess2 = VK_TRUE;
      r2->nullDescriptor = VK_TRUE;
    } else if (hdr->sType == 1000287002u /* VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT */) {
      auto* cb = static_cast<VkPhysicalDeviceCustomBorderColorFeaturesEXT*>(cur);
      cb->customBorderColors = VK_TRUE;
      cb->customBorderColorWithoutFormat = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES) {
      static_cast<VkPhysicalDeviceDynamicRenderingFeatures*>(cur)->dynamicRendering = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES) {
      static_cast<VkPhysicalDeviceTimelineSemaphoreFeatures*>(cur)->timelineSemaphore = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES) {
      static_cast<VkPhysicalDeviceSynchronization2Features*>(cur)->synchronization2 = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT) {
      auto* tf = static_cast<VkPhysicalDeviceTransformFeedbackFeaturesEXT*>(cur);
      tf->transformFeedback = VK_TRUE;
      tf->geometryStreams = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT) {
      auto* eds2 = static_cast<VkPhysicalDeviceExtendedDynamicState2FeaturesEXT*>(cur);
      eds2->extendedDynamicState2 = VK_TRUE;
      eds2->extendedDynamicState2LogicOp = VK_TRUE;
      eds2->extendedDynamicState2PatchControlPoints = VK_TRUE;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES) {
      static_cast<VkPhysicalDeviceMaintenance4Features*>(cur)->maintenance4 = VK_TRUE;
    }
    cur = hdr->pNext;
  }
}

static void HardenGuestProperties2(VkPhysicalDeviceProperties2* pProperties) noexcept {
  if (!pProperties) return;
  int depth = 0;
  for (void* cur = pProperties->pNext; cur && depth < 64; ++depth) {
    auto* hdr = static_cast<GuestVkBaseOut*>(cur);
    if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES) {
      auto* p11 = static_cast<VkPhysicalDeviceVulkan11Properties*>(cur);
      p11->subgroupSize = 32u;
      p11->deviceNodeMask = 1u;
      p11->maxPerSetDescriptors = 1024u;
      p11->maxMemoryAllocationSize = 256ull * 1024ull * 1024ull;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES) {
      auto* p12 = static_cast<VkPhysicalDeviceVulkan12Properties*>(cur);
      p12->driverID = 1u;
      p12->conformanceVersion[0] = 1u;
      p12->conformanceVersion[1] = 2u;
      p12->maxTimelineSemaphoreValueDifference = 0xFFFFFFFFull;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_PROPERTIES_EXT) {
      auto* r2 = static_cast<VkPhysicalDeviceRobustness2PropertiesEXT*>(cur);
      r2->robustStorageBufferAccessSizeAlignment = 4ull;
      r2->robustUniformBufferAccessSizeAlignment = 256ull;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT) {
      auto* cb = static_cast<VkPhysicalDeviceCustomBorderColorPropertiesEXT*>(cur);
      cb->maxCustomBorderColorSamplers = 4096u;
    } else if (hdr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT) {
      auto* tfp = static_cast<VkPhysicalDeviceTransformFeedbackPropertiesEXT*>(cur);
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
    }
    cur = hdr->pNext;
  }
}

void vkGetPhysicalDeviceFeatures2(VkPhysicalDevice a, VkPhysicalDeviceFeatures2* b) {
  fex_vkGetPhysicalDeviceFeatures2(a, b);
  HardenGuestFeatures2(b);
}
void vkGetPhysicalDeviceFeatures2KHR(VkPhysicalDevice a, VkPhysicalDeviceFeatures2* b) {
  fex_vkGetPhysicalDeviceFeatures2(a, b);
  HardenGuestFeatures2(b);
}
void vkGetPhysicalDeviceProperties2(VkPhysicalDevice a, VkPhysicalDeviceProperties2* b) {
  fex_vkGetPhysicalDeviceProperties2(a, b);
  HardenGuestProperties2(b);
}
void vkGetPhysicalDeviceProperties2KHR(VkPhysicalDevice a, VkPhysicalDeviceProperties2* b) {
  fex_vkGetPhysicalDeviceProperties2(a, b);
  HardenGuestProperties2(b);
}
void vkGetPhysicalDeviceFormatProperties2(VkPhysicalDevice a, uint32_t b, VkFormatProperties2* c) {
  fex_vkGetPhysicalDeviceFormatProperties2(a, b, c);
}
void vkGetPhysicalDeviceFormatProperties2KHR(VkPhysicalDevice a, uint32_t b, VkFormatProperties2* c) {
  fex_vkGetPhysicalDeviceFormatProperties2(a, b, c);
}
VkResult vkCreateDescriptorUpdateTemplate(VkDevice a, const VkDescriptorUpdateTemplateCreateInfo* b,
                                          const void* c, VkDescriptorUpdateTemplate* d) {
  return fex_vkCreateDescriptorUpdateTemplate(a, b, c, d);
}
VkResult vkCreateDescriptorUpdateTemplateKHR(VkDevice a,
                                             const VkDescriptorUpdateTemplateCreateInfo* b,
                                             const void* c, VkDescriptorUpdateTemplate* d) {
  return fex_vkCreateDescriptorUpdateTemplate(a, b, c, d);
}
void vkDestroyDescriptorUpdateTemplate(VkDevice a, VkDescriptorUpdateTemplate b, const void* c) {
  fex_vkDestroyDescriptorUpdateTemplate(a, b, c);
}
void vkDestroyDescriptorUpdateTemplateKHR(VkDevice a, VkDescriptorUpdateTemplate b, const void* c) {
  fex_vkDestroyDescriptorUpdateTemplate(a, b, c);
}
void vkUpdateDescriptorSetWithTemplate(VkDevice a, VkDescriptorSet b,
                                       VkDescriptorUpdateTemplate c, const void* d) {
  fex_vkUpdateDescriptorSetWithTemplate(a, b, c, d);
}
void vkUpdateDescriptorSetWithTemplateKHR(VkDevice a, VkDescriptorSet b,
                                          VkDescriptorUpdateTemplate c, const void* d) {
  fex_vkUpdateDescriptorSetWithTemplate(a, b, c, d);
}
void vkCmdCopyBufferToImage2(VkCommandBuffer a, const VkCopyBufferToImageInfo2* b) {
  fex_vkCmdCopyBufferToImage2(a, b);
}
void vkCmdCopyBufferToImage2KHR(VkCommandBuffer a, const VkCopyBufferToImageInfo2* b) {
  fex_vkCmdCopyBufferToImage2(a, b);
}
void vkCmdCopyBuffer2(VkCommandBuffer a, const VkCopyBufferInfo2* b) {
  fex_vkCmdCopyBuffer2(a, b);
}
void vkCmdCopyBuffer2KHR(VkCommandBuffer a, const VkCopyBufferInfo2* b) {
  fex_vkCmdCopyBuffer2(a, b);
}
void vkCmdBlitImage2(VkCommandBuffer a, const VkBlitImageInfo2* b) {
  fex_vkCmdBlitImage2(a, b);
}
void vkCmdBlitImage2KHR(VkCommandBuffer a, const VkBlitImageInfo2* b) {
  fex_vkCmdBlitImage2(a, b);
}
void vkCmdPipelineBarrier2(VkCommandBuffer a, const VkDependencyInfo* b) {
  fex_vkCmdPipelineBarrier2(a, b);
}
void vkCmdPipelineBarrier2KHR(VkCommandBuffer a, const VkDependencyInfo* b) {
  fex_vkCmdPipelineBarrier2(a, b);
}
VkResult vkQueueSubmit2(VkQueue a, uint32_t b, const VkSubmitInfo2* c, VkFence d) {
  if (VkDebugEnabled()) {
    static uint32_t submit2_count = 0;
    if (submit2_count < 4u) {
      ++submit2_count;
      fprintf(stderr, "[fex-vk] vkQueueSubmit2 #%u submitCount=%u\n", submit2_count, b);
    }
  }
  FlushAllGuestMaps();
  return fex_vkQueueSubmit2(a, b, c, d);
}
VkResult vkQueueSubmit2KHR(VkQueue a, uint32_t b, const VkSubmitInfo2* c, VkFence d) {
  if (VkDebugEnabled()) {
    static uint32_t submit2khr_count = 0;
    if (submit2khr_count < 4u) {
      ++submit2khr_count;
      fprintf(stderr, "[fex-vk] vkQueueSubmit2KHR #%u submitCount=%u\n", submit2khr_count, b);
    }
  }
  FlushAllGuestMaps();
  return fex_vkQueueSubmit2(a, b, c, d);
}
VkResult vkCreateRenderPass2(VkDevice a, const VkRenderPassCreateInfo2* b, const void* c,
                             VkRenderPass* d) {
  return fex_vkCreateRenderPass2(a, b, c, d);
}
VkResult vkCreateRenderPass2KHR(VkDevice a, const VkRenderPassCreateInfo2* b, const void* c,
                                VkRenderPass* d) {
  return fex_vkCreateRenderPass2(a, b, c, d);
}
void vkCmdBeginRenderPass2(VkCommandBuffer a, const VkRenderPassBeginInfo* b,
                           const VkSubpassBeginInfo* c) {
  fex_vkCmdBeginRenderPass2(a, b, c);
}
void vkCmdBeginRenderPass2KHR(VkCommandBuffer a, const VkRenderPassBeginInfo* b,
                              const VkSubpassBeginInfo* c) {
  fex_vkCmdBeginRenderPass2(a, b, c);
}
void vkCmdNextSubpass2(VkCommandBuffer a, const VkSubpassBeginInfo* b, const VkSubpassEndInfo* c) {
  fex_vkCmdNextSubpass2(a, b, c);
}
void vkCmdNextSubpass2KHR(VkCommandBuffer a, const VkSubpassBeginInfo* b,
                          const VkSubpassEndInfo* c) {
  fex_vkCmdNextSubpass2(a, b, c);
}
void vkCmdEndRenderPass2(VkCommandBuffer a, const VkSubpassEndInfo* b) {
  fex_vkCmdEndRenderPass2(a, b);
}
void vkCmdEndRenderPass2KHR(VkCommandBuffer a, const VkSubpassEndInfo* b) {
  fex_vkCmdEndRenderPass2(a, b);
}
void vkCmdCopyImageToBuffer(VkCommandBuffer a, VkImage b, uint32_t c, VkBuffer d, uint32_t e,
                            const VkBufferImageCopy* f) {
  fex_vkCmdCopyImageToBuffer(a, b, c, d, e, f);
}
void vkCmdCopyImageToBuffer2(VkCommandBuffer a, const VkCopyImageToBufferInfo2* b) {
  fex_vkCmdCopyImageToBuffer2(a, b);
}
void vkCmdCopyImageToBuffer2KHR(VkCommandBuffer a, const VkCopyImageToBufferInfo2* b) {
  fex_vkCmdCopyImageToBuffer2(a, b);
}
void vkCmdClearColorImage(VkCommandBuffer a, VkImage b, uint32_t c, const VkClearColorValue* d,
                          uint32_t e, const VkImageSubresourceRange* f) {
  fex_vkCmdClearColorImage(a, b, c, d, e, f);
}
void vkCmdClearDepthStencilImage(VkCommandBuffer a, VkImage b, uint32_t c,
                                 const VkClearDepthStencilValue* d, uint32_t e,
                                 const VkImageSubresourceRange* f) {
  fex_vkCmdClearDepthStencilImage(a, b, c, d, e, f);
}
void vkCmdClearAttachments(VkCommandBuffer a, uint32_t b, const VkClearAttachment* c, uint32_t d,
                           const VkClearRect* e) {
  fex_vkCmdClearAttachments(a, b, c, d, e);
}
void vkCmdResolveImage(VkCommandBuffer a, VkImage b, uint32_t c, VkImage d, uint32_t e,
                       uint32_t f, const VkImageResolve* g) {
  fex_vkCmdResolveImage(a, b, c, d, e, f, g);
}
void vkCmdResolveImage2(VkCommandBuffer a, const VkResolveImageInfo2* b) {
  fex_vkCmdResolveImage2(a, b);
}
void vkCmdResolveImage2KHR(VkCommandBuffer a, const VkResolveImageInfo2* b) {
  fex_vkCmdResolveImage2(a, b);
}
void vkCmdSetDepthBias(VkCommandBuffer a, float b, float c, float d) {
  fex_vkCmdSetDepthBias(a, b, c, d);
}
VkResult vkCreateQueryPool(VkDevice a, const VkQueryPoolCreateInfo* b, const void* c,
                           VkQueryPool* d) {
  return fex_vkCreateQueryPool(a, b, c, d);
}
void vkDestroyQueryPool(VkDevice a, VkQueryPool b, const void* c) {
  fex_vkDestroyQueryPool(a, b, c);
}
void vkCmdResetQueryPool(VkCommandBuffer a, VkQueryPool b, uint32_t c, uint32_t d) {
  fex_vkCmdResetQueryPool(a, b, c, d);
}
void vkResetQueryPool(VkDevice a, VkQueryPool b, uint32_t c, uint32_t d) {
  fex_vkResetQueryPool(a, b, c, d);
}
void vkResetQueryPoolEXT(VkDevice a, VkQueryPool b, uint32_t c, uint32_t d) {
  fex_vkResetQueryPool(a, b, c, d);
}
void vkCmdBeginQuery(VkCommandBuffer a, VkQueryPool b, uint32_t c, VkFlags d) {
  fex_vkCmdBeginQuery(a, b, c, d);
}
void vkCmdEndQuery(VkCommandBuffer a, VkQueryPool b, uint32_t c) {
  fex_vkCmdEndQuery(a, b, c);
}
void vkCmdWriteTimestamp(VkCommandBuffer a, uint32_t b, VkQueryPool c, uint32_t d) {
  fex_vkCmdWriteTimestamp(a, b, c, d);
}
void vkCmdWriteTimestamp2(VkCommandBuffer a, uint64_t b, VkQueryPool c, uint32_t d) {
  fex_vkCmdWriteTimestamp2(a, b, c, d);
}
void vkCmdWriteTimestamp2KHR(VkCommandBuffer a, uint64_t b, VkQueryPool c, uint32_t d) {
  fex_vkCmdWriteTimestamp2(a, b, c, d);
}
VkResult vkGetQueryPoolResults(VkDevice a, VkQueryPool b, uint32_t c, uint32_t d, size_t e,
                               void* f, VkDeviceSize g, VkFlags h) {
  return fex_vkGetQueryPoolResults(a, b, c, d, e, f, g, h);
}
void vkGetPhysicalDeviceMemoryProperties2(VkPhysicalDevice a,
                                          VkPhysicalDeviceMemoryProperties2* b) {
  fex_vkGetPhysicalDeviceMemoryProperties2(a, b);
}
void vkGetPhysicalDeviceMemoryProperties2KHR(VkPhysicalDevice a,
                                             VkPhysicalDeviceMemoryProperties2* b) {
  fex_vkGetPhysicalDeviceMemoryProperties2(a, b);
}
void vkGetPhysicalDeviceQueueFamilyProperties2(VkPhysicalDevice a, uint32_t* b,
                                               VkQueueFamilyProperties2* c) {
  fex_vkGetPhysicalDeviceQueueFamilyProperties2(a, b, c);
}
void vkGetPhysicalDeviceQueueFamilyProperties2KHR(VkPhysicalDevice a, uint32_t* b,
                                                  VkQueueFamilyProperties2* c) {
  fex_vkGetPhysicalDeviceQueueFamilyProperties2(a, b, c);
}
VkResult vkGetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice a,
                                                   const VkPhysicalDeviceImageFormatInfo2* b,
                                                   VkImageFormatProperties2* c) {
  return fex_vkGetPhysicalDeviceImageFormatProperties2(a, b, c);
}
VkResult vkGetPhysicalDeviceImageFormatProperties2KHR(VkPhysicalDevice a,
                                                      const VkPhysicalDeviceImageFormatInfo2* b,
                                                      VkImageFormatProperties2* c) {
  return fex_vkGetPhysicalDeviceImageFormatProperties2(a, b, c);
}
void vkGetBufferMemoryRequirements2(VkDevice a, const VkBufferMemoryRequirementsInfo2* b,
                                    VkMemoryRequirements2* c) {
  fex_vkGetBufferMemoryRequirements2(a, b, c);
}
void vkGetBufferMemoryRequirements2KHR(VkDevice a, const VkBufferMemoryRequirementsInfo2* b,
                                       VkMemoryRequirements2* c) {
  fex_vkGetBufferMemoryRequirements2(a, b, c);
}
void vkGetImageMemoryRequirements2(VkDevice a, const VkImageMemoryRequirementsInfo2* b,
                                   VkMemoryRequirements2* c) {
  fex_vkGetImageMemoryRequirements2(a, b, c);
}
void vkGetImageMemoryRequirements2KHR(VkDevice a, const VkImageMemoryRequirementsInfo2* b,
                                      VkMemoryRequirements2* c) {
  fex_vkGetImageMemoryRequirements2(a, b, c);
}
VkResult vkBindBufferMemory2(VkDevice a, uint32_t b, const VkBindBufferMemoryInfo* c) {
  return fex_vkBindBufferMemory2(a, b, c);
}
VkResult vkBindBufferMemory2KHR(VkDevice a, uint32_t b, const VkBindBufferMemoryInfo* c) {
  return fex_vkBindBufferMemory2(a, b, c);
}
VkResult vkBindImageMemory2(VkDevice a, uint32_t b, const VkBindImageMemoryInfo* c) {
  return fex_vkBindImageMemory2(a, b, c);
}
VkResult vkBindImageMemory2KHR(VkDevice a, uint32_t b, const VkBindImageMemoryInfo* c) {
  return fex_vkBindImageMemory2(a, b, c);
}
void vkGetDescriptorSetLayoutSupport(VkDevice a, const VkDescriptorSetLayoutCreateInfo* b,
                                     VkDescriptorSetLayoutSupport* c) {
  fex_vkGetDescriptorSetLayoutSupport(a, b, c);
}
void vkGetDescriptorSetLayoutSupportKHR(VkDevice a, const VkDescriptorSetLayoutCreateInfo* b,
                                        VkDescriptorSetLayoutSupport* c) {
  fex_vkGetDescriptorSetLayoutSupport(a, b, c);
}
void vkTrimCommandPool(VkDevice a, VkCommandPool b, VkFlags c) {
  fex_vkTrimCommandPool(a, b, c);
}
void vkTrimCommandPoolKHR(VkDevice a, VkCommandPool b, VkFlags c) {
  fex_vkTrimCommandPool(a, b, c);
}
VkResult vkGetPipelineCacheData(VkDevice a, VkPipelineCache b, size_t* c, void* d) {
  return fex_vkGetPipelineCacheData(a, b, c, d);
}
VkResult vkMergePipelineCaches(VkDevice a, VkPipelineCache b, uint32_t c,
                               const VkPipelineCache* d) {
  return fex_vkMergePipelineCaches(a, b, c, d);
}
VkResult vkGetFenceStatus(VkDevice a, VkFence b) { return fex_vkGetFenceStatus(a, b); }
VkResult vkResetDescriptorPool(VkDevice a, VkDescriptorPool b, VkFlags c) {
  return fex_vkResetDescriptorPool(a, b, c);
}
VkResult vkFreeDescriptorSets(VkDevice, VkDescriptorPool, uint32_t, const void*) {
  return VK_SUCCESS;
}
void vkCmdFillBuffer(VkCommandBuffer cmd, VkBuffer dstBuffer, VkDeviceSize dstOffset,
                     VkDeviceSize size, uint32_t data) {
  if (!cmd || !dstBuffer || size == 0u) {
    return;
  }
  VkDeviceSize fill_bytes = size;
  if (size == VK_WHOLE_SIZE) {
    pthread_mutex_lock(&g_guest_map_mutex);
    const VkDeviceSize buf_sz = LookupBufferSizeLocked(dstBuffer);
    pthread_mutex_unlock(&g_guest_map_mutex);
    if (buf_sz <= dstOffset) {
      return;
    }
    fill_bytes = buf_sz - dstOffset;
  }
  fill_bytes &= ~VkDeviceSize(3u);
  if (fill_bytes == 0u) {
    return;
  }
  uint32_t pattern[1024];
  const VkDeviceSize max_chunk = sizeof(pattern);
  const size_t init_words = static_cast<size_t>((fill_bytes < max_chunk ? fill_bytes : max_chunk) / sizeof(uint32_t));
  for (size_t i = 0; i < init_words; ++i) {
    pattern[i] = data;
  }
  for (VkDeviceSize off = 0u; off < fill_bytes; off += max_chunk) {
    const VkDeviceSize rem = fill_bytes - off;
    const VkDeviceSize chunk = (rem < max_chunk) ? rem : max_chunk;
    fex_vkCmdUpdateBuffer(cmd, dstBuffer, dstOffset + off, chunk, pattern);
  }
}
void vkGetRenderAreaGranularity(VkDevice, VkRenderPass, VkExtent2D* pGranularity) {
  if (pGranularity) {
    pGranularity->width = 1u;
    pGranularity->height = 1u;
  }
}
void vkGetPhysicalDeviceExternalSemaphoreProperties(
    VkPhysicalDevice a, const VkPhysicalDeviceExternalSemaphoreInfo* b,
    VkExternalSemaphoreProperties* c) {
  fex_vkGetPhysicalDeviceExternalSemaphoreProperties(a, b, c);
}
void vkGetPhysicalDeviceExternalSemaphorePropertiesKHR(
    VkPhysicalDevice a, const VkPhysicalDeviceExternalSemaphoreInfo* b,
    VkExternalSemaphoreProperties* c) {
  fex_vkGetPhysicalDeviceExternalSemaphoreProperties(a, b, c);
}
void vkGetPhysicalDeviceExternalBufferProperties(
    VkPhysicalDevice a, const VkPhysicalDeviceExternalBufferInfo* b,
    VkExternalBufferProperties* c) {
  fex_vkGetPhysicalDeviceExternalBufferProperties(a, b, c);
}
void vkGetPhysicalDeviceExternalBufferPropertiesKHR(
    VkPhysicalDevice a, const VkPhysicalDeviceExternalBufferInfo* b,
    VkExternalBufferProperties* c) {
  fex_vkGetPhysicalDeviceExternalBufferProperties(a, b, c);
}
void vkGetPhysicalDeviceExternalFenceProperties(
    VkPhysicalDevice a, const VkPhysicalDeviceExternalFenceInfo* b,
    VkExternalFenceProperties* c) {
  fex_vkGetPhysicalDeviceExternalFenceProperties(a, b, c);
}
void vkGetPhysicalDeviceExternalFencePropertiesKHR(
    VkPhysicalDevice a, const VkPhysicalDeviceExternalFenceInfo* b,
    VkExternalFenceProperties* c) {
  fex_vkGetPhysicalDeviceExternalFenceProperties(a, b, c);
}
VkResult vkCreateSamplerYcbcrConversion(VkDevice a, const VkSamplerYcbcrConversionCreateInfo* b,
                                        const void* c, VkSamplerYcbcrConversion* d) {
  return fex_vkCreateSamplerYcbcrConversion(a, b, c, d);
}
VkResult vkCreateSamplerYcbcrConversionKHR(VkDevice a, const VkSamplerYcbcrConversionCreateInfo* b,
                                           const void* c, VkSamplerYcbcrConversion* d) {
  return fex_vkCreateSamplerYcbcrConversion(a, b, c, d);
}
void vkDestroySamplerYcbcrConversion(VkDevice a, VkSamplerYcbcrConversion b, const void* c) {
  fex_vkDestroySamplerYcbcrConversion(a, b, c);
}
void vkDestroySamplerYcbcrConversionKHR(VkDevice a, VkSamplerYcbcrConversion b, const void* c) {
  fex_vkDestroySamplerYcbcrConversion(a, b, c);
}
void vkCmdBindVertexBuffers2(VkCommandBuffer a, uint32_t b, uint32_t c, const VkBuffer* d,
                             const VkDeviceSize* e, const VkDeviceSize* f,
                             const VkDeviceSize* g) {
  fex_vkCmdBindVertexBuffers2(a, b, c, d, e, f, g);
}
void vkCmdBindVertexBuffers2EXT(VkCommandBuffer a, uint32_t b, uint32_t c, const VkBuffer* d,
                                const VkDeviceSize* e, const VkDeviceSize* f,
                                const VkDeviceSize* g) {
  fex_vkCmdBindVertexBuffers2(a, b, c, d, e, f, g);
}
void vkCmdSetPatchControlPointsEXT(VkCommandBuffer a, uint32_t b) {
  fex_vkCmdSetPatchControlPointsEXT(a, b);
}
void vkCmdSetRasterizerDiscardEnable(VkCommandBuffer a, VkBool32 b) {
  fex_vkCmdSetRasterizerDiscardEnable(a, b);
}
void vkCmdSetRasterizerDiscardEnableEXT(VkCommandBuffer a, VkBool32 b) {
  fex_vkCmdSetRasterizerDiscardEnable(a, b);
}
void vkCmdSetDepthBiasEnable(VkCommandBuffer a, VkBool32 b) {
  fex_vkCmdSetDepthBiasEnable(a, b);
}
void vkCmdSetDepthBiasEnableEXT(VkCommandBuffer a, VkBool32 b) {
  fex_vkCmdSetDepthBiasEnable(a, b);
}
void vkCmdSetLogicOpEXT(VkCommandBuffer a, uint32_t b) { fex_vkCmdSetLogicOpEXT(a, b); }
void vkCmdSetPrimitiveRestartEnable(VkCommandBuffer a, VkBool32 b) {
  fex_vkCmdSetPrimitiveRestartEnable(a, b);
}
void vkCmdSetPrimitiveRestartEnableEXT(VkCommandBuffer a, VkBool32 b) {
  fex_vkCmdSetPrimitiveRestartEnable(a, b);
}

typedef uint64_t VkPrivateDataSlot;

typedef struct VkDeviceBufferMemoryRequirements {
  uint32_t sType;
  const void* pNext;
  const VkBufferCreateInfo* pCreateInfo;
} VkDeviceBufferMemoryRequirements;

typedef struct VkDeviceImageMemoryRequirements {
  uint32_t sType;
  const void* pNext;
  const VkImageCreateInfo* pCreateInfo;
  uint32_t planeAspect;
} VkDeviceImageMemoryRequirements;

namespace {
struct PrivateDataEntry {
  VkPrivateDataSlot slot;
  uint64_t object_handle;
  uint64_t data;
  bool in_use;
};

constexpr size_t kMaxPrivateDataEntries = 1024;
PrivateDataEntry g_private_data_entries[kMaxPrivateDataEntries] = {};
uint64_t g_next_private_data_slot = 1;
pthread_mutex_t g_private_data_mutex = PTHREAD_MUTEX_INITIALIZER;
} // namespace

VkResult vkGetPhysicalDeviceToolProperties(VkPhysicalDevice, uint32_t* pToolCount, void*) {
  if (pToolCount) {
    *pToolCount = 0;
  }
  return VK_SUCCESS;
}
VkResult vkGetPhysicalDeviceToolPropertiesEXT(VkPhysicalDevice physicalDevice, uint32_t* pToolCount, void* pToolProperties) {
  return vkGetPhysicalDeviceToolProperties(physicalDevice, pToolCount, pToolProperties);
}

VkResult vkCreatePrivateDataSlot(VkDevice, const void*, const void*, VkPrivateDataSlot* pPrivateDataSlot) {
  if (!pPrivateDataSlot) {
    return VK_SUCCESS;
  }
  pthread_mutex_lock(&g_private_data_mutex);
  *pPrivateDataSlot = g_next_private_data_slot++;
  pthread_mutex_unlock(&g_private_data_mutex);
  return VK_SUCCESS;
}
VkResult vkCreatePrivateDataSlotEXT(VkDevice device, const void* pCreateInfo, const void* pAllocator, VkPrivateDataSlot* pPrivateDataSlot) {
  return vkCreatePrivateDataSlot(device, pCreateInfo, pAllocator, pPrivateDataSlot);
}

void vkDestroyPrivateDataSlot(VkDevice, VkPrivateDataSlot privateDataSlot, const void*) {
  if (privateDataSlot == 0) {
    return;
  }
  pthread_mutex_lock(&g_private_data_mutex);
  for (size_t i = 0; i < kMaxPrivateDataEntries; ++i) {
    if (g_private_data_entries[i].in_use && g_private_data_entries[i].slot == privateDataSlot) {
      g_private_data_entries[i].in_use = false;
    }
  }
  pthread_mutex_unlock(&g_private_data_mutex);
}
void vkDestroyPrivateDataSlotEXT(VkDevice device, VkPrivateDataSlot privateDataSlot, const void* pAllocator) {
  vkDestroyPrivateDataSlot(device, privateDataSlot, pAllocator);
}

VkResult vkSetPrivateData(VkDevice, uint32_t, uint64_t objectHandle, VkPrivateDataSlot privateDataSlot, uint64_t data) {
  pthread_mutex_lock(&g_private_data_mutex);
  size_t free_idx = kMaxPrivateDataEntries;
  for (size_t i = 0; i < kMaxPrivateDataEntries; ++i) {
    if (g_private_data_entries[i].in_use) {
      if (g_private_data_entries[i].slot == privateDataSlot && g_private_data_entries[i].object_handle == objectHandle) {
        g_private_data_entries[i].data = data;
        pthread_mutex_unlock(&g_private_data_mutex);
        return VK_SUCCESS;
      }
    } else if (free_idx == kMaxPrivateDataEntries) {
      free_idx = i;
    }
  }
  if (free_idx < kMaxPrivateDataEntries) {
    g_private_data_entries[free_idx] = {privateDataSlot, objectHandle, data, true};
    pthread_mutex_unlock(&g_private_data_mutex);
    return VK_SUCCESS;
  }
  pthread_mutex_unlock(&g_private_data_mutex);
  return -1; // VK_ERROR_OUT_OF_HOST_MEMORY
}
VkResult vkSetPrivateDataEXT(VkDevice device, uint32_t objectType, uint64_t objectHandle, VkPrivateDataSlot privateDataSlot, uint64_t data) {
  return vkSetPrivateData(device, objectType, objectHandle, privateDataSlot, data);
}

void vkGetPrivateData(VkDevice, uint32_t, uint64_t objectHandle, VkPrivateDataSlot privateDataSlot, uint64_t* pData) {
  if (!pData) {
    return;
  }
  *pData = 0;
  pthread_mutex_lock(&g_private_data_mutex);
  for (size_t i = 0; i < kMaxPrivateDataEntries; ++i) {
    if (g_private_data_entries[i].in_use && g_private_data_entries[i].slot == privateDataSlot &&
        g_private_data_entries[i].object_handle == objectHandle) {
      *pData = g_private_data_entries[i].data;
      break;
    }
  }
  pthread_mutex_unlock(&g_private_data_mutex);
}
void vkGetPrivateDataEXT(VkDevice device, uint32_t objectType, uint64_t objectHandle, VkPrivateDataSlot privateDataSlot, uint64_t* pData) {
  vkGetPrivateData(device, objectType, objectHandle, privateDataSlot, pData);
}

void vkGetDeviceBufferMemoryRequirements(VkDevice, const VkDeviceBufferMemoryRequirements* pInfo, VkMemoryRequirements2* pMemoryRequirements) {
  if (!pMemoryRequirements) {
    return;
  }
  VkDeviceSize size = 256;
  if (pInfo && pInfo->pCreateInfo && pInfo->pCreateInfo->size > 0) {
    size = (pInfo->pCreateInfo->size + 255ull) & ~255ull;
  }
  pMemoryRequirements->memoryRequirements.size = size;
  pMemoryRequirements->memoryRequirements.alignment = 256;
  pMemoryRequirements->memoryRequirements.memoryTypeBits = 0x3u;
}
void vkGetDeviceBufferMemoryRequirementsKHR(VkDevice device, const VkDeviceBufferMemoryRequirements* pInfo, VkMemoryRequirements2* pMemoryRequirements) {
  vkGetDeviceBufferMemoryRequirements(device, pInfo, pMemoryRequirements);
}

void vkGetDeviceImageMemoryRequirements(VkDevice, const VkDeviceImageMemoryRequirements* pInfo, VkMemoryRequirements2* pMemoryRequirements) {
  if (!pMemoryRequirements) {
    return;
  }
  VkDeviceSize size = 4096;
  if (pInfo && pInfo->pCreateInfo) {
    const VkExtent3D& ext = pInfo->pCreateInfo->extent;
    const uint64_t w = ext.width ? ext.width : 1u;
    const uint64_t h = ext.height ? ext.height : 1u;
    const uint64_t d = ext.depth ? ext.depth : 1u;
    const uint64_t layers = pInfo->pCreateInfo->arrayLayers ? pInfo->pCreateInfo->arrayLayers : 1u;
    const uint64_t raw = w * h * d * layers * 4ull;
    size = (raw + 255ull) & ~255ull;
    if (size == 0) {
      size = 256;
    }
  }
  pMemoryRequirements->memoryRequirements.size = size;
  pMemoryRequirements->memoryRequirements.alignment = 256;
  pMemoryRequirements->memoryRequirements.memoryTypeBits = 0x3u;
}
void vkGetDeviceImageMemoryRequirementsKHR(VkDevice device, const VkDeviceImageMemoryRequirements* pInfo, VkMemoryRequirements2* pMemoryRequirements) {
  vkGetDeviceImageMemoryRequirements(device, pInfo, pMemoryRequirements);
}

// --- Wave 91: Core 1.3 & EXT_extended_dynamic_state3 / EXT_transform_feedback procs ---
struct GuestBufferView {
  uint32_t magic;
};

struct GuestEvent {
  uint32_t state;
};

struct GuestBufferDeviceAddressInfo {
  uint32_t sType;
  const void* pNext;
  VkBuffer buffer;
};

struct GuestCopyImageInfo2 {
  uint32_t sType;
  const void* pNext;
  VkImage srcImage;
  uint32_t srcImageLayout;
  VkImage dstImage;
  uint32_t dstImageLayout;
  uint32_t regionCount;
  const void* pRegions;
};

struct GuestImageCopy2 {
  uint32_t sType;
  const void* pNext;
  VkImageCopy copy;
};

struct GuestImageSubresource2 {
  uint32_t sType;
  const void* pNext;
  VkImageSubresource imageSubresource;
};

struct GuestSubresourceLayout2 {
  uint32_t sType;
  void* pNext;
  VkSubresourceLayout subresourceLayout;
};

VkResult vkCreateBufferView(VkDevice, const void*, const void*, void** pView) {
  if (!pView) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  GuestBufferView* view = static_cast<GuestBufferView*>(calloc(1, sizeof(GuestBufferView)));
  if (!view) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  view->magic = 0x42565731u;
  *pView = view;
  if (VkDebugEnabled()) {
    static uint32_t bv_count = 0;
    const uint32_t idx = __atomic_fetch_add(&bv_count, 1u, __ATOMIC_RELAXED);
    if (idx < 4u) {
      fprintf(stderr, "[fex-vk] vkCreateBufferView #%u view=%p\n", idx + 1u,
              static_cast<void*>(view));
    }
  }
  return VK_SUCCESS;
}
void vkDestroyBufferView(VkDevice, void* view, const void*) {
  free(view);
}

VkResult vkCreateEvent(VkDevice, const void*, const void*, void** pEvent) {
  if (!pEvent) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  GuestEvent* ev = static_cast<GuestEvent*>(calloc(1, sizeof(GuestEvent)));
  if (!ev) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  __atomic_store_n(&ev->state, 2u, __ATOMIC_RELAXED);
  *pEvent = ev;
  return VK_SUCCESS;
}
void vkDestroyEvent(VkDevice, void* event, const void*) {
  free(event);
}
VkResult vkGetEventStatus(VkDevice, void* event) {
  if (!event) {
    return static_cast<VkResult>(2);
  }
  return static_cast<VkResult>(
      __atomic_load_n(&static_cast<GuestEvent*>(event)->state, __ATOMIC_ACQUIRE));
}
VkResult vkSetEvent(VkDevice, void* event) {
  if (event) {
    __atomic_store_n(&static_cast<GuestEvent*>(event)->state, 1u, __ATOMIC_RELEASE);
  }
  return VK_SUCCESS;
}
VkResult vkResetEvent(VkDevice, void* event) {
  if (event) {
    __atomic_store_n(&static_cast<GuestEvent*>(event)->state, 2u, __ATOMIC_RELEASE);
  }
  return VK_SUCCESS;
}
void vkCmdSetEvent(VkCommandBuffer, void* event, uint32_t) {
  if (event) {
    __atomic_store_n(&static_cast<GuestEvent*>(event)->state, 1u, __ATOMIC_RELEASE);
  }
}
void vkCmdSetEvent2(VkCommandBuffer, void* event, const void*) {
  if (event) {
    __atomic_store_n(&static_cast<GuestEvent*>(event)->state, 1u, __ATOMIC_RELEASE);
  }
}
void vkCmdSetEvent2KHR(VkCommandBuffer, void* event, const void*) {
  if (event) {
    __atomic_store_n(&static_cast<GuestEvent*>(event)->state, 1u, __ATOMIC_RELEASE);
  }
}
void vkCmdResetEvent(VkCommandBuffer, void* event, uint32_t) {
  if (event) {
    __atomic_store_n(&static_cast<GuestEvent*>(event)->state, 2u, __ATOMIC_RELEASE);
  }
}
void vkCmdResetEvent2(VkCommandBuffer, void* event, uint64_t) {
  if (event) {
    __atomic_store_n(&static_cast<GuestEvent*>(event)->state, 2u, __ATOMIC_RELEASE);
  }
}
void vkCmdResetEvent2KHR(VkCommandBuffer, void* event, uint64_t) {
  if (event) {
    __atomic_store_n(&static_cast<GuestEvent*>(event)->state, 2u, __ATOMIC_RELEASE);
  }
}
void vkCmdWaitEvents(VkCommandBuffer, uint32_t, const void* const*, uint32_t, uint32_t, uint32_t,
                     const void*, uint32_t, const void*, uint32_t, const void*) {}
void vkCmdWaitEvents2(VkCommandBuffer, uint32_t, const void* const*, const void*) {}
void vkCmdWaitEvents2KHR(VkCommandBuffer, uint32_t, const void* const*, const void*) {}

VkResult vkInvalidateMappedMemoryRanges(VkDevice a, uint32_t b, const void* c) {
  if (b > 0 && !c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  const VkMappedMemoryRange* ranges = static_cast<const VkMappedMemoryRange*>(c);
  for (uint32_t i = 0; i < b; ++i) {
    const VkMappedMemoryRange r = ranges[i];
    void* mapped_ptr = nullptr;
    void* mapped_shadow = nullptr;
    VkDeviceSize mapped_off = 0;
    VkDeviceSize mapped_sz = 0;
    bool found = false;
    pthread_mutex_lock(&g_guest_map_mutex);
    for (GuestMapEntry* it = g_guest_maps; it != nullptr; it = it->next) {
      if (it->memory == r.memory) {
        mapped_ptr = it->ptr;
        mapped_shadow = it->shadow;
        mapped_off = it->offset;
        mapped_sz = it->size;
        found = true;
        break;
      }
    }
    pthread_mutex_unlock(&g_guest_map_mutex);
    if (!found || !mapped_ptr || r.offset < mapped_off) {
      continue;
    }
    const VkDeviceSize rel_off = r.offset - mapped_off;
    if (rel_off >= mapped_sz) {
      continue;
    }
    const VkDeviceSize avail = mapped_sz - rel_off;
    const VkDeviceSize sync_sz = (r.size == VK_WHOLE_SIZE) ? avail : (r.size < avail ? r.size : avail);
    if (sync_sz > 0) {
      void* guest_dst = static_cast<uint8_t*>(mapped_ptr) + rel_off;
      const VkResult rc = fex_vkMapMemory(a, r.memory, r.offset, sync_sz, 0x80000000u, &guest_dst);
      if (rc != VK_SUCCESS) {
        return rc;
      }
      if (mapped_shadow) {
        memcpy(static_cast<uint8_t*>(mapped_shadow) + rel_off, guest_dst, static_cast<size_t>(sync_sz));
      }
    }
  }
  return VK_SUCCESS;
}
void vkGetDeviceMemoryCommitment(VkDevice, VkDeviceMemory, VkDeviceSize* pCommittedMemoryInBytes) {
  if (pCommittedMemoryInBytes) {
    *pCommittedMemoryInBytes = 0;
  }
}
void vkGetImageSparseMemoryRequirements(VkDevice, VkImage, uint32_t* pSparseMemoryRequirementCount,
                                        void*) {
  if (pSparseMemoryRequirementCount) {
    *pSparseMemoryRequirementCount = 0;
  }
}
void vkGetImageSparseMemoryRequirements2(VkDevice, const void*,
                                         uint32_t* pSparseMemoryRequirementCount, void*) {
  if (pSparseMemoryRequirementCount) {
    *pSparseMemoryRequirementCount = 0;
  }
}
void vkGetImageSparseMemoryRequirements2KHR(VkDevice, const void*,
                                            uint32_t* pSparseMemoryRequirementCount, void*) {
  if (pSparseMemoryRequirementCount) {
    *pSparseMemoryRequirementCount = 0;
  }
}
VkResult vkQueueBindSparse(VkQueue, uint32_t, const void*, VkFence) {
  return VK_SUCCESS;
}
uint64_t vkGetBufferDeviceAddress(VkDevice, const void* pInfo) {
  const auto* info = static_cast<const GuestBufferDeviceAddressInfo*>(pInfo);
  if (!info || !info->buffer) {
    return 0ull;
  }
  return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(info->buffer));
}
uint64_t vkGetBufferDeviceAddressKHR(VkDevice dev, const void* pInfo) {
  return vkGetBufferDeviceAddress(dev, pInfo);
}
uint64_t vkGetBufferDeviceAddressEXT(VkDevice dev, const void* pInfo) {
  return vkGetBufferDeviceAddress(dev, pInfo);
}

void vkCmdCopyImage2(VkCommandBuffer cmd, const void* pCopyImageInfo) {
  const auto* info = static_cast<const GuestCopyImageInfo2*>(pCopyImageInfo);
  if (!info || info->regionCount == 0u || !info->pRegions) {
    return;
  }
  const auto* src_regions = static_cast<const GuestImageCopy2*>(info->pRegions);
  VkImageCopy stack_regions[16];
  VkImageCopy* regions = stack_regions;
  if (info->regionCount > 16u) {
    regions = static_cast<VkImageCopy*>(calloc(info->regionCount, sizeof(VkImageCopy)));
    if (!regions) {
      return;
    }
  }
  for (uint32_t i = 0; i < info->regionCount; ++i) {
    regions[i] = src_regions[i].copy;
  }
  fex_vkCmdCopyImage(cmd, info->srcImage, info->srcImageLayout, info->dstImage,
                     info->dstImageLayout, info->regionCount, regions);
  if (regions != stack_regions) {
    free(regions);
  }
}
void vkCmdCopyImage2KHR(VkCommandBuffer cmd, const void* pCopyImageInfo) {
  vkCmdCopyImage2(cmd, pCopyImageInfo);
}

void vkCmdSetLineWidth(VkCommandBuffer, float) {}
void vkCmdSetDepthBounds(VkCommandBuffer, float, float) {}
void vkCmdSetStencilCompareMask(VkCommandBuffer, uint32_t, uint32_t) {}
void vkCmdSetStencilWriteMask(VkCommandBuffer, uint32_t, uint32_t) {}
void vkCmdSetDepthBoundsTestEnable(VkCommandBuffer, VkBool32) {}
void vkCmdSetDepthBoundsTestEnableEXT(VkCommandBuffer, VkBool32) {}
void vkCmdSetStencilOp(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
void vkCmdSetStencilOpEXT(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
void vkCmdSetDepthBias2EXT(VkCommandBuffer, const void*) {}
void vkCmdDrawIndirectCount(VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize,
                            uint32_t, uint32_t) {}
void vkCmdDrawIndirectCountKHR(VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize,
                               uint32_t, uint32_t) {}
void vkCmdDrawIndexedIndirectCount(VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize,
                                   uint32_t, uint32_t) {}
void vkCmdDrawIndexedIndirectCountKHR(VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer,
                                      VkDeviceSize, uint32_t, uint32_t) {}
void vkCmdCopyQueryPoolResults(VkCommandBuffer, VkQueryPool, uint32_t, uint32_t, VkBuffer,
                               VkDeviceSize, VkDeviceSize, uint32_t) {}
void vkCmdNextSubpass(VkCommandBuffer, uint32_t) {}
void vkCmdExecuteCommands(VkCommandBuffer, uint32_t, const VkCommandBuffer*) {}
void vkCmdBindIndexBuffer2KHR(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset,
                              VkDeviceSize, uint32_t indexType) {
  fex_vkCmdBindIndexBuffer(cmd, buffer, offset, indexType);
}
void vkGetRenderingAreaGranularityKHR(VkDevice dev, const void*, VkExtent2D* pGranularity) {
  vkGetRenderAreaGranularity(dev, nullptr, pGranularity);
}
void vkGetDeviceImageSubresourceLayoutKHR(VkDevice, const void*, void* pLayout) {
  if (pLayout) {
    auto* out = static_cast<GuestSubresourceLayout2*>(pLayout);
    memset(&out->subresourceLayout, 0, sizeof(out->subresourceLayout));
  }
}
void vkGetImageSubresourceLayout2KHR(VkDevice dev, VkImage image, const void* pSubresource,
                                     void* pLayout) {
  if (!pLayout) {
    return;
  }
  auto* out = static_cast<GuestSubresourceLayout2*>(pLayout);
  if (pSubresource) {
    const auto* sub = static_cast<const GuestImageSubresource2*>(pSubresource);
    fex_vkGetImageSubresourceLayout(dev, image, &sub->imageSubresource, &out->subresourceLayout);
  } else {
    memset(&out->subresourceLayout, 0, sizeof(out->subresourceLayout));
  }
}
VkResult vkWaitForPresentKHR(VkDevice, VkSwapchainKHR, uint64_t, uint64_t) {
  return VK_SUCCESS;
}

void vkCmdSetTessellationDomainOriginEXT(VkCommandBuffer, uint32_t) {}
void vkCmdSetDepthClampEnableEXT(VkCommandBuffer, VkBool32) {}
void vkCmdSetPolygonModeEXT(VkCommandBuffer, uint32_t) {}
void vkCmdSetRasterizationSamplesEXT(VkCommandBuffer, uint32_t) {}
void vkCmdSetSampleMaskEXT(VkCommandBuffer, uint32_t, const uint32_t*) {}
void vkCmdSetAlphaToCoverageEnableEXT(VkCommandBuffer, VkBool32) {}
void vkCmdSetAlphaToOneEnableEXT(VkCommandBuffer, VkBool32) {}
void vkCmdSetLogicOpEnableEXT(VkCommandBuffer, VkBool32) {}
void vkCmdSetColorBlendEnableEXT(VkCommandBuffer, uint32_t, uint32_t, const VkBool32*) {}
void vkCmdSetColorBlendEquationEXT(VkCommandBuffer, uint32_t, uint32_t, const void*) {}
void vkCmdSetColorWriteMaskEXT(VkCommandBuffer, uint32_t, uint32_t, const uint32_t*) {}
void vkCmdSetRasterizationStreamEXT(VkCommandBuffer, uint32_t) {}
void vkCmdSetConservativeRasterizationModeEXT(VkCommandBuffer, uint32_t) {}
void vkCmdSetExtraPrimitiveOverestimationSizeEXT(VkCommandBuffer, float) {}
void vkCmdSetDepthClipEnableEXT(VkCommandBuffer, VkBool32) {}
void vkCmdSetLineRasterizationModeEXT(VkCommandBuffer, uint32_t) {}
void vkCmdBindTransformFeedbackBuffersEXT(VkCommandBuffer, uint32_t, uint32_t, const VkBuffer*,
                                          const VkDeviceSize*, const VkDeviceSize*) {}
void vkCmdBeginTransformFeedbackEXT(VkCommandBuffer, uint32_t, uint32_t, const VkBuffer*,
                                    const VkDeviceSize*) {}
void vkCmdEndTransformFeedbackEXT(VkCommandBuffer, uint32_t, uint32_t, const VkBuffer*,
                                  const VkDeviceSize*) {}
void vkCmdDrawIndirectByteCountEXT(VkCommandBuffer, uint32_t, uint32_t, VkBuffer, VkDeviceSize,
                                   uint32_t, uint32_t) {}
void vkCmdBeginQueryIndexedEXT(VkCommandBuffer, VkQueryPool, uint32_t, uint32_t, uint32_t) {}
void vkCmdEndQueryIndexedEXT(VkCommandBuffer, VkQueryPool, uint32_t, uint32_t) {}

PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice, const char* pName);
PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance, const char* pName);

namespace {
struct VkProcEntry {
  const char* name;
  PFN_vkVoidFunction fn;
};

static const VkProcEntry kDeviceProcs[] = {
    {"vkGetDeviceProcAddr", reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceProcAddr)},
    {"vkDestroyDevice", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyDevice)},
    {"vkGetDeviceQueue", reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceQueue)},
    {"vkCreateSwapchainKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateSwapchainKHR)},
    {"vkGetSwapchainImagesKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetSwapchainImagesKHR)},
    {"vkAcquireNextImageKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkAcquireNextImageKHR)},
    {"vkQueuePresentKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkQueuePresentKHR)},
    {"vkCreateShaderModule", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateShaderModule)},
    {"vkDestroyShaderModule", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyShaderModule)},
    {"vkCreateBuffer", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateBuffer)},
    {"vkGetBufferMemoryRequirements", reinterpret_cast<PFN_vkVoidFunction>(&vkGetBufferMemoryRequirements)},
    {"vkCreateImage", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateImage)},
    {"vkDestroyImage", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyImage)},
    {"vkGetImageMemoryRequirements", reinterpret_cast<PFN_vkVoidFunction>(&vkGetImageMemoryRequirements)},
    {"vkBindImageMemory", reinterpret_cast<PFN_vkVoidFunction>(&vkBindImageMemory)},
    {"vkCreateImageView", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateImageView)},
    {"vkDestroyImageView", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyImageView)},
    {"vkCreateSampler", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateSampler)},
    {"vkDestroySampler", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroySampler)},
    {"vkAllocateMemory", reinterpret_cast<PFN_vkVoidFunction>(&vkAllocateMemory)},
    {"vkMapMemory", reinterpret_cast<PFN_vkVoidFunction>(&vkMapMemory)},
    {"vkUnmapMemory", reinterpret_cast<PFN_vkVoidFunction>(&vkUnmapMemory)},
    {"vkMapMemory2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkMapMemory2KHR)},
    {"vkUnmapMemory2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkUnmapMemory2KHR)},
    {"vkMapMemory2", reinterpret_cast<PFN_vkVoidFunction>(&vkMapMemory2KHR)},
    {"vkUnmapMemory2", reinterpret_cast<PFN_vkVoidFunction>(&vkUnmapMemory2KHR)},
    {"vkFlushMappedMemoryRanges", reinterpret_cast<PFN_vkVoidFunction>(&vkFlushMappedMemoryRanges)},
    {"vkBindBufferMemory", reinterpret_cast<PFN_vkVoidFunction>(&vkBindBufferMemory)},
    {"vkCreateDescriptorSetLayout", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateDescriptorSetLayout)},
    {"vkDestroyDescriptorSetLayout", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyDescriptorSetLayout)},
    {"vkCreateDescriptorPool", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateDescriptorPool)},
    {"vkDestroyDescriptorPool", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyDescriptorPool)},
    {"vkAllocateDescriptorSets", reinterpret_cast<PFN_vkVoidFunction>(&vkAllocateDescriptorSets)},
    {"vkUpdateDescriptorSets", reinterpret_cast<PFN_vkVoidFunction>(&vkUpdateDescriptorSets)},
    {"vkCreatePipelineLayout", reinterpret_cast<PFN_vkVoidFunction>(&vkCreatePipelineLayout)},
    {"vkCreateGraphicsPipelines", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateGraphicsPipelines)},
    {"vkCreateComputePipelines", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateComputePipelines)},
    {"vkCreateCommandPool", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateCommandPool)},
    {"vkAllocateCommandBuffers", reinterpret_cast<PFN_vkVoidFunction>(&vkAllocateCommandBuffers)},
    {"vkBeginCommandBuffer", reinterpret_cast<PFN_vkVoidFunction>(&vkBeginCommandBuffer)},
    {"vkCmdBindPipeline", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBindPipeline)},
    {"vkCmdBindDescriptorSets", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBindDescriptorSets)},
    {"vkCmdBeginRenderPass", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBeginRenderPass)},
    {"vkCmdBindVertexBuffers", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBindVertexBuffers)},
    {"vkCmdBindIndexBuffer", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBindIndexBuffer)},
    {"vkCmdSetViewport", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetViewport)},
    {"vkCmdSetScissor", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetScissor)},
    {"vkCmdPipelineBarrier", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdPipelineBarrier)},
    {"vkCmdCopyBufferToImage", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdCopyBufferToImage)},
    {"vkCmdDraw", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdDraw)},
    {"vkCmdDrawIndexed", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdDrawIndexed)},
    {"vkCmdDispatch", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdDispatch)},
    {"vkCmdEndRenderPass", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdEndRenderPass)},
    {"vkEndCommandBuffer", reinterpret_cast<PFN_vkVoidFunction>(&vkEndCommandBuffer)},
    {"vkQueueSubmit", reinterpret_cast<PFN_vkVoidFunction>(&vkQueueSubmit)},
    {"vkQueueWaitIdle", reinterpret_cast<PFN_vkVoidFunction>(&vkQueueWaitIdle)},
    {"vkDeviceWaitIdle", reinterpret_cast<PFN_vkVoidFunction>(&vkDeviceWaitIdle)},
    {"vkWaitForFences", reinterpret_cast<PFN_vkVoidFunction>(&vkWaitForFences)},
    {"vkResetFences", reinterpret_cast<PFN_vkVoidFunction>(&vkResetFences)},
    {"vkCreateFence", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateFence)},
    {"vkDestroyFence", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyFence)},
    {"vkCreateSemaphore", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateSemaphore)},
    {"vkDestroySemaphore", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroySemaphore)},
    {"vkCreateRenderPass", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateRenderPass)},
    {"vkDestroyRenderPass", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyRenderPass)},
    {"vkCreateFramebuffer", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateFramebuffer)},
    {"vkDestroyFramebuffer", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyFramebuffer)},
    {"vkCreatePipelineCache", reinterpret_cast<PFN_vkVoidFunction>(&vkCreatePipelineCache)},
    {"vkDestroyPipelineCache", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyPipelineCache)},
    {"vkDestroyPipeline", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyPipeline)},
    {"vkDestroyPipelineLayout", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyPipelineLayout)},
    {"vkDestroySwapchainKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroySwapchainKHR)},
    {"vkDestroyBuffer", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyBuffer)},
    {"vkDestroyCommandPool", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyCommandPool)},
    {"vkFreeMemory", reinterpret_cast<PFN_vkVoidFunction>(&vkFreeMemory)},
    {"vkFreeCommandBuffers", reinterpret_cast<PFN_vkVoidFunction>(&vkFreeCommandBuffers)},
    {"vkResetCommandBuffer", reinterpret_cast<PFN_vkVoidFunction>(&vkResetCommandBuffer)},
    {"vkResetCommandPool", reinterpret_cast<PFN_vkVoidFunction>(&vkResetCommandPool)},
    {"vkGetImageSubresourceLayout", reinterpret_cast<PFN_vkVoidFunction>(&vkGetImageSubresourceLayout)},
    {"vkCmdCopyBuffer", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdCopyBuffer)},
    {"vkCmdCopyImage", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdCopyImage)},
    {"vkCmdPushConstants", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdPushConstants)},
    {"vkCmdUpdateBuffer", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdUpdateBuffer)},
    {"vkGetDeviceQueue2", reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceQueue2)},
    {"vkCmdBlitImage", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBlitImage)},
    {"vkCmdBeginRendering", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBeginRendering)},
    {"vkCmdBeginRenderingKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBeginRenderingKHR)},
    {"vkCmdEndRendering", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdEndRendering)},
    {"vkCmdEndRenderingKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdEndRenderingKHR)},
    {"vkCmdDrawIndirect", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdDrawIndirect)},
    {"vkCmdDrawIndexedIndirect", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdDrawIndexedIndirect)},
    {"vkCmdDispatchIndirect", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdDispatchIndirect)},
    {"vkCmdSetBlendConstants", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetBlendConstants)},
    {"vkCmdSetStencilReference", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetStencilReference)},
    {"vkGetSemaphoreCounterValue", reinterpret_cast<PFN_vkVoidFunction>(&vkGetSemaphoreCounterValue)},
    {"vkGetSemaphoreCounterValueKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetSemaphoreCounterValueKHR)},
    {"vkSignalSemaphore", reinterpret_cast<PFN_vkVoidFunction>(&vkSignalSemaphore)},
    {"vkSignalSemaphoreKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkSignalSemaphoreKHR)},
    {"vkWaitSemaphores", reinterpret_cast<PFN_vkVoidFunction>(&vkWaitSemaphores)},
    {"vkWaitSemaphoresKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkWaitSemaphoresKHR)},
    {"vkCmdSetCullMode", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetCullMode)},
    {"vkCmdSetCullModeEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetCullModeEXT)},
    {"vkCmdSetFrontFace", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetFrontFace)},
    {"vkCmdSetFrontFaceEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetFrontFaceEXT)},
    {"vkCmdSetPrimitiveTopology", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetPrimitiveTopology)},
    {"vkCmdSetPrimitiveTopologyEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetPrimitiveTopologyEXT)},
    {"vkCmdSetDepthTestEnable", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetDepthTestEnable)},
    {"vkCmdSetDepthTestEnableEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetDepthTestEnableEXT)},
    {"vkCmdSetDepthWriteEnable", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetDepthWriteEnable)},
    {"vkCmdSetDepthWriteEnableEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetDepthWriteEnableEXT)},
    {"vkCmdSetDepthCompareOp", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetDepthCompareOp)},
    {"vkCmdSetDepthCompareOpEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetDepthCompareOpEXT)},
    {"vkCmdSetStencilTestEnable", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetStencilTestEnable)},
    {"vkCmdSetStencilTestEnableEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetStencilTestEnableEXT)},
    {"vkCmdSetViewportWithCount", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetViewportWithCount)},
    {"vkCmdSetViewportWithCountEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetViewportWithCountEXT)},
    {"vkCmdSetScissorWithCount", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetScissorWithCount)},
    {"vkCmdSetScissorWithCountEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetScissorWithCountEXT)},
    {"vkCreateDescriptorUpdateTemplate", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateDescriptorUpdateTemplate)},
    {"vkCreateDescriptorUpdateTemplateKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateDescriptorUpdateTemplateKHR)},
    {"vkDestroyDescriptorUpdateTemplate", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyDescriptorUpdateTemplate)},
    {"vkDestroyDescriptorUpdateTemplateKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyDescriptorUpdateTemplateKHR)},
    {"vkUpdateDescriptorSetWithTemplate", reinterpret_cast<PFN_vkVoidFunction>(&vkUpdateDescriptorSetWithTemplate)},
    {"vkUpdateDescriptorSetWithTemplateKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkUpdateDescriptorSetWithTemplateKHR)},
    {"vkCmdCopyBufferToImage2", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdCopyBufferToImage2)},
    {"vkCmdCopyBufferToImage2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdCopyBufferToImage2KHR)},
    {"vkCmdCopyBuffer2", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdCopyBuffer2)},
    {"vkCmdCopyBuffer2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdCopyBuffer2KHR)},
    {"vkCmdBlitImage2", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBlitImage2)},
    {"vkCmdBlitImage2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBlitImage2KHR)},
    {"vkCmdPipelineBarrier2", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdPipelineBarrier2)},
    {"vkCmdPipelineBarrier2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdPipelineBarrier2KHR)},
    {"vkQueueSubmit2", reinterpret_cast<PFN_vkVoidFunction>(&vkQueueSubmit2)},
    {"vkQueueSubmit2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkQueueSubmit2KHR)},
    {"vkCreateRenderPass2", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateRenderPass2)},
    {"vkCreateRenderPass2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateRenderPass2KHR)},
    {"vkCmdBeginRenderPass2", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBeginRenderPass2)},
    {"vkCmdBeginRenderPass2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBeginRenderPass2KHR)},
    {"vkCmdNextSubpass2", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdNextSubpass2)},
    {"vkCmdNextSubpass2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdNextSubpass2KHR)},
    {"vkCmdEndRenderPass2", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdEndRenderPass2)},
    {"vkCmdEndRenderPass2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdEndRenderPass2KHR)},
    {"vkCmdCopyImageToBuffer", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdCopyImageToBuffer)},
    {"vkCmdCopyImageToBuffer2", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdCopyImageToBuffer2)},
    {"vkCmdCopyImageToBuffer2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdCopyImageToBuffer2KHR)},
    {"vkCmdClearColorImage", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdClearColorImage)},
    {"vkCmdClearDepthStencilImage", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdClearDepthStencilImage)},
    {"vkCmdClearAttachments", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdClearAttachments)},
    {"vkCmdResolveImage", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdResolveImage)},
    {"vkCmdResolveImage2", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdResolveImage2)},
    {"vkCmdResolveImage2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdResolveImage2KHR)},
    {"vkCmdSetDepthBias", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetDepthBias)},
    {"vkCreateQueryPool", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateQueryPool)},
    {"vkDestroyQueryPool", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyQueryPool)},
    {"vkCmdResetQueryPool", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdResetQueryPool)},
    {"vkResetQueryPool", reinterpret_cast<PFN_vkVoidFunction>(&vkResetQueryPool)},
    {"vkResetQueryPoolEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkResetQueryPoolEXT)},
    {"vkCmdBeginQuery", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBeginQuery)},
    {"vkCmdEndQuery", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdEndQuery)},
    {"vkCmdWriteTimestamp", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdWriteTimestamp)},
    {"vkCmdWriteTimestamp2", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdWriteTimestamp2)},
    {"vkCmdWriteTimestamp2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdWriteTimestamp2KHR)},
    {"vkGetQueryPoolResults", reinterpret_cast<PFN_vkVoidFunction>(&vkGetQueryPoolResults)},
    {"vkGetBufferMemoryRequirements2", reinterpret_cast<PFN_vkVoidFunction>(&vkGetBufferMemoryRequirements2)},
    {"vkGetBufferMemoryRequirements2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetBufferMemoryRequirements2KHR)},
    {"vkGetImageMemoryRequirements2", reinterpret_cast<PFN_vkVoidFunction>(&vkGetImageMemoryRequirements2)},
    {"vkGetImageMemoryRequirements2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetImageMemoryRequirements2KHR)},
    {"vkBindBufferMemory2", reinterpret_cast<PFN_vkVoidFunction>(&vkBindBufferMemory2)},
    {"vkBindBufferMemory2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkBindBufferMemory2KHR)},
    {"vkBindImageMemory2", reinterpret_cast<PFN_vkVoidFunction>(&vkBindImageMemory2)},
    {"vkBindImageMemory2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkBindImageMemory2KHR)},
    {"vkGetDescriptorSetLayoutSupport", reinterpret_cast<PFN_vkVoidFunction>(&vkGetDescriptorSetLayoutSupport)},
    {"vkGetDescriptorSetLayoutSupportKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetDescriptorSetLayoutSupportKHR)},
    {"vkTrimCommandPool", reinterpret_cast<PFN_vkVoidFunction>(&vkTrimCommandPool)},
    {"vkTrimCommandPoolKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkTrimCommandPoolKHR)},
    {"vkGetPipelineCacheData", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPipelineCacheData)},
    {"vkMergePipelineCaches", reinterpret_cast<PFN_vkVoidFunction>(&vkMergePipelineCaches)},
    {"vkGetFenceStatus", reinterpret_cast<PFN_vkVoidFunction>(&vkGetFenceStatus)},
    {"vkResetDescriptorPool", reinterpret_cast<PFN_vkVoidFunction>(&vkResetDescriptorPool)},
    {"vkFreeDescriptorSets", reinterpret_cast<PFN_vkVoidFunction>(&vkFreeDescriptorSets)},
    {"vkCmdFillBuffer", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdFillBuffer)},
    {"vkGetRenderAreaGranularity", reinterpret_cast<PFN_vkVoidFunction>(&vkGetRenderAreaGranularity)},
    {"vkCreateSamplerYcbcrConversion", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateSamplerYcbcrConversion)},
    {"vkCreateSamplerYcbcrConversionKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateSamplerYcbcrConversionKHR)},
    {"vkDestroySamplerYcbcrConversion", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroySamplerYcbcrConversion)},
    {"vkDestroySamplerYcbcrConversionKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroySamplerYcbcrConversionKHR)},
    {"vkCmdBindVertexBuffers2", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBindVertexBuffers2)},
    {"vkCmdBindVertexBuffers2EXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBindVertexBuffers2EXT)},
    {"vkCmdSetPatchControlPointsEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetPatchControlPointsEXT)},
    {"vkCmdSetRasterizerDiscardEnable", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetRasterizerDiscardEnable)},
    {"vkCmdSetRasterizerDiscardEnableEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetRasterizerDiscardEnableEXT)},
    {"vkCmdSetDepthBiasEnable", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetDepthBiasEnable)},
    {"vkCmdSetDepthBiasEnableEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetDepthBiasEnableEXT)},
    {"vkCmdSetLogicOpEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetLogicOpEXT)},
    {"vkCmdSetPrimitiveRestartEnable", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetPrimitiveRestartEnable)},
    {"vkCmdSetPrimitiveRestartEnableEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetPrimitiveRestartEnableEXT)},
    {"vkGetPhysicalDeviceToolProperties", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceToolProperties)},
    {"vkGetPhysicalDeviceToolPropertiesEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceToolPropertiesEXT)},
    {"vkCreatePrivateDataSlot", reinterpret_cast<PFN_vkVoidFunction>(&vkCreatePrivateDataSlot)},
    {"vkCreatePrivateDataSlotEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCreatePrivateDataSlotEXT)},
    {"vkDestroyPrivateDataSlot", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyPrivateDataSlot)},
    {"vkDestroyPrivateDataSlotEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyPrivateDataSlotEXT)},
    {"vkSetPrivateData", reinterpret_cast<PFN_vkVoidFunction>(&vkSetPrivateData)},
    {"vkSetPrivateDataEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkSetPrivateDataEXT)},
    {"vkGetPrivateData", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPrivateData)},
    {"vkGetPrivateDataEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPrivateDataEXT)},
    {"vkGetDeviceBufferMemoryRequirements", reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceBufferMemoryRequirements)},
    {"vkGetDeviceBufferMemoryRequirementsKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceBufferMemoryRequirementsKHR)},
    {"vkGetDeviceImageMemoryRequirements", reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceImageMemoryRequirements)},
    {"vkGetDeviceImageMemoryRequirementsKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceImageMemoryRequirementsKHR)},
    {"vkCreateBufferView", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateBufferView)},
    {"vkDestroyBufferView", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyBufferView)},
    {"vkCreateEvent", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateEvent)},
    {"vkDestroyEvent", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyEvent)},
    {"vkGetEventStatus", reinterpret_cast<PFN_vkVoidFunction>(&vkGetEventStatus)},
    {"vkSetEvent", reinterpret_cast<PFN_vkVoidFunction>(&vkSetEvent)},
    {"vkResetEvent", reinterpret_cast<PFN_vkVoidFunction>(&vkResetEvent)},
    {"vkCmdSetEvent", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetEvent)},
    {"vkCmdSetEvent2", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetEvent2)},
    {"vkCmdSetEvent2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetEvent2KHR)},
    {"vkCmdResetEvent", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdResetEvent)},
    {"vkCmdResetEvent2", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdResetEvent2)},
    {"vkCmdResetEvent2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdResetEvent2KHR)},
    {"vkCmdWaitEvents", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdWaitEvents)},
    {"vkCmdWaitEvents2", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdWaitEvents2)},
    {"vkCmdWaitEvents2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdWaitEvents2KHR)},
    {"vkInvalidateMappedMemoryRanges", reinterpret_cast<PFN_vkVoidFunction>(&vkInvalidateMappedMemoryRanges)},
    {"vkGetDeviceMemoryCommitment", reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceMemoryCommitment)},
    {"vkGetImageSparseMemoryRequirements", reinterpret_cast<PFN_vkVoidFunction>(&vkGetImageSparseMemoryRequirements)},
    {"vkGetImageSparseMemoryRequirements2", reinterpret_cast<PFN_vkVoidFunction>(&vkGetImageSparseMemoryRequirements2)},
    {"vkGetImageSparseMemoryRequirements2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetImageSparseMemoryRequirements2KHR)},
    {"vkQueueBindSparse", reinterpret_cast<PFN_vkVoidFunction>(&vkQueueBindSparse)},
    {"vkGetBufferDeviceAddress", reinterpret_cast<PFN_vkVoidFunction>(&vkGetBufferDeviceAddress)},
    {"vkGetBufferDeviceAddressKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetBufferDeviceAddressKHR)},
    {"vkGetBufferDeviceAddressEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkGetBufferDeviceAddressEXT)},
    {"vkCmdCopyImage2", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdCopyImage2)},
    {"vkCmdCopyImage2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdCopyImage2KHR)},
    {"vkCmdSetLineWidth", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetLineWidth)},
    {"vkCmdSetDepthBounds", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetDepthBounds)},
    {"vkCmdSetStencilCompareMask", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetStencilCompareMask)},
    {"vkCmdSetStencilWriteMask", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetStencilWriteMask)},
    {"vkCmdSetDepthBoundsTestEnable", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetDepthBoundsTestEnable)},
    {"vkCmdSetDepthBoundsTestEnableEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetDepthBoundsTestEnableEXT)},
    {"vkCmdSetStencilOp", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetStencilOp)},
    {"vkCmdSetStencilOpEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetStencilOpEXT)},
    {"vkCmdSetDepthBias2EXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetDepthBias2EXT)},
    {"vkCmdDrawIndirectCount", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdDrawIndirectCount)},
    {"vkCmdDrawIndirectCountKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdDrawIndirectCountKHR)},
    {"vkCmdDrawIndexedIndirectCount", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdDrawIndexedIndirectCount)},
    {"vkCmdDrawIndexedIndirectCountKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdDrawIndexedIndirectCountKHR)},
    {"vkCmdCopyQueryPoolResults", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdCopyQueryPoolResults)},
    {"vkCmdNextSubpass", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdNextSubpass)},
    {"vkCmdExecuteCommands", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdExecuteCommands)},
    {"vkCmdBindIndexBuffer2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBindIndexBuffer2KHR)},
    {"vkGetRenderingAreaGranularityKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetRenderingAreaGranularityKHR)},
    {"vkGetDeviceImageSubresourceLayoutKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceImageSubresourceLayoutKHR)},
    {"vkGetImageSubresourceLayout2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetImageSubresourceLayout2KHR)},
    {"vkWaitForPresentKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkWaitForPresentKHR)},
    {"vkCmdSetTessellationDomainOriginEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetTessellationDomainOriginEXT)},
    {"vkCmdSetDepthClampEnableEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetDepthClampEnableEXT)},
    {"vkCmdSetPolygonModeEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetPolygonModeEXT)},
    {"vkCmdSetRasterizationSamplesEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetRasterizationSamplesEXT)},
    {"vkCmdSetSampleMaskEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetSampleMaskEXT)},
    {"vkCmdSetAlphaToCoverageEnableEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetAlphaToCoverageEnableEXT)},
    {"vkCmdSetAlphaToOneEnableEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetAlphaToOneEnableEXT)},
    {"vkCmdSetLogicOpEnableEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetLogicOpEnableEXT)},
    {"vkCmdSetColorBlendEnableEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetColorBlendEnableEXT)},
    {"vkCmdSetColorBlendEquationEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetColorBlendEquationEXT)},
    {"vkCmdSetColorWriteMaskEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetColorWriteMaskEXT)},
    {"vkCmdSetRasterizationStreamEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetRasterizationStreamEXT)},
    {"vkCmdSetConservativeRasterizationModeEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetConservativeRasterizationModeEXT)},
    {"vkCmdSetExtraPrimitiveOverestimationSizeEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetExtraPrimitiveOverestimationSizeEXT)},
    {"vkCmdSetDepthClipEnableEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetDepthClipEnableEXT)},
    {"vkCmdSetLineRasterizationModeEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdSetLineRasterizationModeEXT)},
    {"vkCmdBindTransformFeedbackBuffersEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBindTransformFeedbackBuffersEXT)},
    {"vkCmdBeginTransformFeedbackEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBeginTransformFeedbackEXT)},
    {"vkCmdEndTransformFeedbackEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdEndTransformFeedbackEXT)},
    {"vkCmdDrawIndirectByteCountEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdDrawIndirectByteCountEXT)},
    {"vkCmdBeginQueryIndexedEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBeginQueryIndexedEXT)},
    {"vkCmdEndQueryIndexedEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCmdEndQueryIndexedEXT)},
};

static const VkProcEntry kInstanceProcs[] = {
    {"vkGetInstanceProcAddr", reinterpret_cast<PFN_vkVoidFunction>(&vkGetInstanceProcAddr)},
    {"vkGetDeviceProcAddr", reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceProcAddr)},
    {"vkCreateInstance", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateInstance)},
    {"vkEnumerateInstanceVersion", reinterpret_cast<PFN_vkVoidFunction>(&vkEnumerateInstanceVersion)},
    {"vkDestroyInstance", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyInstance)},
    {"vkEnumerateInstanceExtensionProperties", reinterpret_cast<PFN_vkVoidFunction>(&vkEnumerateInstanceExtensionProperties)},
    {"vkEnumerateInstanceLayerProperties", reinterpret_cast<PFN_vkVoidFunction>(&vkEnumerateInstanceLayerProperties)},
    {"vkEnumeratePhysicalDevices", reinterpret_cast<PFN_vkVoidFunction>(&vkEnumeratePhysicalDevices)},
    {"vkEnumerateDeviceExtensionProperties", reinterpret_cast<PFN_vkVoidFunction>(&vkEnumerateDeviceExtensionProperties)},
    {"vkEnumerateDeviceLayerProperties", reinterpret_cast<PFN_vkVoidFunction>(&vkEnumerateDeviceLayerProperties)},
    {"vkGetPhysicalDeviceProperties", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceProperties)},
    {"vkGetPhysicalDeviceFeatures", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceFeatures)},
    {"vkGetPhysicalDeviceFormatProperties", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceFormatProperties)},
    {"vkGetPhysicalDeviceFeatures2", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceFeatures2)},
    {"vkGetPhysicalDeviceFeatures2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceFeatures2KHR)},
    {"vkGetPhysicalDeviceProperties2", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceProperties2)},
    {"vkGetPhysicalDeviceProperties2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceProperties2KHR)},
    {"vkGetPhysicalDeviceFormatProperties2", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceFormatProperties2)},
    {"vkGetPhysicalDeviceFormatProperties2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceFormatProperties2KHR)},
    {"vkGetPhysicalDeviceMemoryProperties2", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceMemoryProperties2)},
    {"vkGetPhysicalDeviceMemoryProperties2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceMemoryProperties2KHR)},
    {"vkGetPhysicalDeviceQueueFamilyProperties2", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceQueueFamilyProperties2)},
    {"vkGetPhysicalDeviceQueueFamilyProperties2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceQueueFamilyProperties2KHR)},
    {"vkGetPhysicalDeviceImageFormatProperties2", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceImageFormatProperties2)},
    {"vkGetPhysicalDeviceImageFormatProperties2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceImageFormatProperties2KHR)},
    {"vkGetPhysicalDeviceExternalSemaphoreProperties", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceExternalSemaphoreProperties)},
    {"vkGetPhysicalDeviceExternalSemaphorePropertiesKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceExternalSemaphorePropertiesKHR)},
    {"vkGetPhysicalDeviceExternalBufferProperties", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceExternalBufferProperties)},
    {"vkGetPhysicalDeviceExternalBufferPropertiesKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceExternalBufferPropertiesKHR)},
    {"vkGetPhysicalDeviceExternalFenceProperties", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceExternalFenceProperties)},
    {"vkGetPhysicalDeviceExternalFencePropertiesKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceExternalFencePropertiesKHR)},
    {"vkGetPhysicalDeviceToolProperties", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceToolProperties)},
    {"vkGetPhysicalDeviceToolPropertiesEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceToolPropertiesEXT)},
    {"vkGetPhysicalDeviceQueueFamilyProperties", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceQueueFamilyProperties)},
    {"vkGetPhysicalDeviceMemoryProperties", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceMemoryProperties)},
    {"vkGetPhysicalDeviceSurfaceSupportKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceSurfaceSupportKHR)},
    {"vkGetPhysicalDeviceXcbPresentationSupportKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceXcbPresentationSupportKHR)},
    {"vkGetPhysicalDeviceXlibPresentationSupportKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceXlibPresentationSupportKHR)},
    {"vkGetPhysicalDeviceWaylandPresentationSupportKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceWaylandPresentationSupportKHR)},
    {"vkGetPhysicalDeviceSurfaceCapabilitiesKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceSurfaceCapabilitiesKHR)},
    {"vkGetPhysicalDeviceSurfaceCapabilities2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceSurfaceCapabilities2KHR)},
    {"vkGetPhysicalDeviceSurfaceFormatsKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceSurfaceFormatsKHR)},
    {"vkGetPhysicalDeviceSurfaceFormats2KHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceSurfaceFormats2KHR)},
    {"vkGetPhysicalDeviceSurfacePresentModesKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceSurfacePresentModesKHR)},
    {"vkCreateDebugUtilsMessengerEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateDebugUtilsMessengerEXT)},
    {"vkDestroyDebugUtilsMessengerEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyDebugUtilsMessengerEXT)},
    {"vkSubmitDebugUtilsMessageEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkSubmitDebugUtilsMessageEXT)},
    {"vkCreateHeadlessSurfaceEXT", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateHeadlessSurfaceEXT)},
    {"vkCreateXcbSurfaceKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateXcbSurfaceKHR)},
    {"vkCreateXlibSurfaceKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateXlibSurfaceKHR)},
    {"vkCreateWaylandSurfaceKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateWaylandSurfaceKHR)},
    {"vkDestroySurfaceKHR", reinterpret_cast<PFN_vkVoidFunction>(&vkDestroySurfaceKHR)},
    {"vkCreateDevice", reinterpret_cast<PFN_vkVoidFunction>(&vkCreateDevice)},
};
} // namespace

PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice, const char* pName) {
  if (!pName) return nullptr;
  for (size_t i = 0; i < sizeof(kDeviceProcs) / sizeof(kDeviceProcs[0]); ++i) {
    if (strcmp(pName, kDeviceProcs[i].name) == 0) {
      return kDeviceProcs[i].fn;
    }
  }
  return nullptr;
}

PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance, const char* pName) {
  if (!pName) return nullptr;
  for (size_t i = 0; i < sizeof(kInstanceProcs) / sizeof(kInstanceProcs[0]); ++i) {
    if (strcmp(pName, kInstanceProcs[i].name) == 0) {
      return kInstanceProcs[i].fn;
    }
  }
  return vkGetDeviceProcAddr(nullptr, pName);
}

} // extern "C"
