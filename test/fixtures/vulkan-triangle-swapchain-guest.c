/* SPDX-License-Identifier: MIT */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef uint32_t VkBool32;
typedef uint32_t VkFlags;
typedef int32_t VkResult;
typedef struct VkInstance_T *VkInstance;
typedef struct VkPhysicalDevice_T *VkPhysicalDevice;
typedef struct VkDevice_T *VkDevice;
typedef struct VkQueue_T *VkQueue;
typedef struct VkCommandPool_T *VkCommandPool;
typedef struct VkCommandBuffer_T *VkCommandBuffer;
typedef struct VkFence_T *VkFence;
typedef struct VkSemaphore_T *VkSemaphore;
typedef uint64_t VkSurfaceKHR;
typedef uint64_t VkSwapchainKHR;
typedef uint64_t VkImage;
typedef uint64_t VkImageView;
typedef uint64_t VkRenderPass;
typedef uint64_t VkFramebuffer;
typedef uint64_t VkShaderModule;
typedef uint64_t VkPipelineLayout;
typedef uint64_t VkPipeline;
typedef uint64_t VkPipelineCache;

enum {
  VK_SUCCESS = 0,
  VK_FALSE = 0,
  VK_TRUE = 1,
  VK_SUBPASS_CONTENTS_INLINE = 0,
  VK_FORMAT_B8G8R8A8_UNORM = 44,
  VK_IMAGE_LAYOUT_UNDEFINED = 0,
  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL = 2,
  VK_IMAGE_LAYOUT_PRESENT_SRC_KHR = 1000001002,
  VK_ATTACHMENT_LOAD_OP_CLEAR = 1,
  VK_ATTACHMENT_STORE_OP_STORE = 0,
  VK_ATTACHMENT_LOAD_OP_DONT_CARE = 2,
  VK_ATTACHMENT_STORE_OP_DONT_CARE = 1,
  VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT = 0x10,
  VK_IMAGE_VIEW_TYPE_2D = 1,
  VK_IMAGE_ASPECT_COLOR_BIT = 0x1,
  VK_SHARING_MODE_EXCLUSIVE = 0,
  VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR = 0x1,
  VK_PRESENT_MODE_FIFO_KHR = 2,
  VK_PIPELINE_BIND_POINT_GRAPHICS = 0,
  VK_SHADER_STAGE_VERTEX_BIT = 0x1,
  VK_SHADER_STAGE_FRAGMENT_BIT = 0x10,
  VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST = 3,
  VK_POLYGON_MODE_FILL = 0,
  VK_CULL_MODE_NONE = 0,
  VK_FRONT_FACE_COUNTER_CLOCKWISE = 0,
  VK_SAMPLE_COUNT_1_BIT = 0x1,
  VK_DYNAMIC_STATE_VIEWPORT = 0,
  VK_DYNAMIC_STATE_SCISSOR = 1,
  VK_COMMAND_BUFFER_LEVEL_PRIMARY = 0,
  VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT = 0x1,
  VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT = 0x2,
  VK_STRUCTURE_TYPE_APPLICATION_INFO = 0,
  VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1,
  VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO = 2,
  VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO = 3,
  VK_STRUCTURE_TYPE_SUBMIT_INFO = 4,
  VK_STRUCTURE_TYPE_FENCE_CREATE_INFO = 8,
  VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO = 15,
  VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO = 16,
  VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO = 18,
  VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO = 19,
  VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO = 20,
  VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO = 22,
  VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO = 23,
  VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO = 24,
  VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO = 26,
  VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO = 27,
  VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO = 28,
  VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO = 30,
  VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO = 37,
  VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO = 38,
  VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO = 39,
  VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO = 40,
  VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO = 42,
  VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO = 43,
  VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR = 1000001000,
  VK_STRUCTURE_TYPE_PRESENT_INFO_KHR = 1000001001,
  VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR = 1000004000,
};

