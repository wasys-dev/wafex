// SPDX-License-Identifier: MIT
//
// Phase 3 Vulkan -> WebGPU 3D Rotating Colored Cube Guest.
// Embedded SPIR-V arrays generated with:
//   /usr/bin/glslangValidator -V <shader.{vert,frag}> -o <shader>.spv
// from #version 450 GLSL sources:
//   - VS: aPos (loc 0), aCol (loc 1), UBO MVP (set 0, binding 0)
//   - FS: vCol (loc 0) -> fragColor

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int32_t VkResult;
typedef uint32_t VkBool32;
typedef uint32_t VkFlags;
typedef uint64_t VkDeviceSize;

typedef struct VkInstance_T* VkInstance;
typedef struct VkPhysicalDevice_T* VkPhysicalDevice;
typedef struct VkDevice_T* VkDevice;
typedef struct VkQueue_T* VkQueue;
typedef struct VkCommandPool_T* VkCommandPool;
typedef struct VkCommandBuffer_T* VkCommandBuffer;
typedef struct VkBuffer_T* VkBuffer;
typedef struct VkDeviceMemory_T* VkDeviceMemory;
typedef struct VkShaderModule_T* VkShaderModule;
typedef struct VkPipelineLayout_T* VkPipelineLayout;
typedef struct VkPipeline_T* VkPipeline;
typedef struct VkRenderPass_T* VkRenderPass;
typedef struct VkFramebuffer_T* VkFramebuffer;
typedef struct VkSwapchainKHR_T* VkSwapchainKHR;
typedef struct VkSurfaceKHR_T* VkSurfaceKHR;
typedef struct VkSemaphore_T* VkSemaphore;
typedef struct VkFence_T* VkFence;
typedef struct VkDescriptorSetLayout_T* VkDescriptorSetLayout;
typedef struct VkDescriptorPool_T* VkDescriptorPool;
typedef struct VkDescriptorSet_T* VkDescriptorSet;

#define VK_SUCCESS 0
#define VK_FALSE 0u
#define VK_TRUE 1u
#define VK_WHOLE_SIZE (~0ULL)
#define VK_MAKE_API_VERSION(variant, major, minor, patch) \
  ((((uint32_t)(variant)) << 29) | (((uint32_t)(major)) << 22) | \
   (((uint32_t)(minor)) << 12) | ((uint32_t)(patch)))

#define VK_FORMAT_B8G8R8A8_UNORM 44u
#define VK_FORMAT_R32G32B32_SFLOAT 106u
#define VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT 0x00000010u
#define VK_BUFFER_USAGE_INDEX_BUFFER_BIT 0x00000040u
#define VK_BUFFER_USAGE_VERTEX_BUFFER_BIT 0x00000080u
#define VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER 6u
#define VK_SHADER_STAGE_VERTEX_BIT 0x00000001u
#define VK_SHADER_STAGE_FRAGMENT_BIT 0x00000010u
#define VK_PIPELINE_BIND_POINT_GRAPHICS 0u
#define VK_INDEX_TYPE_UINT16 0u
#define VK_CULL_MODE_NONE 0u

typedef struct VkExtent2D {
  uint32_t width;
  uint32_t height;
} VkExtent2D;

typedef struct VkOffset2D {
  int32_t x;
  int32_t y;
} VkOffset2D;

typedef struct VkRect2D {
  VkOffset2D offset;
  VkExtent2D extent;
} VkRect2D;

typedef struct VkApplicationInfo {
  uint32_t sType;
  const void* pNext;
  const char* pApplicationName;
  uint32_t applicationVersion;
  const char* pEngineName;
  uint32_t engineVersion;
  uint32_t apiVersion;
} VkApplicationInfo;

typedef struct VkInstanceCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  const VkApplicationInfo* pApplicationInfo;
  uint32_t enabledLayerCount;
  const char* const* ppEnabledLayerNames;
  uint32_t enabledExtensionCount;
  const char* const* ppEnabledExtensionNames;
} VkInstanceCreateInfo;

typedef struct VkDeviceQueueCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  uint32_t queueFamilyIndex;
  uint32_t queueCount;
  const float* pQueuePriorities;
} VkDeviceQueueCreateInfo;

typedef struct VkDeviceCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  uint32_t queueCreateInfoCount;
  const VkDeviceQueueCreateInfo* pQueueCreateInfos;
  uint32_t enabledLayerCount;
  const char* const* ppEnabledLayerNames;
  uint32_t enabledExtensionCount;
  const char* const* ppEnabledExtensionNames;
  const void* pEnabledFeatures;
} VkDeviceCreateInfo;

typedef struct VkSwapchainCreateInfoKHR {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  VkSurfaceKHR surface;
  uint32_t minImageCount;
  uint32_t imageFormat;
  uint32_t imageColorSpace;
  VkExtent2D imageExtent;
  uint32_t imageArrayLayers;
  VkFlags imageUsage;
  uint32_t imageSharingMode;
  uint32_t queueFamilyIndexCount;
  const uint32_t* pQueueFamilyIndices;
  uint32_t preTransform;
  uint32_t compositeAlpha;
  uint32_t presentMode;
  VkBool32 clipped;
  VkSwapchainKHR oldSwapchain;
} VkSwapchainCreateInfoKHR;

