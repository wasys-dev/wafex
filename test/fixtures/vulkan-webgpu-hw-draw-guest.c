// SPDX-License-Identifier: MIT
//
// Phase 3 Vulkan -> WebGPU hardware draw + compute smoke guest.
// Embedded SPIR-V arrays generated with:
//   /usr/bin/glslangValidator -V <shader.{vert,frag,comp}> -o <shader>.spv
// from #version 450 GLSL sources:
//   - VS: centered RGB gradient triangle using gl_VertexIndex
//   - FS: interpolated vColor -> fragColor
//   - CS: minimal compute shader (local_size = 1x1x1)

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int32_t VkResult;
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

#define VK_SUCCESS 0
#define VK_WHOLE_SIZE (~0ULL)
#define VK_MAKE_API_VERSION(variant, major, minor, patch) \
  ((((uint32_t)(variant)) << 29) | (((uint32_t)(major)) << 22) | \
   (((uint32_t)(minor)) << 12) | ((uint32_t)(patch)))

#define VK_FORMAT_B8G8R8A8_UNORM 44u
#define VK_BUFFER_USAGE_VERTEX_BUFFER_BIT 0x00000080u
#define VK_BUFFER_USAGE_STORAGE_BUFFER_BIT 0x00000020u
#define VK_SHADER_STAGE_VERTEX_BIT 0x00000001u
#define VK_SHADER_STAGE_FRAGMENT_BIT 0x00000010u
#define VK_SHADER_STAGE_COMPUTE_BIT 0x00000020u
#define VK_PIPELINE_BIND_POINT_GRAPHICS 0u
#define VK_PIPELINE_BIND_POINT_COMPUTE 1u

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

typedef struct VkPipelineLayoutCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  uint32_t setLayoutCount;
  const void* pSetLayouts;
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

typedef struct VkGraphicsPipelineCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  uint32_t stageCount;
  const VkPipelineShaderStageCreateInfo* pStages;
  const void* pVertexInputState;
  const void* pInputAssemblyState;
  const void* pTessellationState;
  const void* pViewportState;
  const void* pRasterizationState;
  const void* pMultisampleState;
  const void* pDepthStencilState;
  const void* pColorBlendState;
  const void* pDynamicState;
  VkPipelineLayout layout;
  VkRenderPass renderPass;
  uint32_t subpass;
  VkPipeline basePipelineHandle;
  int32_t basePipelineIndex;
} VkGraphicsPipelineCreateInfo;

typedef struct VkComputePipelineCreateInfo {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  VkPipelineShaderStageCreateInfo stage;
  VkPipelineLayout layout;
  VkPipeline basePipelineHandle;
  int32_t basePipelineIndex;
} VkComputePipelineCreateInfo;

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
VkResult vkCreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo* pCreateInfo, const void* pAllocator, VkPipelineLayout* pPipelineLayout);
VkResult vkCreateGraphicsPipelines(VkDevice device, void* pipelineCache, uint32_t createInfoCount, const VkGraphicsPipelineCreateInfo* pCreateInfos, const void* pAllocator, VkPipeline* pPipelines);
VkResult vkCreateComputePipelines(VkDevice device, void* pipelineCache, uint32_t createInfoCount, const VkComputePipelineCreateInfo* pCreateInfos, const void* pAllocator, VkPipeline* pPipelines);
VkResult vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo* pCreateInfo, const void* pAllocator, VkCommandPool* pCommandPool);
VkResult vkAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* pAllocateInfo, VkCommandBuffer* pCommandBuffers);
VkResult vkBeginCommandBuffer(VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo* pBeginInfo);
void vkCmdBindPipeline(VkCommandBuffer commandBuffer, uint32_t pipelineBindPoint, VkPipeline pipeline);
void vkCmdBeginRenderPass(VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin, uint32_t contents);
void vkCmdDraw(VkCommandBuffer commandBuffer, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance);
void vkCmdDispatch(VkCommandBuffer commandBuffer, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ);
void vkCmdEndRenderPass(VkCommandBuffer commandBuffer);
VkResult vkEndCommandBuffer(VkCommandBuffer commandBuffer);
VkResult vkQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence);
VkResult vkDeviceWaitIdle(VkDevice device);