typedef struct { uint32_t sType; const void *pNext; const char *pApplicationName; uint32_t applicationVersion; const char *pEngineName; uint32_t engineVersion; uint32_t apiVersion; } VkApplicationInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; const VkApplicationInfo *pApplicationInfo; uint32_t enabledLayerCount; const char *const *ppEnabledLayerNames; uint32_t enabledExtensionCount; const char *const *ppEnabledExtensionNames; } VkInstanceCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t queueFamilyIndex; uint32_t queueCount; const float *pQueuePriorities; } VkDeviceQueueCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t queueCreateInfoCount; const VkDeviceQueueCreateInfo *pQueueCreateInfos; uint32_t enabledLayerCount; const char *const *ppEnabledLayerNames; uint32_t enabledExtensionCount; const char *const *ppEnabledExtensionNames; const void *pEnabledFeatures; } VkDeviceCreateInfo;
typedef struct { VkFlags queueFlags; uint32_t queueCount; uint32_t timestampValidBits; uint32_t minImageTransferGranularity[3]; } VkQueueFamilyProperties;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; void *dpy; uint64_t window; } VkXlibSurfaceCreateInfoKHR;
typedef struct { uint32_t width, height; } VkExtent2D;
typedef struct { int32_t x, y; } VkOffset2D;
typedef struct { VkOffset2D offset; VkExtent2D extent; } VkRect2D;
typedef struct { float x, y, width, height, minDepth, maxDepth; } VkViewport;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; VkSurfaceKHR surface; uint32_t minImageCount; uint32_t imageFormat; uint32_t imageColorSpace; VkExtent2D imageExtent; uint32_t imageArrayLayers; VkFlags imageUsage; uint32_t imageSharingMode; uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices; uint32_t preTransform; uint32_t compositeAlpha; uint32_t presentMode; VkBool32 clipped; VkSwapchainKHR oldSwapchain; } VkSwapchainCreateInfoKHR;
typedef struct { uint32_t aspectMask; uint32_t baseMipLevel, levelCount, baseArrayLayer, layerCount; } VkImageSubresourceRange;
typedef struct { uint32_t r, g, b, a; } VkComponentMapping;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; VkImage image; uint32_t viewType; uint32_t format; VkComponentMapping components; VkImageSubresourceRange subresourceRange; } VkImageViewCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; size_t codeSize; const uint32_t *pCode; } VkShaderModuleCreateInfo;
typedef struct { VkFlags flags; uint32_t format; uint32_t samples; uint32_t loadOp, storeOp, stencilLoadOp, stencilStoreOp; uint32_t initialLayout, finalLayout; } VkAttachmentDescription;
typedef struct { uint32_t attachment; uint32_t layout; } VkAttachmentReference;
typedef struct { VkFlags flags; uint32_t pipelineBindPoint; uint32_t inputAttachmentCount; const VkAttachmentReference *pInputAttachments; uint32_t colorAttachmentCount; const VkAttachmentReference *pColorAttachments; const VkAttachmentReference *pResolveAttachments; const VkAttachmentReference *pDepthStencilAttachment; uint32_t preserveAttachmentCount; const uint32_t *pPreserveAttachments; } VkSubpassDescription;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t attachmentCount; const VkAttachmentDescription *pAttachments; uint32_t subpassCount; const VkSubpassDescription *pSubpasses; uint32_t dependencyCount; const void *pDependencies; } VkRenderPassCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; VkRenderPass renderPass; uint32_t attachmentCount; const VkImageView *pAttachments; uint32_t width, height, layers; } VkFramebufferCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t setLayoutCount; const void *pSetLayouts; uint32_t pushConstantRangeCount; const void *pPushConstantRanges; } VkPipelineLayoutCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t stage; VkShaderModule module; const char *pName; const void *pSpecializationInfo; } VkPipelineShaderStageCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t vertexBindingDescriptionCount; const void *pVertexBindingDescriptions; uint32_t vertexAttributeDescriptionCount; const void *pVertexAttributeDescriptions; } VkPipelineVertexInputStateCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t topology; VkBool32 primitiveRestartEnable; } VkPipelineInputAssemblyStateCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t viewportCount; const VkViewport *pViewports; uint32_t scissorCount; const VkRect2D *pScissors; } VkPipelineViewportStateCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; VkBool32 depthClampEnable, rasterizerDiscardEnable; uint32_t polygonMode, cullMode, frontFace; VkBool32 depthBiasEnable; float depthBiasConstantFactor, depthBiasClamp, depthBiasSlopeFactor, lineWidth; } VkPipelineRasterizationStateCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t rasterizationSamples; VkBool32 sampleShadingEnable; float minSampleShading; const uint32_t *pSampleMask; VkBool32 alphaToCoverageEnable, alphaToOneEnable; } VkPipelineMultisampleStateCreateInfo;
typedef struct { VkBool32 blendEnable; uint32_t srcColorBlendFactor, dstColorBlendFactor, colorBlendOp, srcAlphaBlendFactor, dstAlphaBlendFactor, alphaBlendOp; VkFlags colorWriteMask; } VkPipelineColorBlendAttachmentState;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; VkBool32 logicOpEnable; uint32_t logicOp; uint32_t attachmentCount; const VkPipelineColorBlendAttachmentState *pAttachments; float blendConstants[4]; } VkPipelineColorBlendStateCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t dynamicStateCount; const uint32_t *pDynamicStates; } VkPipelineDynamicStateCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t stageCount; const VkPipelineShaderStageCreateInfo *pStages; const VkPipelineVertexInputStateCreateInfo *pVertexInputState; const VkPipelineInputAssemblyStateCreateInfo *pInputAssemblyState; const void *pTessellationState; const VkPipelineViewportStateCreateInfo *pViewportState; const VkPipelineRasterizationStateCreateInfo *pRasterizationState; const VkPipelineMultisampleStateCreateInfo *pMultisampleState; const void *pDepthStencilState; const VkPipelineColorBlendStateCreateInfo *pColorBlendState; const VkPipelineDynamicStateCreateInfo *pDynamicState; VkPipelineLayout layout; VkRenderPass renderPass; uint32_t subpass; VkPipeline basePipelineHandle; int32_t basePipelineIndex; } VkGraphicsPipelineCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t queueFamilyIndex; } VkCommandPoolCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkCommandPool commandPool; uint32_t level; uint32_t commandBufferCount; } VkCommandBufferAllocateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; const void *pInheritanceInfo; } VkCommandBufferBeginInfo;
typedef union { float float32[4]; int32_t int32[4]; uint32_t uint32[4]; } VkClearColorValue;
typedef union { VkClearColorValue color; struct { float depth; uint32_t stencil; } depthStencil; } VkClearValue;
typedef struct { uint32_t sType; const void *pNext; VkRenderPass renderPass; VkFramebuffer framebuffer; VkRect2D renderArea; uint32_t clearValueCount; const VkClearValue *pClearValues; } VkRenderPassBeginInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; } VkFenceCreateInfo;
typedef struct { uint32_t sType; const void *pNext; uint32_t waitSemaphoreCount; const VkSemaphore *pWaitSemaphores; const VkFlags *pWaitDstStageMask; uint32_t commandBufferCount; const VkCommandBuffer *pCommandBuffers; uint32_t signalSemaphoreCount; const VkSemaphore *pSignalSemaphores; } VkSubmitInfo;
typedef struct { uint32_t sType; const void *pNext; uint32_t waitSemaphoreCount; const VkSemaphore *pWaitSemaphores; uint32_t swapchainCount; const VkSwapchainKHR *pSwapchains; const uint32_t *pImageIndices; VkResult *pResults; } VkPresentInfoKHR;