typedef struct VkPresentInfoKHR {
  uint32_t sType;
  const void* pNext;
  uint32_t waitSemaphoreCount;
  const VkSemaphore* pWaitSemaphores;
  uint32_t swapchainCount;
  const VkSwapchainKHR* pSwapchains;
  const uint32_t* pImageIndices;
  VkResult* pResults;
} VkPresentInfoKHR;

typedef struct VkShaderModuleCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  size_t codeSize;
  const uint32_t* pCode;
} VkShaderModuleCreateInfo;

typedef struct VkBufferCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  VkDeviceSize size;
  VkFlags usage;
  uint32_t sharingMode;
  uint32_t queueFamilyIndexCount;
  const uint32_t* pQueueFamilyIndices;
} VkBufferCreateInfo;

typedef struct VkMemoryAllocateInfo {
  uint32_t sType;
  const void* pNext;
  VkDeviceSize allocationSize;
  uint32_t memoryTypeIndex;
} VkMemoryAllocateInfo;

typedef struct VkMappedMemoryRange {
  uint32_t sType;
  const void* pNext;
  VkDeviceMemory memory;
  VkDeviceSize offset;
  VkDeviceSize size;
} VkMappedMemoryRange;

typedef struct VkDescriptorSetLayoutBinding {
  uint32_t binding;
  uint32_t descriptorType;
  uint32_t descriptorCount;
  VkFlags stageFlags;
  const void* pImmutableSamplers;
} VkDescriptorSetLayoutBinding;

typedef struct VkDescriptorSetLayoutCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  uint32_t bindingCount;
  const VkDescriptorSetLayoutBinding* pBindings;
} VkDescriptorSetLayoutCreateInfo;

typedef struct VkDescriptorPoolSize {
  uint32_t type;
  uint32_t descriptorCount;
} VkDescriptorPoolSize;

typedef struct VkDescriptorPoolCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  uint32_t maxSets;
  uint32_t poolSizeCount;
  const VkDescriptorPoolSize* pPoolSizes;
} VkDescriptorPoolCreateInfo;

typedef struct VkDescriptorSetAllocateInfo {
  uint32_t sType;
  const void* pNext;
  VkDescriptorPool descriptorPool;
  uint32_t descriptorSetCount;
  const VkDescriptorSetLayout* pSetLayouts;
} VkDescriptorSetAllocateInfo;

typedef struct VkDescriptorBufferInfo {
  VkBuffer buffer;
  VkDeviceSize offset;
  VkDeviceSize range;
} VkDescriptorBufferInfo;

typedef struct VkWriteDescriptorSet {
  uint32_t sType;
  const void* pNext;
  VkDescriptorSet dstSet;
  uint32_t dstBinding;
  uint32_t dstArrayElement;
  uint32_t descriptorCount;
  uint32_t descriptorType;
  const void* pImageInfo;
  const VkDescriptorBufferInfo* pBufferInfo;
  const void* pTexelBufferView;
} VkWriteDescriptorSet;

typedef struct VkPipelineLayoutCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  uint32_t setLayoutCount;
  const VkDescriptorSetLayout* pSetLayouts;
  uint32_t pushConstantRangeCount;
  const void* pPushConstantRanges;
} VkPipelineLayoutCreateInfo;

typedef struct VkPipelineShaderStageCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  uint32_t stage;
  VkShaderModule module;
  const char* pName;
  const void* pSpecializationInfo;
} VkPipelineShaderStageCreateInfo;

typedef struct VkVertexInputBindingDescription {
  uint32_t binding;
  uint32_t stride;
  uint32_t inputRate;
} VkVertexInputBindingDescription;

typedef struct VkVertexInputAttributeDescription {
  uint32_t location;
  uint32_t binding;
  uint32_t format;
  uint32_t offset;
} VkVertexInputAttributeDescription;

typedef struct VkPipelineVertexInputStateCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  uint32_t vertexBindingDescriptionCount;
  const VkVertexInputBindingDescription* pVertexBindingDescriptions;
  uint32_t vertexAttributeDescriptionCount;
  const VkVertexInputAttributeDescription* pVertexAttributeDescriptions;
} VkPipelineVertexInputStateCreateInfo;

typedef struct VkPipelineRasterizationStateCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  VkBool32 depthClampEnable;
  VkBool32 rasterizerDiscardEnable;
  uint32_t polygonMode;
  VkFlags cullMode;
  uint32_t frontFace;
  VkBool32 depthBiasEnable;
  float depthBiasConstantFactor;
  float depthBiasClamp;
  float depthBiasSlopeFactor;
  float lineWidth;
} VkPipelineRasterizationStateCreateInfo;

typedef struct VkStencilOpState {
  uint32_t failOp;
  uint32_t passOp;
  uint32_t depthFailOp;
  uint32_t compareOp;
  uint32_t compareMask;
  uint32_t writeMask;
  uint32_t reference;
} VkStencilOpState;

typedef struct VkPipelineDepthStencilStateCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  VkBool32 depthTestEnable;
  VkBool32 depthWriteEnable;
  uint32_t depthCompareOp;
  VkBool32 depthBoundsTestEnable;
  VkBool32 stencilTestEnable;
  VkStencilOpState front;
  VkStencilOpState back;
  float minDepthBounds;
  float maxDepthBounds;
} VkPipelineDepthStencilStateCreateInfo;

