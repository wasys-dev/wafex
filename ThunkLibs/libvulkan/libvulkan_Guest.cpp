// SPDX-License-Identifier: MIT
#include "VulkanBridgeRuntime.h"
#include "common/Guest.h"

#include <pthread.h>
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
  GuestMapEntry* next;
};

pthread_mutex_t g_guest_map_mutex = PTHREAD_MUTEX_INITIALIZER;
GuestAllocEntry* g_guest_allocs = nullptr;
GuestMapEntry* g_guest_maps = nullptr;

VkDeviceSize LookupAllocSizeLocked(VkDeviceMemory memory) {
  for (GuestAllocEntry* it = g_guest_allocs; it != nullptr; it = it->next) {
    if (it->memory == memory) {
      return it->size;
    }
  }
  return 0;
}

} // namespace

extern "C" {

#define VK_FWD(name) \
  decltype(&fex_##name) name __attribute__((alias("fex_" #name)))

VkResult vkCreateInstance(const VkInstanceCreateInfo* a, const void* b, VkInstance* c) { return fex_vkCreateInstance(a, b, c); }
void vkDestroyInstance(VkInstance a, const void* b) { fex_vkDestroyInstance(a, b); }
VkResult vkEnumeratePhysicalDevices(VkInstance a, uint32_t* b, VkPhysicalDevice* c) { return fex_vkEnumeratePhysicalDevices(a, b, c); }
void vkGetPhysicalDeviceProperties(VkPhysicalDevice a, VkPhysicalDeviceProperties* b) { fex_vkGetPhysicalDeviceProperties(a, b); }
void vkGetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice a, uint32_t* b, VkQueueFamilyProperties* c) { fex_vkGetPhysicalDeviceQueueFamilyProperties(a, b, c); }
void vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice a, VkPhysicalDeviceMemoryProperties* b) { fex_vkGetPhysicalDeviceMemoryProperties(a, b); }
VkResult vkCreateDevice(VkPhysicalDevice a, const VkDeviceCreateInfo* b, const void* c, VkDevice* d) { return fex_vkCreateDevice(a, b, c, d); }
void vkDestroyDevice(VkDevice a, const void* b) { fex_vkDestroyDevice(a, b); }
void vkGetDeviceQueue(VkDevice a, uint32_t b, uint32_t c, VkQueue* d) { fex_vkGetDeviceQueue(a, b, c, d); }
VkResult vkCreateSwapchainKHR(VkDevice a, const VkSwapchainCreateInfoKHR* b, const void* c, VkSwapchainKHR* d) { return fex_vkCreateSwapchainKHR(a, b, c, d); }
VkResult vkAcquireNextImageKHR(VkDevice a, VkSwapchainKHR b, uint64_t c, VkSemaphore d, VkFence e, uint32_t* f) { return fex_vkAcquireNextImageKHR(a, b, c, d, e, f); }
VkResult vkQueuePresentKHR(VkQueue a, const VkPresentInfoKHR* b) { return fex_vkQueuePresentKHR(a, b); }
VkResult vkCreateShaderModule(VkDevice a, const VkShaderModuleCreateInfo* b, const void* c, VkShaderModule* d) { return fex_vkCreateShaderModule(a, b, c, d); }
void vkDestroyShaderModule(VkDevice a, VkShaderModule b, const void* c) { fex_vkDestroyShaderModule(a, b, c); }
VkResult vkCreateBuffer(VkDevice a, const VkBufferCreateInfo* b, const void* c, VkBuffer* d) { return fex_vkCreateBuffer(a, b, c, d); }
VkResult vkAllocateMemory(VkDevice a, const VkMemoryAllocateInfo* b, const void* c, VkDeviceMemory* d) {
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
  void* host_dummy = nullptr;
  const VkResult rc = fex_vkMapMemory(a, b, c, d, e, &host_dummy);
  if (rc != VK_SUCCESS) {
    return rc;
  }
  VkDeviceSize map_size = d;
  if (map_size == VK_WHOLE_SIZE) {
    pthread_mutex_lock(&g_guest_map_mutex);
    const VkDeviceSize alloc_sz = LookupAllocSizeLocked(b);
    pthread_mutex_unlock(&g_guest_map_mutex);
    map_size = (alloc_sz >= c) ? (alloc_sz - c) : 0;
  }
  const size_t alloc_bytes = static_cast<size_t>(map_size > 0 ? map_size : 1);
  void* shadow = calloc(1, alloc_bytes);
  GuestMapEntry* node = static_cast<GuestMapEntry*>(calloc(1, sizeof(GuestMapEntry)));
  if (!shadow || !node) {
    free(shadow);
    free(node);
    fex_vkUnmapMemory(a, b);
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  node->device = a;
  node->memory = b;
  node->offset = c;
  node->size = map_size;
  node->ptr = shadow;
  pthread_mutex_lock(&g_guest_map_mutex);
  node->next = g_guest_maps;
  g_guest_maps = node;
  pthread_mutex_unlock(&g_guest_map_mutex);
  *f = shadow;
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
      (void)fex_vkUploadMappedRange(a, b, found->offset, found->size, found->ptr);
    }
    free(found->ptr);
    free(found);
  }
  fex_vkUnmapMemory(a, b);
}