typedef void *(*PFN_vkVoidFunction)(void);
typedef PFN_vkVoidFunction (*PFN_vkGetInstanceProcAddr)(VkInstance, const char *);

/* Compiled from GLSL 450 via /usr/bin/glslangValidator -V */
static const uint32_t kVertSpv[] = {
  0x07230203u, 0x00010000u, 0x0008000bu, 0x00000036u, 0x00000000u, 0x00020011u,
  0x00000001u, 0x0006000bu, 0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu,
  0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u, 0x0008000fu, 0x00000000u,
  0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000du, 0x0000001bu, 0x0000002au,
  0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u, 0x6e69616du,
  0x00000000u, 0x00060005u, 0x0000000bu, 0x505f6c67u, 0x65567265u, 0x78657472u,
  0x00000000u, 0x00060006u, 0x0000000bu, 0x00000000u, 0x505f6c67u, 0x7469736fu,
  0x006e6f69u, 0x00070006u, 0x0000000bu, 0x00000001u, 0x505f6c67u, 0x746e696fu,
  0x657a6953u, 0x00000000u, 0x00070006u, 0x0000000bu, 0x00000002u, 0x435f6c67u,
  0x4470696cu, 0x61747369u, 0x0065636eu, 0x00070006u, 0x0000000bu, 0x00000003u,
  0x435f6c67u, 0x446c6c75u, 0x61747369u, 0x0065636eu, 0x00030005u, 0x0000000du,
  0x00000000u, 0x00060005u, 0x0000001bu, 0x565f6c67u, 0x65747265u, 0x646e4978u,
  0x00007865u, 0x00050005u, 0x0000001eu, 0x65646e69u, 0x6c626178u, 0x00000065u,
  0x00040005u, 0x0000002au, 0x6c6f4376u, 0x0000726fu, 0x00050005u, 0x00000032u,
  0x65646e69u, 0x6c626178u, 0x00000065u, 0x00030047u, 0x0000000bu, 0x00000002u,
  0x00050048u, 0x0000000bu, 0x00000000u, 0x0000000bu, 0x00000000u, 0x00050048u,
  0x0000000bu, 0x00000001u, 0x0000000bu, 0x00000001u, 0x00050048u, 0x0000000bu,
  0x00000002u, 0x0000000bu, 0x00000003u, 0x00050048u, 0x0000000bu, 0x00000003u,
  0x0000000bu, 0x00000004u, 0x00040047u, 0x0000001bu, 0x0000000bu, 0x0000002au,
  0x00040047u, 0x0000002au, 0x0000001eu, 0x00000000u, 0x00020013u, 0x00000002u,
  0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u,
  0x00040017u, 0x00000007u, 0x00000006u, 0x00000004u, 0x00040015u, 0x00000008u,
  0x00000020u, 0x00000000u, 0x0004002bu, 0x00000008u, 0x00000009u, 0x00000001u,
  0x0004001cu, 0x0000000au, 0x00000006u, 0x00000009u, 0x0006001eu, 0x0000000bu,
  0x00000007u, 0x00000006u, 0x0000000au, 0x0000000au, 0x00040020u, 0x0000000cu,
  0x00000003u, 0x0000000bu, 0x0004003bu, 0x0000000cu, 0x0000000du, 0x00000003u,
  0x00040015u, 0x0000000eu, 0x00000020u, 0x00000001u, 0x0004002bu, 0x0000000eu,
  0x0000000fu, 0x00000000u, 0x00040017u, 0x00000010u, 0x00000006u, 0x00000002u,
  0x0004002bu, 0x00000008u, 0x00000011u, 0x00000003u, 0x0004001cu, 0x00000012u,
  0x00000010u, 0x00000011u, 0x0004002bu, 0x00000006u, 0x00000013u, 0x00000000u,
  0x0004002bu, 0x00000006u, 0x00000014u, 0xbf300000u, 0x0005002cu, 0x00000010u,
  0x00000015u, 0x00000013u, 0x00000014u, 0x0004002bu, 0x00000006u, 0x00000016u,
  0x3f300000u, 0x0005002cu, 0x00000010u, 0x00000017u, 0x00000016u, 0x00000016u,
  0x0005002cu, 0x00000010u, 0x00000018u, 0x00000014u, 0x00000016u, 0x0006002cu,
  0x00000012u, 0x00000019u, 0x00000015u, 0x00000017u, 0x00000018u, 0x00040020u,
  0x0000001au, 0x00000001u, 0x0000000eu, 0x0004003bu, 0x0000001au, 0x0000001bu,
  0x00000001u, 0x00040020u, 0x0000001du, 0x00000007u, 0x00000012u, 0x00040020u,
  0x0000001fu, 0x00000007u, 0x00000010u, 0x0004002bu, 0x00000006u, 0x00000022u,
  0x3f800000u, 0x00040020u, 0x00000026u, 0x00000003u, 0x00000007u, 0x00040017u,
  0x00000028u, 0x00000006u, 0x00000003u, 0x00040020u, 0x00000029u, 0x00000003u,
  0x00000028u, 0x0004003bu, 0x00000029u, 0x0000002au, 0x00000003u, 0x0004001cu,
  0x0000002bu, 0x00000028u, 0x00000011u, 0x0006002cu, 0x00000028u, 0x0000002cu,
  0x00000022u, 0x00000013u, 0x00000013u, 0x0006002cu, 0x00000028u, 0x0000002du,
  0x00000013u, 0x00000022u, 0x00000013u, 0x0006002cu, 0x00000028u, 0x0000002eu,
  0x00000013u, 0x00000013u, 0x00000022u, 0x0006002cu, 0x0000002bu, 0x0000002fu,
  0x0000002cu, 0x0000002du, 0x0000002eu, 0x00040020u, 0x00000031u, 0x00000007u,
  0x0000002bu, 0x00040020u, 0x00000033u, 0x00000007u, 0x00000028u, 0x00050036u,
  0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u,
  0x0004003bu, 0x0000001du, 0x0000001eu, 0x00000007u, 0x0004003bu, 0x00000031u,
  0x00000032u, 0x00000007u, 0x0004003du, 0x0000000eu, 0x0000001cu, 0x0000001bu,
  0x0003003eu, 0x0000001eu, 0x00000019u, 0x00050041u, 0x0000001fu, 0x00000020u,
  0x0000001eu, 0x0000001cu, 0x0004003du, 0x00000010u, 0x00000021u, 0x00000020u,
  0x00050051u, 0x00000006u, 0x00000023u, 0x00000021u, 0x00000000u, 0x00050051u,
  0x00000006u, 0x00000024u, 0x00000021u, 0x00000001u, 0x00070050u, 0x00000007u,
  0x00000025u, 0x00000023u, 0x00000024u, 0x00000013u, 0x00000022u, 0x00050041u,
  0x00000026u, 0x00000027u, 0x0000000du, 0x0000000fu, 0x0003003eu, 0x00000027u,
  0x00000025u, 0x0004003du, 0x0000000eu, 0x00000030u, 0x0000001bu, 0x0003003eu,
  0x00000032u, 0x0000002fu, 0x00050041u, 0x00000033u, 0x00000034u, 0x00000032u,
  0x00000030u, 0x0004003du, 0x00000028u, 0x00000035u, 0x00000034u, 0x0003003eu,
  0x0000002au, 0x00000035u, 0x000100fdu, 0x00010038u,
};