typedef struct VkGraphicsPipelineCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  uint32_t stageCount;
  const VkPipelineShaderStageCreateInfo* pStages;
  const VkPipelineVertexInputStateCreateInfo* pVertexInputState;
  const void* pInputAssemblyState;
  const void* pTessellationState;
  const void* pViewportState;
  const VkPipelineRasterizationStateCreateInfo* pRasterizationState;
  const void* pMultisampleState;
  const VkPipelineDepthStencilStateCreateInfo* pDepthStencilState;
  const void* pColorBlendState;
  const void* pDynamicState;
  VkPipelineLayout layout;
  VkRenderPass renderPass;
  uint32_t subpass;
  VkPipeline basePipelineHandle;
  int32_t basePipelineIndex;
} VkGraphicsPipelineCreateInfo;

typedef struct VkCommandPoolCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  uint32_t queueFamilyIndex;
} VkCommandPoolCreateInfo;

typedef struct VkCommandBufferAllocateInfo {
  uint32_t sType;
  const void* pNext;
  VkCommandPool commandPool;
  uint32_t level;
  uint32_t commandBufferCount;
} VkCommandBufferAllocateInfo;

typedef struct VkCommandBufferBeginInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  const void* pInheritanceInfo;
} VkCommandBufferBeginInfo;

typedef union VkClearColorValue {
  float float32[4];
} VkClearColorValue;

typedef union VkClearValue {
  VkClearColorValue color;
} VkClearValue;

typedef struct VkRenderPassBeginInfo {
  uint32_t sType;
  const void* pNext;
  VkRenderPass renderPass;
  VkFramebuffer framebuffer;
  VkRect2D renderArea;
  uint32_t clearValueCount;
  const VkClearValue* pClearValues;
} VkRenderPassBeginInfo;

typedef struct VkSubmitInfo {
  uint32_t sType;
  const void* pNext;
  uint32_t waitSemaphoreCount;
  const VkSemaphore* pWaitSemaphores;
  const VkFlags* pWaitDstStageMask;
  uint32_t commandBufferCount;
  const VkCommandBuffer* pCommandBuffers;
  uint32_t signalSemaphoreCount;
  const VkSemaphore* pSignalSemaphores;
} VkSubmitInfo;

VkResult vkCreateInstance(const VkInstanceCreateInfo* pCreateInfo, const void* pAllocator, VkInstance* pInstance);
void vkDestroyInstance(VkInstance instance, const void* pAllocator);
VkResult vkEnumeratePhysicalDevices(VkInstance instance, uint32_t* pPhysicalDeviceCount, VkPhysicalDevice* pPhysicalDevices);
VkResult vkCreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo, const void* pAllocator, VkDevice* pDevice);
void vkDestroyDevice(VkDevice device, const void* pAllocator);
void vkGetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue* pQueue);
VkResult vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo, const void* pAllocator, VkSwapchainKHR* pSwapchain);
VkResult vkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* pImageIndex);
VkResult vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo);
VkResult vkCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo* pCreateInfo, const void* pAllocator, VkShaderModule* pShaderModule);
void vkDestroyShaderModule(VkDevice device, VkShaderModule shaderModule, const void* pAllocator);
VkResult vkCreateBuffer(VkDevice device, const VkBufferCreateInfo* pCreateInfo, const void* pAllocator, VkBuffer* pBuffer);
VkResult vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo* pAllocateInfo, const void* pAllocator, VkDeviceMemory* pMemory);
VkResult vkMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkFlags flags, void** ppData);
void vkUnmapMemory(VkDevice device, VkDeviceMemory memory);
VkResult vkFlushMappedMemoryRanges(VkDevice device, uint32_t memoryRangeCount, const VkMappedMemoryRange* pMemoryRanges);
VkResult vkBindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize memoryOffset);
VkResult vkCreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo* pCreateInfo, const void* pAllocator, VkDescriptorSetLayout* pSetLayout);
void vkDestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout descriptorSetLayout, const void* pAllocator);
VkResult vkCreateDescriptorPool(VkDevice device, const VkDescriptorPoolCreateInfo* pCreateInfo, const void* pAllocator, VkDescriptorPool* pDescriptorPool);
void vkDestroyDescriptorPool(VkDevice device, VkDescriptorPool descriptorPool, const void* pAllocator);
VkResult vkAllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo* pAllocateInfo, VkDescriptorSet* pDescriptorSets);
void vkUpdateDescriptorSets(VkDevice device, uint32_t descriptorWriteCount, const VkWriteDescriptorSet* pDescriptorWrites, uint32_t descriptorCopyCount, const void* pDescriptorCopies);
VkResult vkCreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo* pCreateInfo, const void* pAllocator, VkPipelineLayout* pPipelineLayout);
VkResult vkCreateGraphicsPipelines(VkDevice device, void* pipelineCache, uint32_t createInfoCount, const VkGraphicsPipelineCreateInfo* pCreateInfos, const void* pAllocator, VkPipeline* pPipelines);
VkResult vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo* pCreateInfo, const void* pAllocator, VkCommandPool* pCommandPool);
VkResult vkAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* pAllocateInfo, VkCommandBuffer* pCommandBuffers);
VkResult vkBeginCommandBuffer(VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo* pBeginInfo);
void vkCmdBindPipeline(VkCommandBuffer commandBuffer, uint32_t pipelineBindPoint, VkPipeline pipeline);
void vkCmdBindDescriptorSets(VkCommandBuffer commandBuffer, uint32_t pipelineBindPoint, VkPipelineLayout layout, uint32_t firstSet, uint32_t descriptorSetCount, const VkDescriptorSet* pDescriptorSets, uint32_t dynamicOffsetCount, const uint32_t* pDynamicOffsets);
void vkCmdBeginRenderPass(VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin, uint32_t contents);
void vkCmdBindVertexBuffers(VkCommandBuffer commandBuffer, uint32_t firstBinding, uint32_t bindingCount, const VkBuffer* pBuffers, const VkDeviceSize* pOffsets);
void vkCmdBindIndexBuffer(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t indexType);
void vkCmdDrawIndexed(VkCommandBuffer commandBuffer, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance);
void vkCmdEndRenderPass(VkCommandBuffer commandBuffer);
VkResult vkEndCommandBuffer(VkCommandBuffer commandBuffer);
VkResult vkQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence);
VkResult vkDeviceWaitIdle(VkDevice device);