VkResult vkFlushMappedMemoryRanges(VkDevice a, uint32_t b, const VkMappedMemoryRange* c) {
  if (b > 0 && !c) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  for (uint32_t i = 0; i < b; ++i) {
    const VkMappedMemoryRange r = c[i];
    void* mapped_ptr = nullptr;
    VkDeviceSize mapped_off = 0;
    VkDeviceSize mapped_sz = 0;
    bool found = false;
    pthread_mutex_lock(&g_guest_map_mutex);
    for (GuestMapEntry* it = g_guest_maps; it != nullptr; it = it->next) {
      if (it->memory == r.memory) {
        mapped_ptr = it->ptr;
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
VkResult vkQueueSubmit(VkQueue a, uint32_t b, const VkSubmitInfo* c, VkFence d) { return fex_vkQueueSubmit(a, b, c, d); }
VkResult vkQueueWaitIdle(VkQueue a) { return fex_vkQueueWaitIdle(a); }
VkResult vkDeviceWaitIdle(VkDevice a) { return fex_vkDeviceWaitIdle(a); }

PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice, const char* pName) {
  if (!pName) return nullptr;
  const std::string_view n(pName);
  if (n == "vkDestroyDevice") return reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyDevice);
  if (n == "vkGetDeviceQueue") return reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceQueue);
  if (n == "vkCreateSwapchainKHR") return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateSwapchainKHR);
  if (n == "vkAcquireNextImageKHR") return reinterpret_cast<PFN_vkVoidFunction>(&vkAcquireNextImageKHR);
  if (n == "vkQueuePresentKHR") return reinterpret_cast<PFN_vkVoidFunction>(&vkQueuePresentKHR);
  if (n == "vkCreateShaderModule") return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateShaderModule);
  if (n == "vkDestroyShaderModule") return reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyShaderModule);
  if (n == "vkCreateBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateBuffer);
  if (n == "vkAllocateMemory") return reinterpret_cast<PFN_vkVoidFunction>(&vkAllocateMemory);
  if (n == "vkMapMemory") return reinterpret_cast<PFN_vkVoidFunction>(&vkMapMemory);
  if (n == "vkUnmapMemory") return reinterpret_cast<PFN_vkVoidFunction>(&vkUnmapMemory);
  if (n == "vkFlushMappedMemoryRanges") return reinterpret_cast<PFN_vkVoidFunction>(&vkFlushMappedMemoryRanges);
  if (n == "vkBindBufferMemory") return reinterpret_cast<PFN_vkVoidFunction>(&vkBindBufferMemory);
  if (n == "vkCreateDescriptorSetLayout") return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateDescriptorSetLayout);
  if (n == "vkDestroyDescriptorSetLayout") return reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyDescriptorSetLayout);
  if (n == "vkCreateDescriptorPool") return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateDescriptorPool);
  if (n == "vkDestroyDescriptorPool") return reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyDescriptorPool);
  if (n == "vkAllocateDescriptorSets") return reinterpret_cast<PFN_vkVoidFunction>(&vkAllocateDescriptorSets);
  if (n == "vkUpdateDescriptorSets") return reinterpret_cast<PFN_vkVoidFunction>(&vkUpdateDescriptorSets);
  if (n == "vkCreatePipelineLayout") return reinterpret_cast<PFN_vkVoidFunction>(&vkCreatePipelineLayout);
  if (n == "vkCreateGraphicsPipelines") return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateGraphicsPipelines);
  if (n == "vkCreateComputePipelines") return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateComputePipelines);
  if (n == "vkCreateCommandPool") return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateCommandPool);
  if (n == "vkAllocateCommandBuffers") return reinterpret_cast<PFN_vkVoidFunction>(&vkAllocateCommandBuffers);
  if (n == "vkBeginCommandBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&vkBeginCommandBuffer);
  if (n == "vkCmdBindPipeline") return reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBindPipeline);
  if (n == "vkCmdBindDescriptorSets") return reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBindDescriptorSets);
  if (n == "vkCmdBeginRenderPass") return reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBeginRenderPass);
  if (n == "vkCmdBindVertexBuffers") return reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBindVertexBuffers);
  if (n == "vkCmdBindIndexBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBindIndexBuffer);
  if (n == "vkCmdDraw") return reinterpret_cast<PFN_vkVoidFunction>(&vkCmdDraw);
  if (n == "vkCmdDrawIndexed") return reinterpret_cast<PFN_vkVoidFunction>(&vkCmdDrawIndexed);
  if (n == "vkCmdDispatch") return reinterpret_cast<PFN_vkVoidFunction>(&vkCmdDispatch);
  if (n == "vkCmdEndRenderPass") return reinterpret_cast<PFN_vkVoidFunction>(&vkCmdEndRenderPass);
  if (n == "vkEndCommandBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&vkEndCommandBuffer);
  if (n == "vkQueueSubmit") return reinterpret_cast<PFN_vkVoidFunction>(&vkQueueSubmit);
  if (n == "vkQueueWaitIdle") return reinterpret_cast<PFN_vkVoidFunction>(&vkQueueWaitIdle);
  if (n == "vkDeviceWaitIdle") return reinterpret_cast<PFN_vkVoidFunction>(&vkDeviceWaitIdle);
  return nullptr;
}

PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance, const char* pName) {
  if (!pName) return nullptr;
  const std::string_view n(pName);
  if (n == "vkCreateInstance") return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateInstance);
  if (n == "vkDestroyInstance") return reinterpret_cast<PFN_vkVoidFunction>(&vkDestroyInstance);
  if (n == "vkEnumeratePhysicalDevices") return reinterpret_cast<PFN_vkVoidFunction>(&vkEnumeratePhysicalDevices);
  if (n == "vkGetPhysicalDeviceProperties") return reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceProperties);
  if (n == "vkGetPhysicalDeviceQueueFamilyProperties") return reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceQueueFamilyProperties);
  if (n == "vkGetPhysicalDeviceMemoryProperties") return reinterpret_cast<PFN_vkVoidFunction>(&vkGetPhysicalDeviceMemoryProperties);
  if (n == "vkCreateDevice") return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateDevice);
  return vkGetDeviceProcAddr(nullptr, pName);
}

} // extern "C"