static const uint32_t kFragSpv[] = {
  0x07230203u, 0x00010000u, 0x0008000bu, 0x00000013u, 0x00000000u, 0x00020011u,
  0x00000001u, 0x0006000bu, 0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu,
  0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u, 0x0007000fu, 0x00000004u,
  0x00000004u, 0x6e69616du, 0x00000000u, 0x00000009u, 0x0000000cu, 0x00030010u,
  0x00000004u, 0x00000007u, 0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u,
  0x00000004u, 0x6e69616du, 0x00000000u, 0x00050005u, 0x00000009u, 0x4374756fu,
  0x726f6c6fu, 0x00000000u, 0x00040005u, 0x0000000cu, 0x6c6f4376u, 0x0000726fu,
  0x00040047u, 0x00000009u, 0x0000001eu, 0x00000000u, 0x00040047u, 0x0000000cu,
  0x0000001eu, 0x00000000u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u,
  0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u,
  0x00000006u, 0x00000004u, 0x00040020u, 0x00000008u, 0x00000003u, 0x00000007u,
  0x0004003bu, 0x00000008u, 0x00000009u, 0x00000003u, 0x00040017u, 0x0000000au,
  0x00000006u, 0x00000003u, 0x00040020u, 0x0000000bu, 0x00000001u, 0x0000000au,
  0x0004003bu, 0x0000000bu, 0x0000000cu, 0x00000001u, 0x0004002bu, 0x00000006u,
  0x0000000eu, 0x3f800000u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u,
  0x00000003u, 0x000200f8u, 0x00000005u, 0x0004003du, 0x0000000au, 0x0000000du,
  0x0000000cu, 0x00050051u, 0x00000006u, 0x0000000fu, 0x0000000du, 0x00000000u,
  0x00050051u, 0x00000006u, 0x00000010u, 0x0000000du, 0x00000001u, 0x00050051u,
  0x00000006u, 0x00000011u, 0x0000000du, 0x00000002u, 0x00070050u, 0x00000007u,
  0x00000012u, 0x0000000fu, 0x00000010u, 0x00000011u, 0x0000000eu, 0x0003003eu,
  0x00000009u, 0x00000012u, 0x000100fdu, 0x00010038u,
};

