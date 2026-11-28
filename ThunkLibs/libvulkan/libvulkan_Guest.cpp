// SPDX-License-Identifier: MIT
#include "VulkanBridgeRuntime.h"
#include "common/Guest.h"

#include <string_view>

#include "thunkgen_guest_libvulkan.inl"

LOAD_LIB(libvulkan)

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
VkResult vkAllocateMemory(VkDevice a, const VkMemoryAllocateInfo* b, const void* c, VkDeviceMemory* d) { return fex_vkAllocateMemory(a, b, c, d); }
VkResult vkMapMemory(VkDevice a, VkDeviceMemory b, VkDeviceSize c, VkDeviceSize d, VkFlags e, void** f) { return fex_vkMapMemory(a, b, c, d, e, f); }
void vkUnmapMemory(VkDevice a, VkDeviceMemory b) { fex_vkUnmapMemory(a, b); }
VkResult vkFlushMappedMemoryRanges(VkDevice a, uint32_t b, const VkMappedMemoryRange* c) { return fex_vkFlushMappedMemoryRanges(a, b, c); }
VkResult vkBindBufferMemory(VkDevice a, VkBuffer b, VkDeviceMemory c, VkDeviceSize d) { return fex_vkBindBufferMemory(a, b, c, d); }
VkResult vkCreatePipelineLayout(VkDevice a, const VkPipelineLayoutCreateInfo* b, const void* c, VkPipelineLayout* d) { return fex_vkCreatePipelineLayout(a, b, c, d); }
VkResult vkCreateGraphicsPipelines(VkDevice a, void* b, uint32_t c, const VkGraphicsPipelineCreateInfo* d, const void* e, VkPipeline* f) { return fex_vkCreateGraphicsPipelines(a, b, c, d, e, f); }
VkResult vkCreateComputePipelines(VkDevice a, void* b, uint32_t c, const VkComputePipelineCreateInfo* d, const void* e, VkPipeline* f) { return fex_vkCreateComputePipelines(a, b, c, d, e, f); }
VkResult vkCreateCommandPool(VkDevice a, const VkCommandPoolCreateInfo* b, const void* c, VkCommandPool* d) { return fex_vkCreateCommandPool(a, b, c, d); }
VkResult vkAllocateCommandBuffers(VkDevice a, const VkCommandBufferAllocateInfo* b, VkCommandBuffer* c) { return fex_vkAllocateCommandBuffers(a, b, c); }
VkResult vkBeginCommandBuffer(VkCommandBuffer a, const VkCommandBufferBeginInfo* b) { return fex_vkBeginCommandBuffer(a, b); }
void vkCmdBindPipeline(VkCommandBuffer a, uint32_t b, VkPipeline c) { fex_vkCmdBindPipeline(a, b, c); }
void vkCmdBeginRenderPass(VkCommandBuffer a, const VkRenderPassBeginInfo* b, uint32_t c) { fex_vkCmdBeginRenderPass(a, b, c); }
void vkCmdBindVertexBuffers(VkCommandBuffer a, uint32_t b, uint32_t c, const VkBuffer* d, const VkDeviceSize* e) { fex_vkCmdBindVertexBuffers(a, b, c, d, e); }
void vkCmdDraw(VkCommandBuffer a, uint32_t b, uint32_t c, uint32_t d, uint32_t e) { fex_vkCmdDraw(a, b, c, d, e); }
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
  if (n == "vkCreatePipelineLayout") return reinterpret_cast<PFN_vkVoidFunction>(&vkCreatePipelineLayout);
  if (n == "vkCreateGraphicsPipelines") return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateGraphicsPipelines);
  if (n == "vkCreateComputePipelines") return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateComputePipelines);
  if (n == "vkCreateCommandPool") return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateCommandPool);
  if (n == "vkAllocateCommandBuffers") return reinterpret_cast<PFN_vkVoidFunction>(&vkAllocateCommandBuffers);
  if (n == "vkBeginCommandBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&vkBeginCommandBuffer);
  if (n == "vkCmdBindPipeline") return reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBindPipeline);
  if (n == "vkCmdBeginRenderPass") return reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBeginRenderPass);
  if (n == "vkCmdBindVertexBuffers") return reinterpret_cast<PFN_vkVoidFunction>(&vkCmdBindVertexBuffers);
  if (n == "vkCmdDraw") return reinterpret_cast<PFN_vkVoidFunction>(&vkCmdDraw);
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