static const uint32_t k_cube_vs_spirv[311] = {
  0x07230203u, 0x00010000u, 0x0008000bu, 0x00000027u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
  0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
  0x0009000fu, 0x00000000u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000du, 0x00000019u, 0x00000024u,
  0x00000025u, 0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u, 0x6e69616du, 0x00000000u,
  0x00060005u, 0x0000000bu, 0x505f6c67u, 0x65567265u, 0x78657472u, 0x00000000u, 0x00060006u, 0x0000000bu,
  0x00000000u, 0x505f6c67u, 0x7469736fu, 0x006e6f69u, 0x00070006u, 0x0000000bu, 0x00000001u, 0x505f6c67u,
  0x746e696fu, 0x657a6953u, 0x00000000u, 0x00070006u, 0x0000000bu, 0x00000002u, 0x435f6c67u, 0x4470696cu,
  0x61747369u, 0x0065636eu, 0x00070006u, 0x0000000bu, 0x00000003u, 0x435f6c67u, 0x446c6c75u, 0x61747369u,
  0x0065636eu, 0x00030005u, 0x0000000du, 0x00000000u, 0x00030005u, 0x00000011u, 0x0050564du, 0x00040006u,
  0x00000011u, 0x00000000u, 0x0070766du, 0x00030005u, 0x00000013u, 0x00000000u, 0x00040005u, 0x00000019u,
  0x736f5061u, 0x00000000u, 0x00040005u, 0x00000024u, 0x6c6f4376u, 0x00000000u, 0x00040005u, 0x00000025u,
  0x6c6f4361u, 0x00000000u, 0x00030047u, 0x0000000bu, 0x00000002u, 0x00050048u, 0x0000000bu, 0x00000000u,
  0x0000000bu, 0x00000000u, 0x00050048u, 0x0000000bu, 0x00000001u, 0x0000000bu, 0x00000001u, 0x00050048u,
  0x0000000bu, 0x00000002u, 0x0000000bu, 0x00000003u, 0x00050048u, 0x0000000bu, 0x00000003u, 0x0000000bu,
  0x00000004u, 0x00030047u, 0x00000011u, 0x00000002u, 0x00040048u, 0x00000011u, 0x00000000u, 0x00000005u,
  0x00050048u, 0x00000011u, 0x00000000u, 0x00000007u, 0x00000010u, 0x00050048u, 0x00000011u, 0x00000000u,
  0x00000023u, 0x00000000u, 0x00040047u, 0x00000013u, 0x00000021u, 0x00000000u, 0x00040047u, 0x00000013u,
  0x00000022u, 0x00000000u, 0x00040047u, 0x00000019u, 0x0000001eu, 0x00000000u, 0x00040047u, 0x00000024u,
  0x0000001eu, 0x00000000u, 0x00040047u, 0x00000025u, 0x0000001eu, 0x00000001u, 0x00020013u, 0x00000002u,
  0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u,
  0x00000006u, 0x00000004u, 0x00040015u, 0x00000008u, 0x00000020u, 0x00000000u, 0x0004002bu, 0x00000008u,
  0x00000009u, 0x00000001u, 0x0004001cu, 0x0000000au, 0x00000006u, 0x00000009u, 0x0006001eu, 0x0000000bu,
  0x00000007u, 0x00000006u, 0x0000000au, 0x0000000au, 0x00040020u, 0x0000000cu, 0x00000003u, 0x0000000bu,
  0x0004003bu, 0x0000000cu, 0x0000000du, 0x00000003u, 0x00040015u, 0x0000000eu, 0x00000020u, 0x00000001u,
  0x0004002bu, 0x0000000eu, 0x0000000fu, 0x00000000u, 0x00040018u, 0x00000010u, 0x00000007u, 0x00000004u,
  0x0003001eu, 0x00000011u, 0x00000010u, 0x00040020u, 0x00000012u, 0x00000002u, 0x00000011u, 0x0004003bu,
  0x00000012u, 0x00000013u, 0x00000002u, 0x00040020u, 0x00000014u, 0x00000002u, 0x00000010u, 0x00040017u,
  0x00000017u, 0x00000006u, 0x00000003u, 0x00040020u, 0x00000018u, 0x00000001u, 0x00000017u, 0x0004003bu,
  0x00000018u, 0x00000019u, 0x00000001u, 0x0004002bu, 0x00000006u, 0x0000001bu, 0x3f800000u, 0x00040020u,
  0x00000021u, 0x00000003u, 0x00000007u, 0x00040020u, 0x00000023u, 0x00000003u, 0x00000017u, 0x0004003bu,
  0x00000023u, 0x00000024u, 0x00000003u, 0x0004003bu, 0x00000018u, 0x00000025u, 0x00000001u, 0x00050036u,
  0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u, 0x00050041u, 0x00000014u,
  0x00000015u, 0x00000013u, 0x0000000fu, 0x0004003du, 0x00000010u, 0x00000016u, 0x00000015u, 0x0004003du,
  0x00000017u, 0x0000001au, 0x00000019u, 0x00050051u, 0x00000006u, 0x0000001cu, 0x0000001au, 0x00000000u,
  0x00050051u, 0x00000006u, 0x0000001du, 0x0000001au, 0x00000001u, 0x00050051u, 0x00000006u, 0x0000001eu,
  0x0000001au, 0x00000002u, 0x00070050u, 0x00000007u, 0x0000001fu, 0x0000001cu, 0x0000001du, 0x0000001eu,
  0x0000001bu, 0x00050091u, 0x00000007u, 0x00000020u, 0x00000016u, 0x0000001fu, 0x00050041u, 0x00000021u,
  0x00000022u, 0x0000000du, 0x0000000fu, 0x0003003eu, 0x00000022u, 0x00000020u, 0x0004003du, 0x00000017u,
  0x00000026u, 0x00000025u, 0x0003003eu, 0x00000024u, 0x00000026u, 0x000100fdu, 0x00010038u,
};