static void die_rc(const char *what, VkResult rc) {
  fprintf(stderr, "VK_TRIANGLE_FAIL %s rc=%d\n", what, rc);
  exit(1);
}

static void *need_proc(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, const char *name) {
  PFN_vkVoidFunction fn = gipa(inst, name);
  if (!fn) {
    fprintf(stderr, "VK_TRIANGLE_MISSING_PROC %s\n", name);
    exit(1);
  }
  return (void *)fn;
}

int main(void) {
  void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
  if (!lib) {
    fprintf(stderr, "dlopen libvulkan.so.1 failed: %s\n", dlerror());
    return 1;
  }
  PFN_vkGetInstanceProcAddr gipa =
      (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
  if (!gipa) {
    fprintf(stderr, "dlsym vkGetInstanceProcAddr failed\n");
    return 1;
  }

  typedef VkResult (*PFN_vkCreateInstance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
  PFN_vkCreateInstance pCreateInstance = (PFN_vkCreateInstance)need_proc(gipa, NULL, "vkCreateInstance");

  const char *inst_exts[] = {"VK_KHR_surface", "VK_KHR_xlib_surface"};
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vk-tri", 1, "fex", 1, (1u << 22)};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 2, inst_exts};
  VkInstance inst = NULL;
  VkResult rc = pCreateInstance(&ici, NULL, &inst);
  if (rc != VK_SUCCESS || !inst) die_rc("vkCreateInstance", rc);
  printf("VK_TRIANGLE_INSTANCE_OK\n");
  fflush(stdout);

  typedef VkResult (*PFN_vkEnumPhys)(VkInstance, uint32_t *, VkPhysicalDevice *);
  typedef void (*PFN_vkGetQFP)(VkPhysicalDevice, uint32_t *, VkQueueFamilyProperties *);
  typedef VkResult (*PFN_vkCreateDevice)(VkPhysicalDevice, const VkDeviceCreateInfo *, const void *, VkDevice *);
  typedef void (*PFN_vkGetDeviceQueue)(VkDevice, uint32_t, uint32_t, VkQueue *);
  typedef VkResult (*PFN_vkCreateXlibSurfaceKHR)(VkInstance, const VkXlibSurfaceCreateInfoKHR *, const void *, VkSurfaceKHR *);
  typedef VkResult (*PFN_vkCreateSwapchainKHR)(VkDevice, const VkSwapchainCreateInfoKHR *, const void *, VkSwapchainKHR *);
  typedef VkResult (*PFN_vkGetSwapchainImagesKHR)(VkDevice, VkSwapchainKHR, uint32_t *, VkImage *);

  PFN_vkEnumPhys pEnumPhys = (PFN_vkEnumPhys)need_proc(gipa, inst, "vkEnumeratePhysicalDevices");
  PFN_vkGetQFP pGetQFP = (PFN_vkGetQFP)need_proc(gipa, inst, "vkGetPhysicalDeviceQueueFamilyProperties");
  PFN_vkCreateDevice pCreateDevice = (PFN_vkCreateDevice)need_proc(gipa, inst, "vkCreateDevice");
  PFN_vkGetDeviceQueue pGetQueue = (PFN_vkGetDeviceQueue)need_proc(gipa, inst, "vkGetDeviceQueue");
  PFN_vkCreateXlibSurfaceKHR pCreateXlibSurf = (PFN_vkCreateXlibSurfaceKHR)need_proc(gipa, inst, "vkCreateXlibSurfaceKHR");
  PFN_vkCreateSwapchainKHR pCreateSwapchain = (PFN_vkCreateSwapchainKHR)need_proc(gipa, inst, "vkCreateSwapchainKHR");
  PFN_vkGetSwapchainImagesKHR pGetScImages = (PFN_vkGetSwapchainImagesKHR)need_proc(gipa, inst, "vkGetSwapchainImagesKHR");

  uint32_t phys_cnt = 1;
  VkPhysicalDevice phys = NULL;
  rc = pEnumPhys(inst, &phys_cnt, &phys);
  if (rc != VK_SUCCESS || phys_cnt == 0 || !phys) die_rc("vkEnumeratePhysicalDevices", rc);

  uint32_t qf_cnt = 1;
  VkQueueFamilyProperties qfp = {0};
  pGetQFP(phys, &qf_cnt, &qfp);

  float prio = 1.0f;
  VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
  const char *dev_exts[] = {"VK_KHR_swapchain"};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 1, dev_exts, NULL};
  VkDevice dev = NULL;
  rc = pCreateDevice(phys, &dci, NULL, &dev);
  if (rc != VK_SUCCESS || !dev) die_rc("vkCreateDevice", rc);

  VkQueue queue = NULL;
  pGetQueue(dev, 0, 0, &queue);

  VkSurfaceKHR surf = 0;
  VkXlibSurfaceCreateInfoKHR xsci = {VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR, NULL, 0, NULL, 1};
  rc = pCreateXlibSurf(inst, &xsci, NULL, &surf);
  if (rc != VK_SUCCESS || !surf) die_rc("vkCreateXlibSurfaceKHR", rc);

  VkSwapchainCreateInfoKHR sci = {
      VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, NULL, 0, surf, 2,
      VK_FORMAT_B8G8R8A8_UNORM, 0, {256, 256}, 1,
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_SHARING_MODE_EXCLUSIVE,
      0, NULL, 1, VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_PRESENT_MODE_FIFO_KHR, VK_TRUE, 0};
  VkSwapchainKHR sc = 0;
  rc = pCreateSwapchain(dev, &sci, NULL, &sc);
  if (rc != VK_SUCCESS || !sc) die_rc("vkCreateSwapchainKHR", rc);

  uint32_t img_cnt = 4;
  VkImage imgs[4] = {0};
  rc = pGetScImages(dev, sc, &img_cnt, imgs);
  if ((rc != VK_SUCCESS && rc != 5 /* VK_INCOMPLETE */) || img_cnt == 0) die_rc("vkGetSwapchainImagesKHR", rc);
  if (img_cnt > 4) img_cnt = 4;
  printf("VK_TRIANGLE_SWAPCHAIN_OK\n");
  fflush(stdout);

  typedef VkResult (*PFN_vkCreateShaderModule)(VkDevice, const VkShaderModuleCreateInfo *, const void *, VkShaderModule *);
  typedef VkResult (*PFN_vkCreateRenderPass)(VkDevice, const VkRenderPassCreateInfo *, const void *, VkRenderPass *);
  typedef VkResult (*PFN_vkCreateImageView)(VkDevice, const VkImageViewCreateInfo *, const void *, VkImageView *);
  typedef VkResult (*PFN_vkCreateFramebuffer)(VkDevice, const VkFramebufferCreateInfo *, const void *, VkFramebuffer *);
  typedef VkResult (*PFN_vkCreatePipelineLayout)(VkDevice, const VkPipelineLayoutCreateInfo *, const void *, VkPipelineLayout *);
  typedef VkResult (*PFN_vkCreateGraphicsPipelines)(VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo *, const void *, VkPipeline *);

  PFN_vkCreateShaderModule pCreateSM = (PFN_vkCreateShaderModule)need_proc(gipa, inst, "vkCreateShaderModule");
  PFN_vkCreateRenderPass pCreateRP = (PFN_vkCreateRenderPass)need_proc(gipa, inst, "vkCreateRenderPass");
  PFN_vkCreateImageView pCreateIV = (PFN_vkCreateImageView)need_proc(gipa, inst, "vkCreateImageView");
  PFN_vkCreateFramebuffer pCreateFB = (PFN_vkCreateFramebuffer)need_proc(gipa, inst, "vkCreateFramebuffer");
  PFN_vkCreatePipelineLayout pCreatePL = (PFN_vkCreatePipelineLayout)need_proc(gipa, inst, "vkCreatePipelineLayout");
  PFN_vkCreateGraphicsPipelines pCreateGP = (PFN_vkCreateGraphicsPipelines)need_proc(gipa, inst, "vkCreateGraphicsPipelines");

  VkShaderModuleCreateInfo vs_ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(kVertSpv), kVertSpv};
  VkShaderModuleCreateInfo fs_ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(kFragSpv), kFragSpv};
  VkShaderModule vs_mod = 0, fs_mod = 0;
  if ((rc = pCreateSM(dev, &vs_ci, NULL, &vs_mod)) != VK_SUCCESS) die_rc("vkCreateShaderModule(vs)", rc);
  if ((rc = pCreateSM(dev, &fs_ci, NULL, &fs_mod)) != VK_SUCCESS) die_rc("vkCreateShaderModule(fs)", rc);

  VkAttachmentDescription att = {
      0, VK_FORMAT_B8G8R8A8_UNORM, VK_SAMPLE_COUNT_1_BIT,
      VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
      VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
      VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR};
  VkAttachmentReference cref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sub = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &cref, NULL, NULL, 0, NULL};
  VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &att, 1, &sub, 0, NULL};
  VkRenderPass rp = 0;
  if ((rc = pCreateRP(dev, &rpci, NULL, &rp)) != VK_SUCCESS) die_rc("vkCreateRenderPass", rc);

  VkImageView ivs[4] = {0};
  VkFramebuffer fbs[4] = {0};
  for (uint32_t i = 0; i < img_cnt; ++i) {
    VkImageViewCreateInfo ivci = {
        VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, imgs[i],
        VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_B8G8R8A8_UNORM, {0, 0, 0, 0},
        {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if ((rc = pCreateIV(dev, &ivci, NULL, &ivs[i])) != VK_SUCCESS) die_rc("vkCreateImageView", rc);
    VkFramebufferCreateInfo fbci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rp, 1, &ivs[i], 256, 256, 1};
    if ((rc = pCreateFB(dev, &fbci, NULL, &fbs[i])) != VK_SUCCESS) die_rc("vkCreateFramebuffer", rc);
  }

  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 0, NULL};
  VkPipelineLayout pl = 0;
  if ((rc = pCreatePL(dev, &plci, NULL, &pl)) != VK_SUCCESS) die_rc("vkCreatePipelineLayout", rc);

  VkPipelineShaderStageCreateInfo stages[2] = {
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs_mod, "main", NULL},
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs_mod, "main", NULL},
  };
  VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, 0, NULL, 0, NULL};
  VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
  VkViewport vp = {0.f, 0.f, 256.f, 256.f, 0.f, 1.f};
  VkRect2D scissor = {{0, 0}, {256, 256}};
  VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &scissor};
  VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_FALSE, VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE, VK_FALSE, 0.f, 0.f, 0.f, 1.f};
  VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT, VK_FALSE, 1.f, NULL, VK_FALSE, VK_FALSE};
  VkPipelineColorBlendAttachmentState cba = {VK_FALSE, 0, 0, 0, 0, 0, 0, 0xFu};
  VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE, 0, 1, &cba, {0.f, 0.f, 0.f, 0.f}};
  uint32_t dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dyn};
  VkGraphicsPipelineCreateInfo gpci = {
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, 2, stages,
      &vi, &ia, NULL, &vps, &rs, &ms, NULL, &cb, &ds, pl, rp, 0, 0, -1};
  VkPipeline pipe = 0;
  if ((rc = pCreateGP(dev, 0, 1, &gpci, NULL, &pipe)) != VK_SUCCESS || !pipe) die_rc("vkCreateGraphicsPipelines", rc);
  printf("VK_TRIANGLE_PIPELINE_OK\n");
  fflush(stdout);

  typedef VkResult (*PFN_vkCreateCommandPool)(VkDevice, const VkCommandPoolCreateInfo *, const void *, VkCommandPool *);
  typedef VkResult (*PFN_vkAllocateCommandBuffers)(VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *);
  typedef VkResult (*PFN_vkCreateFence)(VkDevice, const VkFenceCreateInfo *, const void *, VkFence *);
  typedef VkResult (*PFN_vkAcquireNextImageKHR)(VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t *);
  typedef VkResult (*PFN_vkBeginCommandBuffer)(VkCommandBuffer, const VkCommandBufferBeginInfo *);
  typedef void (*PFN_vkCmdBeginRenderPass)(VkCommandBuffer, const VkRenderPassBeginInfo *, uint32_t);
  typedef void (*PFN_vkCmdBindPipeline)(VkCommandBuffer, uint32_t, VkPipeline);
  typedef void (*PFN_vkCmdSetViewport)(VkCommandBuffer, uint32_t, uint32_t, const VkViewport *);
  typedef void (*PFN_vkCmdSetScissor)(VkCommandBuffer, uint32_t, uint32_t, const VkRect2D *);
  typedef void (*PFN_vkCmdDraw)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t);
  typedef void (*PFN_vkCmdEndRenderPass)(VkCommandBuffer);
  typedef VkResult (*PFN_vkEndCommandBuffer)(VkCommandBuffer);
  typedef VkResult (*PFN_vkQueueSubmit)(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
  typedef VkResult (*PFN_vkWaitForFences)(VkDevice, uint32_t, const VkFence *, VkBool32, uint64_t);
  typedef VkResult (*PFN_vkQueuePresentKHR)(VkQueue, const VkPresentInfoKHR *);

  PFN_vkCreateCommandPool pCreateCP = (PFN_vkCreateCommandPool)need_proc(gipa, inst, "vkCreateCommandPool");
  PFN_vkAllocateCommandBuffers pAllocCB = (PFN_vkAllocateCommandBuffers)need_proc(gipa, inst, "vkAllocateCommandBuffers");
  PFN_vkCreateFence pCreateFence = (PFN_vkCreateFence)need_proc(gipa, inst, "vkCreateFence");
  PFN_vkAcquireNextImageKHR pAcquire = (PFN_vkAcquireNextImageKHR)need_proc(gipa, inst, "vkAcquireNextImageKHR");
  PFN_vkBeginCommandBuffer pBeginCB = (PFN_vkBeginCommandBuffer)need_proc(gipa, inst, "vkBeginCommandBuffer");
  PFN_vkCmdBeginRenderPass pBeginRP = (PFN_vkCmdBeginRenderPass)need_proc(gipa, inst, "vkCmdBeginRenderPass");
  PFN_vkCmdBindPipeline pBindPipe = (PFN_vkCmdBindPipeline)need_proc(gipa, inst, "vkCmdBindPipeline");
  PFN_vkCmdSetViewport pSetVP = (PFN_vkCmdSetViewport)need_proc(gipa, inst, "vkCmdSetViewport");
  PFN_vkCmdSetScissor pSetSc = (PFN_vkCmdSetScissor)need_proc(gipa, inst, "vkCmdSetScissor");
  PFN_vkCmdDraw pDraw = (PFN_vkCmdDraw)need_proc(gipa, inst, "vkCmdDraw");
  PFN_vkCmdEndRenderPass pEndRP = (PFN_vkCmdEndRenderPass)need_proc(gipa, inst, "vkCmdEndRenderPass");
  PFN_vkEndCommandBuffer pEndCB = (PFN_vkEndCommandBuffer)need_proc(gipa, inst, "vkEndCommandBuffer");
  PFN_vkQueueSubmit pSubmit = (PFN_vkQueueSubmit)need_proc(gipa, inst, "vkQueueSubmit");
  PFN_vkWaitForFences pWaitFences = (PFN_vkWaitForFences)need_proc(gipa, inst, "vkWaitForFences");
  PFN_vkQueuePresentKHR pPresent = (PFN_vkQueuePresentKHR)need_proc(gipa, inst, "vkQueuePresentKHR");

  VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
  VkCommandPool cp = NULL;
  if ((rc = pCreateCP(dev, &cpci, NULL, &cp)) != VK_SUCCESS) die_rc("vkCreateCommandPool", rc);

  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
  VkCommandBuffer cmd_buf = NULL;
  if ((rc = pAllocCB(dev, &cbai, &cmd_buf)) != VK_SUCCESS) die_rc("vkAllocateCommandBuffers", rc);

  VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0};
  VkFence fence = NULL;
  if ((rc = pCreateFence(dev, &fci, NULL, &fence)) != VK_SUCCESS) die_rc("vkCreateFence", rc);

  typedef VkResult (*PFN_vkResetFences)(VkDevice, uint32_t, const VkFence *);
  typedef VkResult (*PFN_vkResetCommandBuffer)(VkCommandBuffer, uint32_t);
  PFN_vkResetFences pResetFences = (PFN_vkResetFences)need_proc(gipa, inst, "vkResetFences");
  PFN_vkResetCommandBuffer pResetCB = (PFN_vkResetCommandBuffer)need_proc(gipa, inst, "vkResetCommandBuffer");

  for (int frame = 0; frame < 12; ++frame) {
    uint32_t img_idx = 0;
    if ((rc = pAcquire(dev, sc, UINT64_MAX, NULL, NULL, &img_idx)) != VK_SUCCESS) die_rc("vkAcquireNextImageKHR", rc);

    if ((rc = pResetCB(cmd_buf, 0)) != VK_SUCCESS) die_rc("vkResetCommandBuffer", rc);
    VkCommandBufferBeginInfo cbbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    if ((rc = pBeginCB(cmd_buf, &cbbi)) != VK_SUCCESS) die_rc("vkBeginCommandBuffer", rc);

    VkClearValue clear_val;
    memset(&clear_val, 0, sizeof(clear_val));
    clear_val.color.float32[0] = 16.0f / 255.0f;
    clear_val.color.float32[1] = 32.0f / 255.0f;
    clear_val.color.float32[2] = 64.0f / 255.0f;
    clear_val.color.float32[3] = 1.0f;
    VkRenderPassBeginInfo rpbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fbs[img_idx % img_cnt], {{0, 0}, {256, 256}}, 1, &clear_val};
    pBeginRP(cmd_buf, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    pBindPipe(cmd_buf, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    pSetVP(cmd_buf, 0, 1, &vp);
    pSetSc(cmd_buf, 0, 1, &scissor);
    pDraw(cmd_buf, 3, 1, 0, 0);
    pEndRP(cmd_buf);
    if ((rc = pEndCB(cmd_buf)) != VK_SUCCESS) die_rc("vkEndCommandBuffer", rc);

    if ((rc = pResetFences(dev, 1, &fence)) != VK_SUCCESS) die_rc("vkResetFences", rc);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cmd_buf, 0, NULL};
    if ((rc = pSubmit(queue, 1, &si, fence)) != VK_SUCCESS) die_rc("vkQueueSubmit", rc);
    if ((rc = pWaitFences(dev, 1, &fence, VK_TRUE, UINT64_MAX)) != VK_SUCCESS) die_rc("vkWaitForFences", rc);

    VkResult pres_rc = VK_SUCCESS;
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 0, NULL, 1, &sc, &img_idx, &pres_rc};
    if ((rc = pPresent(queue, &pi)) != VK_SUCCESS) die_rc("vkQueuePresentKHR", rc);

    if (frame == 0) {
      printf("VK_TRIANGLE_PRESENT_OK\n");
      fflush(stdout);
    }
    usleep(50000);
  }
  usleep(500000);
  dlclose(lib);
  return 0;
}