static const uint32_t k_vs_spirv[358] = {
  0x07230203u, 0x00010000u, 0x0008000bu, 0x00000036u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
  0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
  0x0008000fu, 0x00000000u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000du, 0x0000001bu, 0x0000002au,
  0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00060005u,
  0x0000000bu, 0x505f6c67u, 0x65567265u, 0x78657472u, 0x00000000u, 0x00060006u, 0x0000000bu, 0x00000000u,
  0x505f6c67u, 0x7469736fu, 0x006e6f69u, 0x00070006u, 0x0000000bu, 0x00000001u, 0x505f6c67u, 0x746e696fu,
  0x657a6953u, 0x00000000u, 0x00070006u, 0x0000000bu, 0x00000002u, 0x435f6c67u, 0x4470696cu, 0x61747369u,
  0x0065636eu, 0x00070006u, 0x0000000bu, 0x00000003u, 0x435f6c67u, 0x446c6c75u, 0x61747369u, 0x0065636eu,
  0x00030005u, 0x0000000du, 0x00000000u, 0x00060005u, 0x0000001bu, 0x565f6c67u, 0x65747265u, 0x646e4978u,
  0x00007865u, 0x00050005u, 0x0000001eu, 0x65646e69u, 0x6c626178u, 0x00000065u, 0x00040005u, 0x0000002au,
  0x6c6f4376u, 0x0000726fu, 0x00050005u, 0x00000032u, 0x65646e69u, 0x6c626178u, 0x00000065u, 0x00030047u,
  0x0000000bu, 0x00000002u, 0x00050048u, 0x0000000bu, 0x00000000u, 0x0000000bu, 0x00000000u, 0x00050048u,
  0x0000000bu, 0x00000001u, 0x0000000bu, 0x00000001u, 0x00050048u, 0x0000000bu, 0x00000002u, 0x0000000bu,
  0x00000003u, 0x00050048u, 0x0000000bu, 0x00000003u, 0x0000000bu, 0x00000004u, 0x00040047u, 0x0000001bu,
  0x0000000bu, 0x0000002au, 0x00040047u, 0x0000002au, 0x0000001eu, 0x00000000u, 0x00020013u, 0x00000002u,
  0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u,
  0x00000006u, 0x00000004u, 0x00040015u, 0x00000008u, 0x00000020u, 0x00000000u, 0x0004002bu, 0x00000008u,
  0x00000009u, 0x00000001u, 0x0004001cu, 0x0000000au, 0x00000006u, 0x00000009u, 0x0006001eu, 0x0000000bu,
  0x00000007u, 0x00000006u, 0x0000000au, 0x0000000au, 0x00040020u, 0x0000000cu, 0x00000003u, 0x0000000bu,
  0x0004003bu, 0x0000000cu, 0x0000000du, 0x00000003u, 0x00040015u, 0x0000000eu, 0x00000020u, 0x00000001u,
  0x0004002bu, 0x0000000eu, 0x0000000fu, 0x00000000u, 0x00040017u, 0x00000010u, 0x00000006u, 0x00000002u,
  0x0004002bu, 0x00000008u, 0x00000011u, 0x00000003u, 0x0004001cu, 0x00000012u, 0x00000010u, 0x00000011u,
  0x0004002bu, 0x00000006u, 0x00000013u, 0x00000000u, 0x0004002bu, 0x00000006u, 0x00000014u, 0x3f19999au,
  0x0005002cu, 0x00000010u, 0x00000015u, 0x00000013u, 0x00000014u, 0x0004002bu, 0x00000006u, 0x00000016u,
  0xbf19999au, 0x0005002cu, 0x00000010u, 0x00000017u, 0x00000016u, 0x00000016u, 0x0005002cu, 0x00000010u,
  0x00000018u, 0x00000014u, 0x00000016u, 0x0006002cu, 0x00000012u, 0x00000019u, 0x00000015u, 0x00000017u,
  0x00000018u, 0x00040020u, 0x0000001au, 0x00000001u, 0x0000000eu, 0x0004003bu, 0x0000001au, 0x0000001bu,
  0x00000001u, 0x00040020u, 0x0000001du, 0x00000007u, 0x00000012u, 0x00040020u, 0x0000001fu, 0x00000007u,
  0x00000010u, 0x0004002bu, 0x00000006u, 0x00000022u, 0x3f800000u, 0x00040020u, 0x00000026u, 0x00000003u,
  0x00000007u, 0x00040017u, 0x00000028u, 0x00000006u, 0x00000003u, 0x00040020u, 0x00000029u, 0x00000003u,
  0x00000028u, 0x0004003bu, 0x00000029u, 0x0000002au, 0x00000003u, 0x0004001cu, 0x0000002bu, 0x00000028u,
  0x00000011u, 0x0006002cu, 0x00000028u, 0x0000002cu, 0x00000022u, 0x00000013u, 0x00000013u, 0x0006002cu,
  0x00000028u, 0x0000002du, 0x00000013u, 0x00000022u, 0x00000013u, 0x0006002cu, 0x00000028u, 0x0000002eu,
  0x00000013u, 0x00000013u, 0x00000022u, 0x0006002cu, 0x0000002bu, 0x0000002fu, 0x0000002cu, 0x0000002du,
  0x0000002eu, 0x00040020u, 0x00000031u, 0x00000007u, 0x0000002bu, 0x00040020u, 0x00000033u, 0x00000007u,
  0x00000028u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u,
  0x0004003bu, 0x0000001du, 0x0000001eu, 0x00000007u, 0x0004003bu, 0x00000031u, 0x00000032u, 0x00000007u,
  0x0004003du, 0x0000000eu, 0x0000001cu, 0x0000001bu, 0x0003003eu, 0x0000001eu, 0x00000019u, 0x00050041u,
  0x0000001fu, 0x00000020u, 0x0000001eu, 0x0000001cu, 0x0004003du, 0x00000010u, 0x00000021u, 0x00000020u,
  0x00050051u, 0x00000006u, 0x00000023u, 0x00000021u, 0x00000000u, 0x00050051u, 0x00000006u, 0x00000024u,
  0x00000021u, 0x00000001u, 0x00070050u, 0x00000007u, 0x00000025u, 0x00000023u, 0x00000024u, 0x00000013u,
  0x00000022u, 0x00050041u, 0x00000026u, 0x00000027u, 0x0000000du, 0x0000000fu, 0x0003003eu, 0x00000027u,
  0x00000025u, 0x0004003du, 0x0000000eu, 0x00000030u, 0x0000001bu, 0x0003003eu, 0x00000032u, 0x0000002fu,
  0x00050041u, 0x00000033u, 0x00000034u, 0x00000032u, 0x00000030u, 0x0004003du, 0x00000028u, 0x00000035u,
  0x00000034u, 0x0003003eu, 0x0000002au, 0x00000035u, 0x000100fdu, 0x00010038u,
};