static const uint32_t k_cube_fs_spirv[124] = {
  0x07230203u, 0x00010000u, 0x0008000bu, 0x00000013u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
  0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
  0x0007000fu, 0x00000004u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00000009u, 0x0000000cu, 0x00030010u,
  0x00000004u, 0x00000007u, 0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u, 0x6e69616du,
  0x00000000u, 0x00050005u, 0x00000009u, 0x67617266u, 0x6f6c6f43u, 0x00000072u, 0x00040005u, 0x0000000cu,
  0x6c6f4376u, 0x00000000u, 0x00040047u, 0x00000009u, 0x0000001eu, 0x00000000u, 0x00040047u, 0x0000000cu,
  0x0000001eu, 0x00000000u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u,
  0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000004u, 0x00040020u, 0x00000008u,
  0x00000003u, 0x00000007u, 0x0004003bu, 0x00000008u, 0x00000009u, 0x00000003u, 0x00040017u, 0x0000000au,
  0x00000006u, 0x00000003u, 0x00040020u, 0x0000000bu, 0x00000001u, 0x0000000au, 0x0004003bu, 0x0000000bu,
  0x0000000cu, 0x00000001u, 0x0004002bu, 0x00000006u, 0x0000000eu, 0x3f800000u, 0x00050036u, 0x00000002u,
  0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u, 0x0004003du, 0x0000000au, 0x0000000du,
  0x0000000cu, 0x00050051u, 0x00000006u, 0x0000000fu, 0x0000000du, 0x00000000u, 0x00050051u, 0x00000006u,
  0x00000010u, 0x0000000du, 0x00000001u, 0x00050051u, 0x00000006u, 0x00000011u, 0x0000000du, 0x00000002u,
  0x00070050u, 0x00000007u, 0x00000012u, 0x0000000fu, 0x00000010u, 0x00000011u, 0x0000000eu, 0x0003003eu,
  0x00000009u, 0x00000012u, 0x000100fdu, 0x00010038u,
};

typedef struct Vertex {
  float pos[3];
  float col[3];
} Vertex;

static void mat4_mul(float out[16], const float a[16], const float b[16]) {
  for (int c = 0; c < 4; ++c) {
    for (int r = 0; r < 4; ++r) {
      float sum = 0.0f;
      for (int k = 0; k < 4; ++k) {
        sum += a[k * 4 + r] * b[c * 4 + k];
      }
      out[c * 4 + r] = sum;
    }
  }
}

static void build_mvp(float out[16], float angle_y, float angle_x) {
  const float fov_y = 0.85f;
  const float f = 1.0f / tanf(fov_y * 0.5f);
  const float znear = 0.1f;
  const float zfar = 100.0f;
  // WebGPU [0, 1] depth clip perspective matrix (column-major)
  const float proj[16] = {
      f, 0.0f, 0.0f, 0.0f,
      0.0f, f, 0.0f, 0.0f,
      0.0f, 0.0f, zfar / (znear - zfar), -1.0f,
      0.0f, 0.0f, (znear * zfar) / (znear - zfar), 0.0f,
  };
  const float view[16] = {
      1.0f, 0.0f, 0.0f, 0.0f,
      0.0f, 1.0f, 0.0f, 0.0f,
      0.0f, 0.0f, 1.0f, 0.0f,
      0.0f, 0.0f, -3.2f, 1.0f,
  };
  const float cy = cosf(angle_y), sy = sinf(angle_y);
  const float cx = cosf(angle_x), sx = sinf(angle_x);
  const float ry[16] = {
      cy, 0.0f, -sy, 0.0f,
      0.0f, 1.0f, 0.0f, 0.0f,
      sy, 0.0f, cy, 0.0f,
      0.0f, 0.0f, 0.0f, 1.0f,
  };
  const float rx[16] = {
      1.0f, 0.0f, 0.0f, 0.0f,
      0.0f, cx, sx, 0.0f,
      0.0f, -sx, cx, 0.0f,
      0.0f, 0.0f, 0.0f, 1.0f,
  };
  float model[16], vm[16];
  mat4_mul(model, ry, rx);
  mat4_mul(vm, view, model);
  mat4_mul(out, proj, vm);
}

