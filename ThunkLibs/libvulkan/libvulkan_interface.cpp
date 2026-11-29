// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <common/GeneratorInterface.h>

#include "VulkanBridgeRuntime.h"

template<auto>
struct fex_gen_config {};

template<typename>
struct fex_gen_type {};

template<auto, int, typename = void>
struct fex_gen_param {};

template<> struct fex_gen_type<VkInstance_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkPhysicalDevice_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkDevice_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkQueue_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkCommandPool_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkCommandBuffer_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkBuffer_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkDeviceMemory_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkShaderModule_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkPipelineLayout_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkPipeline_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkRenderPass_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkFramebuffer_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkSwapchainKHR_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkSurfaceKHR_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkSemaphore_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkFence_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkDescriptorSetLayout_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkDescriptorPool_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkDescriptorSet_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkImage_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkImageView_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkSampler_T> : fexgen::opaque_type {};
template<> struct fex_gen_type<VkPipelineCache_T> : fexgen::opaque_type {};

template<> struct fex_gen_config<&::fex_vkCreateInstance> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroyInstance> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkEnumeratePhysicalDevices> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetPhysicalDeviceProperties> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetPhysicalDeviceQueueFamilyProperties> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetPhysicalDeviceMemoryProperties> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateDevice> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroyDevice> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetDeviceQueue> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateSwapchainKHR> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkAcquireNextImageKHR> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkQueuePresentKHR> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateShaderModule> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroyShaderModule> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateBuffer> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkAllocateMemory> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkMapMemory> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkUnmapMemory> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkFlushMappedMemoryRanges> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkUploadMappedRange> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkBindBufferMemory> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateDescriptorSetLayout> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroyDescriptorSetLayout> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateDescriptorPool> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroyDescriptorPool> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkAllocateDescriptorSets> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkUpdateDescriptorSets> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreatePipelineLayout> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateGraphicsPipelines> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateComputePipelines> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateCommandPool> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkAllocateCommandBuffers> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkBeginCommandBuffer> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdBindPipeline> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdBindDescriptorSets> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdBeginRenderPass> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdBindVertexBuffers> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdBindIndexBuffer> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdDraw> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdDrawIndexed> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdDispatch> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdEndRenderPass> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkEndCommandBuffer> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkQueueSubmit> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkQueueWaitIdle> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDeviceWaitIdle> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkEnumerateInstanceExtensionProperties> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkEnumerateInstanceLayerProperties> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkEnumerateDeviceExtensionProperties> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetPhysicalDeviceFeatures> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetPhysicalDeviceSurfaceSupportKHR> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetPhysicalDeviceSurfaceCapabilitiesKHR> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetPhysicalDeviceSurfaceFormatsKHR> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetPhysicalDeviceSurfacePresentModesKHR> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateHeadlessSurfaceEXT> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateXlibSurfaceKHR> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateWaylandSurfaceKHR> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroySurfaceKHR> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetSwapchainImagesKHR> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateImage> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroyImage> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetImageMemoryRequirements> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkBindImageMemory> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateImageView> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroyImageView> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateSampler> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroySampler> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetBufferMemoryRequirements> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdSetViewport> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdSetScissor> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdPipelineBarrier> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdCopyBufferToImage> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkWaitForFences> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkResetFences> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateFence> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroyFence> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateSemaphore> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroySemaphore> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateRenderPass> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroyRenderPass> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreateFramebuffer> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroyFramebuffer> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCreatePipelineCache> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroyPipelineCache> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroyPipeline> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroyPipelineLayout> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroySwapchainKHR> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroyBuffer> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkDestroyCommandPool> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkFreeMemory> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkFreeCommandBuffers> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkResetCommandBuffer> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkResetCommandPool> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetImageSubresourceLayout> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetPhysicalDeviceFormatProperties> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetPhysicalDeviceXlibPresentationSupportKHR> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetPhysicalDeviceWaylandPresentationSupportKHR> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkEnumerateInstanceVersion> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkEnumerateDeviceLayerProperties> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdCopyBuffer> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdCopyImage> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdPushConstants> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdUpdateBuffer> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetDeviceQueue2> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdBlitImage> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdBeginRendering> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdEndRendering> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdDrawIndirect> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdDrawIndexedIndirect> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdDispatchIndirect> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdSetBlendConstants> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdSetStencilReference> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetSemaphoreCounterValue> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkSignalSemaphore> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkWaitSemaphores> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdSetCullMode> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdSetFrontFace> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdSetPrimitiveTopology> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdSetDepthTestEnable> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdSetDepthWriteEnable> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdSetDepthCompareOp> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkCmdSetStencilTestEnable> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetPhysicalDeviceFeatures2> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetPhysicalDeviceProperties2> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_vkGetPhysicalDeviceFormatProperties2> : fexgen::custom_host_impl {};