static const uint32_t k_fs_spirv[124] = {
  0x07230203u, 0x00010000u, 0x0008000bu, 0x00000013u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
  0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
  0x0007000fu, 0x00000004u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00000009u, 0x0000000cu, 0x00030010u,
  0x00000004u, 0x00000007u, 0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u, 0x6e69616du,
  0x00000000u, 0x00050005u, 0x00000009u, 0x67617266u, 0x6f6c6f43u, 0x00000072u, 0x00040005u, 0x0000000cu,
  0x6c6f4376u, 0x0000726fu, 0x00040047u, 0x00000009u, 0x0000001eu, 0x00000000u, 0x00040047u, 0x0000000cu,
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

static const uint32_t k_cs_spirv[70] = {
  0x07230203u, 0x00010000u, 0x0008000bu, 0x0000000au, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
  0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
  0x0005000fu, 0x00000005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00060010u, 0x00000004u, 0x00000011u,
  0x00000001u, 0x00000001u, 0x00000001u, 0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u,
  0x6e69616du, 0x00000000u, 0x00040047u, 0x00000009u, 0x0000000bu, 0x00000019u, 0x00020013u, 0x00000002u,
  0x00030021u, 0x00000003u, 0x00000002u, 0x00040015u, 0x00000006u, 0x00000020u, 0x00000000u, 0x00040017u,
  0x00000007u, 0x00000006u, 0x00000003u, 0x0004002bu, 0x00000006u, 0x00000008u, 0x00000001u, 0x0006002cu,
  0x00000007u, 0x00000009u, 0x00000008u, 0x00000008u, 0x00000008u, 0x00050036u, 0x00000002u, 0x00000004u,
  0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u, 0x000100fdu, 0x00010038u,
};

int main(void) {
  VkApplicationInfo app = {0, NULL, "vk-webgpu-hw-draw", 1, "fex", 1,
                           VK_MAKE_API_VERSION(0, 1, 2, 0)};
  VkInstanceCreateInfo ici = {0, NULL, 0, &app, 0, NULL, 0, NULL};
  VkInstance inst = NULL;
  if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS || !inst) {
    fprintf(stderr, "vkCreateInstance failed\n");
    return 1;
  }

  uint32_t phys_count = 0;
  if (vkEnumeratePhysicalDevices(inst, &phys_count, NULL) != VK_SUCCESS || phys_count == 0) {
    fprintf(stderr, "vkEnumeratePhysicalDevices(count) failed\n");
    return 2;
  }
  VkPhysicalDevice phys = NULL;
  phys_count = 1;
  if (vkEnumeratePhysicalDevices(inst, &phys_count, &phys) != VK_SUCCESS || !phys) {
    fprintf(stderr, "vkEnumeratePhysicalDevices failed\n");
    return 3;
  }

  float qprio = 1.0f;
  VkDeviceQueueCreateInfo qci = {0, NULL, 0, 0, 1, &qprio};
  VkDeviceCreateInfo dci = {0, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
  VkDevice dev = NULL;
  if (vkCreateDevice(phys, &dci, NULL, &dev) != VK_SUCCESS || !dev) {
    fprintf(stderr, "vkCreateDevice failed\n");
    return 4;
  }

  VkQueue queue = NULL;
  vkGetDeviceQueue(dev, 0, 0, &queue);
  if (!queue) {
    fprintf(stderr, "vkGetDeviceQueue failed\n");
    return 5;
  }

  VkSwapchainCreateInfoKHR sci = {
      0, NULL, 0, NULL, 2, VK_FORMAT_B8G8R8A8_UNORM, 0, {128, 128}, 1, 0};
  VkSwapchainKHR swapchain = NULL;
  if (vkCreateSwapchainKHR(dev, &sci, NULL, &swapchain) != VK_SUCCESS || !swapchain) {
    fprintf(stderr, "vkCreateSwapchainKHR failed\n");
    return 6;
  }

  // Exercise guest shadow vkMapMemory + vkFlushMappedMemoryRanges + vkUnmapMemory
  VkBufferCreateInfo bci = {
      0, NULL, 0, 64, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0};
  VkBuffer staging_buf = NULL;
  if (vkCreateBuffer(dev, &bci, NULL, &staging_buf) != VK_SUCCESS || !staging_buf) {
    fprintf(stderr, "vkCreateBuffer failed\n");
    return 7;
  }
  VkMemoryAllocateInfo mai = {0, NULL, 64, 1};
  VkDeviceMemory mem = NULL;
  if (vkAllocateMemory(dev, &mai, NULL, &mem) != VK_SUCCESS || !mem) {
    fprintf(stderr, "vkAllocateMemory failed\n");
    return 8;
  }
  if (vkBindBufferMemory(dev, staging_buf, mem, 0) != VK_SUCCESS) {
    fprintf(stderr, "vkBindBufferMemory failed\n");
    return 9;
  }
  void* mapped = NULL;
  if (vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS || !mapped) {
    fprintf(stderr, "vkMapMemory failed\n");
    return 10;
  }
  const uint32_t tag[4] = {0x46455831u, 0x57475055u, 128u, 128u};
  memcpy(mapped, tag, sizeof(tag));
  VkMappedMemoryRange range = {0, NULL, mem, 0, sizeof(tag)};
  if (vkFlushMappedMemoryRanges(dev, 1, &range) != VK_SUCCESS) {
    fprintf(stderr, "vkFlushMappedMemoryRanges failed\n");
    return 11;
  }
  vkUnmapMemory(dev, mem);

  VkShaderModule vs_mod = NULL, fs_mod = NULL, cs_mod = NULL;
  VkShaderModuleCreateInfo vs_ci = {0, NULL, 0, sizeof(k_vs_spirv), k_vs_spirv};
  VkShaderModuleCreateInfo fs_ci = {0, NULL, 0, sizeof(k_fs_spirv), k_fs_spirv};
  VkShaderModuleCreateInfo cs_ci = {0, NULL, 0, sizeof(k_cs_spirv), k_cs_spirv};
  if (vkCreateShaderModule(dev, &vs_ci, NULL, &vs_mod) != VK_SUCCESS ||
      vkCreateShaderModule(dev, &fs_ci, NULL, &fs_mod) != VK_SUCCESS ||
      vkCreateShaderModule(dev, &cs_ci, NULL, &cs_mod) != VK_SUCCESS) {
    fprintf(stderr, "vkCreateShaderModule failed\n");
    return 12;
  }

  VkPipelineLayoutCreateInfo plci = {0, NULL, 0, 0, NULL, 0, NULL};
  VkPipelineLayout playout = NULL;
  if (vkCreatePipelineLayout(dev, &plci, NULL, &playout) != VK_SUCCESS || !playout) {
    fprintf(stderr, "vkCreatePipelineLayout failed\n");
    return 13;
  }

  VkPipelineShaderStageCreateInfo stages[2] = {
      {0, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs_mod, "main", NULL},
      {0, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs_mod, "main", NULL},
  };
  VkGraphicsPipelineCreateInfo gpci = {
      .stageCount = 2,
      .pStages = stages,
      .layout = playout,
  };
  VkPipeline gfx_pipe = NULL;
  if (vkCreateGraphicsPipelines(dev, NULL, 1, &gpci, NULL, &gfx_pipe) != VK_SUCCESS || !gfx_pipe) {
    fprintf(stderr, "vkCreateGraphicsPipelines failed\n");
    return 14;
  }

  VkComputePipelineCreateInfo cpci = {
      .stage = {0, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, cs_mod, "main", NULL},
      .layout = playout,
  };
  VkPipeline cmp_pipe = NULL;
  if (vkCreateComputePipelines(dev, NULL, 1, &cpci, NULL, &cmp_pipe) != VK_SUCCESS || !cmp_pipe) {
    fprintf(stderr, "vkCreateComputePipelines failed\n");
    return 15;
  }

  VkCommandPoolCreateInfo cp_info = {0, NULL, 0, 0};
  VkCommandPool pool = NULL;
  if (vkCreateCommandPool(dev, &cp_info, NULL, &pool) != VK_SUCCESS || !pool) {
    fprintf(stderr, "vkCreateCommandPool failed\n");
    return 16;
  }

  VkCommandBufferAllocateInfo cb_alloc = {0, NULL, pool, 0, 1};
  VkCommandBuffer cmd = NULL;
  if (vkAllocateCommandBuffers(dev, &cb_alloc, &cmd) != VK_SUCCESS || !cmd) {
    fprintf(stderr, "vkAllocateCommandBuffers failed\n");
    return 17;
  }

  const int frames = 2;
  for (int f = 0; f < frames; ++f) {
    uint32_t img_idx = 0;
    if (vkAcquireNextImageKHR(dev, swapchain, ~0ULL, NULL, NULL, &img_idx) != VK_SUCCESS) {
      fprintf(stderr, "vkAcquireNextImageKHR failed\n");
      return 18;
    }

    VkCommandBufferBeginInfo cbbi = {0, NULL, 0, NULL};
    if (vkBeginCommandBuffer(cmd, &cbbi) != VK_SUCCESS) {
      fprintf(stderr, "vkBeginCommandBuffer failed\n");
      return 19;
    }

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cmp_pipe);
    vkCmdDispatch(cmd, 1, 1, 1);

    VkClearValue clear_val = {{{0.05f, 0.10f, 0.25f, 1.0f}}};
    VkRenderPassBeginInfo rpbi = {0, NULL, NULL, NULL, {{0, 0}, {128, 128}}, 1, &clear_val};
    vkCmdBeginRenderPass(cmd, &rpbi, 0);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gfx_pipe);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);

    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
      fprintf(stderr, "vkEndCommandBuffer failed\n");
      return 20;
    }

    VkSubmitInfo submit_info = {0, NULL, 0, NULL, NULL, 1, &cmd, 0, NULL};
    if (vkQueueSubmit(queue, 1, &submit_info, NULL) != VK_SUCCESS) {
      fprintf(stderr, "vkQueueSubmit failed\n");
      return 21;
    }

    VkResult present_res = VK_SUCCESS;
    VkPresentInfoKHR pi = {0, NULL, 0, NULL, 1, &swapchain, &img_idx, &present_res};
    if (vkQueuePresentKHR(queue, &pi) != VK_SUCCESS || present_res != VK_SUCCESS) {
      fprintf(stderr, "vkQueuePresentKHR failed\n");
      return 22;
    }
  }

  if (vkDeviceWaitIdle(dev) != VK_SUCCESS) {
    fprintf(stderr, "vkDeviceWaitIdle failed\n");
    return 23;
  }

  vkDestroyShaderModule(dev, vs_mod, NULL);
  vkDestroyShaderModule(dev, fs_mod, NULL);
  vkDestroyShaderModule(dev, cs_mod, NULL);
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(inst, NULL);

  printf("VULKAN_WEBGPU_HW_DRAW_OK frames=%d\n", frames);
  return 0;
}