static int upload_buffer(VkDevice dev, VkDeviceSize size, VkFlags usage, const void* data,
                         VkBuffer* out_buf, VkDeviceMemory* out_mem) {
  VkBufferCreateInfo bci = {0, NULL, 0, size, usage, 0};
  if (vkCreateBuffer(dev, &bci, NULL, out_buf) != VK_SUCCESS || !*out_buf) {
    return 0;
  }
  VkMemoryAllocateInfo mai = {0, NULL, size, 1};
  if (vkAllocateMemory(dev, &mai, NULL, out_mem) != VK_SUCCESS || !*out_mem) {
    return 0;
  }
  if (vkBindBufferMemory(dev, *out_buf, *out_mem, 0) != VK_SUCCESS) {
    return 0;
  }
  if (data) {
    void* mapped = NULL;
    if (vkMapMemory(dev, *out_mem, 0, size, 0, &mapped) != VK_SUCCESS || !mapped) {
      return 0;
    }
    memcpy(mapped, data, (size_t)size);
    VkMappedMemoryRange rng = {0, NULL, *out_mem, 0, size};
    if (vkFlushMappedMemoryRanges(dev, 1, &rng) != VK_SUCCESS) {
      return 0;
    }
    vkUnmapMemory(dev, *out_mem);
  }
  return 1;
}

int main(void) {
  VkApplicationInfo app = {0, NULL, "vk-3d-cube", 1, "fex", 1,
                           VK_MAKE_API_VERSION(0, 1, 2, 0)};
  VkInstanceCreateInfo ici = {0, NULL, 0, &app, 0, NULL, 0, NULL};
  VkInstance inst = NULL;
  if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS || !inst) {
    fprintf(stderr, "vkCreateInstance failed\n");
    return 1;
  }

  uint32_t phys_count = 1;
  VkPhysicalDevice phys = NULL;
  if (vkEnumeratePhysicalDevices(inst, &phys_count, &phys) != VK_SUCCESS || !phys) {
    fprintf(stderr, "vkEnumeratePhysicalDevices failed\n");
    return 2;
  }

  float qprio = 1.0f;
  VkDeviceQueueCreateInfo qci = {0, NULL, 0, 0, 1, &qprio};
  VkDeviceCreateInfo dci = {0, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
  VkDevice dev = NULL;
  if (vkCreateDevice(phys, &dci, NULL, &dev) != VK_SUCCESS || !dev) {
    fprintf(stderr, "vkCreateDevice failed\n");
    return 3;
  }

  VkQueue queue = NULL;
  vkGetDeviceQueue(dev, 0, 0, &queue);
  if (!queue) {
    fprintf(stderr, "vkGetDeviceQueue failed\n");
    return 4;
  }

  VkSwapchainCreateInfoKHR sci = {
      0, NULL, 0, NULL, 2, VK_FORMAT_B8G8R8A8_UNORM, 0, {256, 256}, 1, 0};
  VkSwapchainKHR swapchain = NULL;
  if (vkCreateSwapchainKHR(dev, &sci, NULL, &swapchain) != VK_SUCCESS || !swapchain) {
    fprintf(stderr, "vkCreateSwapchainKHR failed\n");
    return 5;
  }

  static const Vertex k_vertices[24] = {
      // +Z front (red)
      {{-0.8f, -0.8f,  0.8f}, {1.0f, 0.2f, 0.2f}},
      {{ 0.8f, -0.8f,  0.8f}, {1.0f, 0.2f, 0.2f}},
      {{ 0.8f,  0.8f,  0.8f}, {1.0f, 0.2f, 0.2f}},
      {{-0.8f,  0.8f,  0.8f}, {1.0f, 0.2f, 0.2f}},
      // -Z back (green)
      {{ 0.8f, -0.8f, -0.8f}, {0.2f, 1.0f, 0.2f}},
      {{-0.8f, -0.8f, -0.8f}, {0.2f, 1.0f, 0.2f}},
      {{-0.8f,  0.8f, -0.8f}, {0.2f, 1.0f, 0.2f}},
      {{ 0.8f,  0.8f, -0.8f}, {0.2f, 1.0f, 0.2f}},
      // +X right (blue)
      {{ 0.8f, -0.8f,  0.8f}, {0.2f, 0.4f, 1.0f}},
      {{ 0.8f, -0.8f, -0.8f}, {0.2f, 0.4f, 1.0f}},
      {{ 0.8f,  0.8f, -0.8f}, {0.2f, 0.4f, 1.0f}},
      {{ 0.8f,  0.8f,  0.8f}, {0.2f, 0.4f, 1.0f}},
      // -X left (yellow)
      {{-0.8f, -0.8f, -0.8f}, {1.0f, 0.9f, 0.1f}},
      {{-0.8f, -0.8f,  0.8f}, {1.0f, 0.9f, 0.1f}},
      {{-0.8f,  0.8f,  0.8f}, {1.0f, 0.9f, 0.1f}},
      {{-0.8f,  0.8f, -0.8f}, {1.0f, 0.9f, 0.1f}},
      // +Y top (cyan)
      {{-0.8f,  0.8f,  0.8f}, {0.1f, 0.9f, 1.0f}},
      {{ 0.8f,  0.8f,  0.8f}, {0.1f, 0.9f, 1.0f}},
      {{ 0.8f,  0.8f, -0.8f}, {0.1f, 0.9f, 1.0f}},
      {{-0.8f,  0.8f, -0.8f}, {0.1f, 0.9f, 1.0f}},
      // -Y bottom (magenta)
      {{-0.8f, -0.8f, -0.8f}, {1.0f, 0.2f, 0.9f}},
      {{ 0.8f, -0.8f, -0.8f}, {1.0f, 0.2f, 0.9f}},
      {{ 0.8f, -0.8f,  0.8f}, {1.0f, 0.2f, 0.9f}},
      {{-0.8f, -0.8f,  0.8f}, {1.0f, 0.2f, 0.9f}},
  };
  static const uint16_t k_indices[36] = {
       0,  1,  2,   0,  2,  3,
       4,  5,  6,   4,  6,  7,
       8,  9, 10,   8, 10, 11,
      12, 13, 14,  12, 14, 15,
      16, 17, 18,  16, 18, 19,
      20, 21, 22,  20, 22, 23,
  };

  VkBuffer vbo = NULL, ibo = NULL, ubo = NULL;
  VkDeviceMemory vbo_mem = NULL, ibo_mem = NULL, ubo_mem = NULL;
  if (!upload_buffer(dev, sizeof(k_vertices), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, k_vertices, &vbo, &vbo_mem) ||
      !upload_buffer(dev, sizeof(k_indices), VK_BUFFER_USAGE_INDEX_BUFFER_BIT, k_indices, &ibo, &ibo_mem) ||
      !upload_buffer(dev, 64, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, NULL, &ubo, &ubo_mem)) {
    fprintf(stderr, "buffer upload failed\n");
    return 6;
  }

  VkDescriptorSetLayoutBinding dsl_binding = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL};
  VkDescriptorSetLayoutCreateInfo dsl_ci = {0, NULL, 0, 1, &dsl_binding};
  VkDescriptorSetLayout dsl = NULL;
  if (vkCreateDescriptorSetLayout(dev, &dsl_ci, NULL, &dsl) != VK_SUCCESS || !dsl) {
    fprintf(stderr, "vkCreateDescriptorSetLayout failed\n");
    return 7;
  }

  VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1};
  VkDescriptorPoolCreateInfo dp_ci = {0, NULL, 0, 1, 1, &pool_size};
  VkDescriptorPool dpool = NULL;
  if (vkCreateDescriptorPool(dev, &dp_ci, NULL, &dpool) != VK_SUCCESS || !dpool) {
    fprintf(stderr, "vkCreateDescriptorPool failed\n");
    return 8;
  }

  VkDescriptorSetAllocateInfo ds_ai = {0, NULL, dpool, 1, &dsl};
  VkDescriptorSet dset = NULL;
  if (vkAllocateDescriptorSets(dev, &ds_ai, &dset) != VK_SUCCESS || !dset) {
    fprintf(stderr, "vkAllocateDescriptorSets failed\n");
    return 9;
  }

  VkDescriptorBufferInfo dbi = {ubo, 0, 64};
  VkWriteDescriptorSet wds = {0, NULL, dset, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, NULL, &dbi, NULL};
  vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);

  VkShaderModule vs_mod = NULL, fs_mod = NULL;
  VkShaderModuleCreateInfo vs_ci = {0, NULL, 0, sizeof(k_cube_vs_spirv), k_cube_vs_spirv};
  VkShaderModuleCreateInfo fs_ci = {0, NULL, 0, sizeof(k_cube_fs_spirv), k_cube_fs_spirv};
  if (vkCreateShaderModule(dev, &vs_ci, NULL, &vs_mod) != VK_SUCCESS ||
      vkCreateShaderModule(dev, &fs_ci, NULL, &fs_mod) != VK_SUCCESS) {
    fprintf(stderr, "vkCreateShaderModule failed\n");
    return 10;
  }

  VkPipelineLayoutCreateInfo plci = {0, NULL, 0, 1, &dsl, 0, NULL};
  VkPipelineLayout playout = NULL;
  if (vkCreatePipelineLayout(dev, &plci, NULL, &playout) != VK_SUCCESS || !playout) {
    fprintf(stderr, "vkCreatePipelineLayout failed\n");
    return 11;
  }

  VkPipelineShaderStageCreateInfo stages[2] = {
      {0, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs_mod, "main", NULL},
      {0, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs_mod, "main", NULL},
  };
  VkVertexInputBindingDescription vib = {0, sizeof(Vertex), 0};
  VkVertexInputAttributeDescription via[2] = {
      {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0},
      {1, 0, VK_FORMAT_R32G32B32_SFLOAT, 12},
  };
  VkPipelineVertexInputStateCreateInfo vi = {0, NULL, 0, 1, &vib, 2, via};
  VkPipelineRasterizationStateCreateInfo rs = {
      0, NULL, 0, VK_FALSE, VK_FALSE, 0, VK_CULL_MODE_NONE, 0, VK_FALSE, 0.0f, 0.0f, 0.0f, 1.0f};
  VkPipelineDepthStencilStateCreateInfo ds = {
      .depthTestEnable = VK_TRUE,
      .depthWriteEnable = VK_TRUE,
      .depthCompareOp = 1,
  };
  VkGraphicsPipelineCreateInfo gpci = {
      .stageCount = 2,
      .pStages = stages,
      .pVertexInputState = &vi,
      .pRasterizationState = &rs,
      .pDepthStencilState = &ds,
      .layout = playout,
  };
  VkPipeline gfx_pipe = NULL;
  if (vkCreateGraphicsPipelines(dev, NULL, 1, &gpci, NULL, &gfx_pipe) != VK_SUCCESS || !gfx_pipe) {
    fprintf(stderr, "vkCreateGraphicsPipelines failed\n");
    return 12;
  }

  VkCommandPoolCreateInfo cp_info = {0, NULL, 0, 0};
  VkCommandPool pool = NULL;
  if (vkCreateCommandPool(dev, &cp_info, NULL, &pool) != VK_SUCCESS || !pool) {
    fprintf(stderr, "vkCreateCommandPool failed\n");
    return 13;
  }
  VkCommandBufferAllocateInfo cb_alloc = {0, NULL, pool, 0, 1};
  VkCommandBuffer cmd = NULL;
  if (vkAllocateCommandBuffers(dev, &cb_alloc, &cmd) != VK_SUCCESS || !cmd) {
    fprintf(stderr, "vkAllocateCommandBuffers failed\n");
    return 14;
  }

  const int frames = 3;
  for (int f = 0; f < frames; ++f) {
    float mvp[16];
    build_mvp(mvp, 0.55f + 0.55f * (float)f, 0.42f + 0.25f * (float)f);
    void* ubo_ptr = NULL;
    if (vkMapMemory(dev, ubo_mem, 0, 64, 0, &ubo_ptr) != VK_SUCCESS || !ubo_ptr) {
      fprintf(stderr, "vkMapMemory(UBO) failed\n");
      return 15;
    }
    memcpy(ubo_ptr, mvp, sizeof(mvp));
    VkMappedMemoryRange rng = {0, NULL, ubo_mem, 0, 64};
    if (vkFlushMappedMemoryRanges(dev, 1, &rng) != VK_SUCCESS) {
      fprintf(stderr, "vkFlushMappedMemoryRanges(UBO) failed\n");
      return 16;
    }
    vkUnmapMemory(dev, ubo_mem);

    uint32_t img_idx = 0;
    if (vkAcquireNextImageKHR(dev, swapchain, ~0ULL, NULL, NULL, &img_idx) != VK_SUCCESS) {
      fprintf(stderr, "vkAcquireNextImageKHR failed\n");
      return 17;
    }

    VkCommandBufferBeginInfo cbbi = {0, NULL, 0, NULL};
    if (vkBeginCommandBuffer(cmd, &cbbi) != VK_SUCCESS) {
      fprintf(stderr, "vkBeginCommandBuffer failed\n");
      return 18;
    }

    VkClearValue clear_val = {{{0.08f, 0.12f, 0.22f, 1.0f}}};
    VkRenderPassBeginInfo rpbi = {0, NULL, NULL, NULL, {{0, 0}, {256, 256}}, 1, &clear_val};
    vkCmdBeginRenderPass(cmd, &rpbi, 0);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gfx_pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, 1, &dset, 0, NULL);
    VkDeviceSize voff = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &vbo, &voff);
    vkCmdBindIndexBuffer(cmd, ibo, 0, VK_INDEX_TYPE_UINT16);
    vkCmdDrawIndexed(cmd, 36, 1, 0, 0, 0);
    vkCmdEndRenderPass(cmd);

    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
      fprintf(stderr, "vkEndCommandBuffer failed\n");
      return 19;
    }

    VkSubmitInfo submit_info = {0, NULL, 0, NULL, NULL, 1, &cmd, 0, NULL};
    if (vkQueueSubmit(queue, 1, &submit_info, NULL) != VK_SUCCESS) {
      fprintf(stderr, "vkQueueSubmit failed\n");
      return 20;
    }

    VkResult present_res = VK_SUCCESS;
    VkPresentInfoKHR pi = {0, NULL, 0, NULL, 1, &swapchain, &img_idx, &present_res};
    if (vkQueuePresentKHR(queue, &pi) != VK_SUCCESS || present_res != VK_SUCCESS) {
      fprintf(stderr, "vkQueuePresentKHR failed\n");
      return 21;
    }
  }

  if (vkDeviceWaitIdle(dev) != VK_SUCCESS) {
    fprintf(stderr, "vkDeviceWaitIdle failed\n");
    return 22;
  }

  vkDestroyShaderModule(dev, vs_mod, NULL);
  vkDestroyShaderModule(dev, fs_mod, NULL);
  vkDestroyDescriptorPool(dev, dpool, NULL);
  vkDestroyDescriptorSetLayout(dev, dsl, NULL);
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(inst, NULL);

  printf("VULKAN_3D_CUBE_OK frames=%d\n", frames);
  return 0;
}
