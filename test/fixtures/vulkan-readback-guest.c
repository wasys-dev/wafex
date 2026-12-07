/* SPDX-License-Identifier: MIT */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t VkBool32;
typedef uint32_t VkFlags;
typedef int32_t VkResult;
typedef uint64_t VkDeviceSize;
typedef struct VkInstance_T *VkInstance;
typedef struct VkPhysicalDevice_T *VkPhysicalDevice;
typedef struct VkDevice_T *VkDevice;
typedef struct VkQueue_T *VkQueue;
typedef struct VkCommandPool_T *VkCommandPool;
typedef struct VkCommandBuffer_T *VkCommandBuffer;
typedef struct VkFence_T *VkFence;
typedef uint64_t VkImage;
typedef uint64_t VkBuffer;
typedef uint64_t VkDeviceMemory;

enum {
  VK_SUCCESS = 0,
  VK_TRUE = 1,
  VK_WHOLE_SIZE = ~0ULL,
  VK_FORMAT_B8G8R8A8_UNORM = 44,
  VK_IMAGE_TYPE_2D = 1,
  VK_IMAGE_TILING_OPTIMAL = 0,
  VK_IMAGE_USAGE_TRANSFER_SRC_BIT = 0x1,
  VK_IMAGE_USAGE_TRANSFER_DST_BIT = 0x2,
  VK_BUFFER_USAGE_TRANSFER_DST_BIT = 0x2,
  VK_SHARING_MODE_EXCLUSIVE = 0,
  VK_IMAGE_LAYOUT_UNDEFINED = 0,
  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL = 7,
  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL = 6,
  VK_IMAGE_ASPECT_COLOR_BIT = 0x1,
  VK_SAMPLE_COUNT_1_BIT = 0x1,
  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 0x2,
  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT = 0x4,
  VK_COMMAND_BUFFER_LEVEL_PRIMARY = 0,
  VK_PIPELINE_STAGE_TRANSFER_BIT = 0x1000,
  VK_PIPELINE_STAGE_HOST_BIT = 0x4000,
  VK_ACCESS_TRANSFER_WRITE_BIT = 0x1000,
  VK_ACCESS_TRANSFER_READ_BIT = 0x800,
  VK_ACCESS_HOST_READ_BIT = 0x2000,
};

typedef struct { uint32_t sType; const void *pNext; VkFlags flags; const void *pApplicationInfo; uint32_t enabledLayerCount; const char *const *ppEnabledLayerNames; uint32_t enabledExtensionCount; const char *const *ppEnabledExtensionNames; } VkInstanceCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t queueFamilyIndex; uint32_t queueCount; const float *pQueuePriorities; } VkDeviceQueueCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t queueCreateInfoCount; const VkDeviceQueueCreateInfo *pQueueCreateInfos; uint32_t enabledLayerCount; const char *const *ppEnabledLayerNames; uint32_t enabledExtensionCount; const char *const *ppEnabledExtensionNames; const void *pEnabledFeatures; } VkDeviceCreateInfo;
typedef struct { uint32_t width, height, depth; } VkExtent3D;
typedef struct { int32_t x, y, z; } VkOffset3D;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t imageType; uint32_t format; VkExtent3D extent; uint32_t mipLevels; uint32_t arrayLayers; uint32_t samples; uint32_t tiling; VkFlags usage; uint32_t sharingMode; uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices; uint32_t initialLayout; } VkImageCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; VkDeviceSize size; VkFlags usage; uint32_t sharingMode; uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices; } VkBufferCreateInfo;
typedef struct { VkDeviceSize size; VkDeviceSize alignment; uint32_t memoryTypeBits; } VkMemoryRequirements;
typedef struct { uint32_t sType; const void *pNext; VkDeviceSize allocationSize; uint32_t memoryTypeIndex; } VkMemoryAllocateInfo;
typedef struct { VkFlags propertyFlags; uint32_t heapIndex; } VkMemoryType;
typedef struct { VkDeviceSize size; VkFlags flags; } VkMemoryHeap;
typedef struct { uint32_t memoryTypeCount; VkMemoryType memoryTypes[32]; uint32_t memoryHeapCount; VkMemoryHeap memoryHeaps[16]; } VkPhysicalDeviceMemoryProperties;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; uint32_t queueFamilyIndex; } VkCommandPoolCreateInfo;
typedef struct { uint32_t sType; const void *pNext; VkCommandPool commandPool; uint32_t level; uint32_t commandBufferCount; } VkCommandBufferAllocateInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; const void *pInheritanceInfo; } VkCommandBufferBeginInfo;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags; } VkFenceCreateInfo;
typedef struct { uint32_t aspectMask; uint32_t baseMipLevel; uint32_t levelCount; uint32_t baseArrayLayer; uint32_t layerCount; } VkImageSubresourceRange;
typedef struct { uint32_t aspectMask; uint32_t mipLevel; uint32_t baseArrayLayer; uint32_t layerCount; } VkImageSubresourceLayers;
typedef union { float float32[4]; int32_t int32[4]; uint32_t uint32[4]; } VkClearColorValue;
typedef struct { VkDeviceSize bufferOffset; uint32_t bufferRowLength; uint32_t bufferImageHeight; VkImageSubresourceLayers imageSubresource; VkOffset3D imageOffset; VkExtent3D imageExtent; } VkBufferImageCopy;
typedef struct { uint32_t sType; const void *pNext; VkFlags srcAccessMask; VkFlags dstAccessMask; uint32_t oldLayout; uint32_t newLayout; uint32_t srcQueueFamilyIndex; uint32_t dstQueueFamilyIndex; VkImage image; VkImageSubresourceRange subresourceRange; } VkImageMemoryBarrier;
typedef struct { uint32_t sType; const void *pNext; VkFlags srcAccessMask; VkFlags dstAccessMask; VkBuffer buffer; VkDeviceSize offset; VkDeviceSize size; } VkBufferMemoryBarrier;
typedef struct { uint32_t sType; const void *pNext; uint32_t waitSemaphoreCount; const uint64_t *pWaitSemaphores; const VkFlags *pWaitDstStageMask; uint32_t commandBufferCount; const VkCommandBuffer *pCommandBuffers; uint32_t signalSemaphoreCount; const uint64_t *pSignalSemaphores; } VkSubmitInfo;

static uint32_t find_mem_type(const VkPhysicalDeviceMemoryProperties *props, uint32_t bits, VkFlags req) {
  uint32_t count = props->memoryTypeCount <= 32u ? props->memoryTypeCount : 32u;
  for (uint32_t i = 0; i < count; ++i) {
    if ((bits & (1u << i)) && (props->memoryTypes[i].propertyFlags & req) == req) {
      return i;
    }
  }
  return 0;
}

int main(void) {
  void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
  if (!lib) {
    fprintf(stderr, "dlopen(libvulkan.so.1) failed: %s\n", dlerror());
    return 1;
  }
#define LOAD(name) name##_t p_##name = (name##_t)dlsym(lib, #name); if (!p_##name) { fprintf(stderr, "missing %s\n", #name); return 2; }
  typedef VkResult (*vkCreateInstance_t)(const VkInstanceCreateInfo*, const void*, VkInstance*);
  typedef void (*vkDestroyInstance_t)(VkInstance, const void*);
  typedef VkResult (*vkEnumeratePhysicalDevices_t)(VkInstance, uint32_t*, VkPhysicalDevice*);
  typedef void (*vkGetPhysicalDeviceMemoryProperties_t)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties*);
  typedef VkResult (*vkCreateDevice_t)(VkPhysicalDevice, const VkDeviceCreateInfo*, const void*, VkDevice*);
  typedef void (*vkDestroyDevice_t)(VkDevice, const void*);
  typedef void (*vkGetDeviceQueue_t)(VkDevice, uint32_t, uint32_t, VkQueue*);
  typedef VkResult (*vkCreateImage_t)(VkDevice, const VkImageCreateInfo*, const void*, VkImage*);
  typedef void (*vkDestroyImage_t)(VkDevice, VkImage, const void*);
  typedef void (*vkGetImageMemoryRequirements_t)(VkDevice, VkImage, VkMemoryRequirements*);
  typedef VkResult (*vkBindImageMemory_t)(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize);
  typedef VkResult (*vkCreateBuffer_t)(VkDevice, const VkBufferCreateInfo*, const void*, VkBuffer*);
  typedef void (*vkDestroyBuffer_t)(VkDevice, VkBuffer, const void*);
  typedef void (*vkGetBufferMemoryRequirements_t)(VkDevice, VkBuffer, VkMemoryRequirements*);
  typedef VkResult (*vkBindBufferMemory_t)(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize);
  typedef VkResult (*vkAllocateMemory_t)(VkDevice, const VkMemoryAllocateInfo*, const void*, VkDeviceMemory*);
  typedef void (*vkFreeMemory_t)(VkDevice, VkDeviceMemory, const void*);
  typedef VkResult (*vkMapMemory_t)(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkFlags, void**);
  typedef void (*vkUnmapMemory_t)(VkDevice, VkDeviceMemory);
  typedef VkResult (*vkCreateCommandPool_t)(VkDevice, const VkCommandPoolCreateInfo*, const void*, VkCommandPool*);
  typedef void (*vkDestroyCommandPool_t)(VkDevice, VkCommandPool, const void*);
  typedef VkResult (*vkAllocateCommandBuffers_t)(VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer*);
  typedef VkResult (*vkBeginCommandBuffer_t)(VkCommandBuffer, const VkCommandBufferBeginInfo*);
  typedef VkResult (*vkEndCommandBuffer_t)(VkCommandBuffer);
  typedef void (*vkCmdPipelineBarrier_t)(VkCommandBuffer, VkFlags, VkFlags, VkFlags, uint32_t, const void*, uint32_t, const VkBufferMemoryBarrier*, uint32_t, const VkImageMemoryBarrier*);
  typedef void (*vkCmdClearColorImage_t)(VkCommandBuffer, VkImage, uint32_t, const VkClearColorValue*, uint32_t, const VkImageSubresourceRange*);
  typedef void (*vkCmdCopyImageToBuffer_t)(VkCommandBuffer, VkImage, uint32_t, VkBuffer, uint32_t, const VkBufferImageCopy*);
  typedef VkResult (*vkCreateFence_t)(VkDevice, const VkFenceCreateInfo*, const void*, VkFence*);
  typedef void (*vkDestroyFence_t)(VkDevice, VkFence, const void*);
  typedef VkResult (*vkQueueSubmit_t)(VkQueue, uint32_t, const VkSubmitInfo*, VkFence);
  typedef VkResult (*vkWaitForFences_t)(VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t);

  LOAD(vkCreateInstance); LOAD(vkDestroyInstance);
  LOAD(vkEnumeratePhysicalDevices); LOAD(vkGetPhysicalDeviceMemoryProperties);
  LOAD(vkCreateDevice); LOAD(vkDestroyDevice); LOAD(vkGetDeviceQueue);
  LOAD(vkCreateImage); LOAD(vkDestroyImage); LOAD(vkGetImageMemoryRequirements); LOAD(vkBindImageMemory);
  LOAD(vkCreateBuffer); LOAD(vkDestroyBuffer); LOAD(vkGetBufferMemoryRequirements); LOAD(vkBindBufferMemory);
  LOAD(vkAllocateMemory); LOAD(vkFreeMemory); LOAD(vkMapMemory); LOAD(vkUnmapMemory);
  LOAD(vkCreateCommandPool); LOAD(vkDestroyCommandPool); LOAD(vkAllocateCommandBuffers);
  LOAD(vkBeginCommandBuffer); LOAD(vkEndCommandBuffer);
  LOAD(vkCmdPipelineBarrier); LOAD(vkCmdClearColorImage); LOAD(vkCmdCopyImageToBuffer);
  LOAD(vkCreateFence); LOAD(vkDestroyFence); LOAD(vkQueueSubmit); LOAD(vkWaitForFences);

  VkInstance inst = NULL;
  VkInstanceCreateInfo ici = {1, NULL, 0, NULL, 0, NULL, 0, NULL};
  if (p_vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) return 3;

  uint32_t pd_count = 1;
  VkPhysicalDevice pd = NULL;
  if (p_vkEnumeratePhysicalDevices(inst, &pd_count, &pd) != VK_SUCCESS || !pd) return 4;
  VkPhysicalDeviceMemoryProperties mem_props;
  memset(&mem_props, 0, sizeof(mem_props));
  p_vkGetPhysicalDeviceMemoryProperties(pd, &mem_props);

  float prio = 1.0f;
  VkDeviceQueueCreateInfo qci = {2, NULL, 0, 0, 1, &prio};
  VkDeviceCreateInfo dci = {3, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
  VkDevice dev = NULL;
  if (p_vkCreateDevice(pd, &dci, NULL, &dev) != VK_SUCCESS) return 5;
  VkQueue queue = NULL;
  p_vkGetDeviceQueue(dev, 0, 0, &queue);

  const uint32_t W = 4, H = 4;
  VkImage img = 0;
  VkImageCreateInfo imci = {14, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_B8G8R8A8_UNORM, {W, H, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
  if (p_vkCreateImage(dev, &imci, NULL, &img) != VK_SUCCESS) return 6;
  VkMemoryRequirements im_req = {0};
  p_vkGetImageMemoryRequirements(dev, img, &im_req);
  VkDeviceMemory im_mem = 0;
  VkMemoryAllocateInfo im_ai = {5, NULL, im_req.size ? im_req.size : W * H * 4, find_mem_type(&mem_props, im_req.memoryTypeBits, 0)};
  if (p_vkAllocateMemory(dev, &im_ai, NULL, &im_mem) != VK_SUCCESS) return 7;
  if (p_vkBindImageMemory(dev, img, im_mem, 0) != VK_SUCCESS) return 8;

  const VkDeviceSize buf_bytes = W * H * 4;
  VkBuffer buf = 0;
  VkBufferCreateInfo bci = {12, NULL, 0, buf_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
  if (p_vkCreateBuffer(dev, &bci, NULL, &buf) != VK_SUCCESS) return 9;
  VkMemoryRequirements buf_req = {0};
  p_vkGetBufferMemoryRequirements(dev, buf, &buf_req);
  VkDeviceMemory buf_mem = 0;
  VkMemoryAllocateInfo buf_ai = {5, NULL, buf_req.size ? buf_req.size : buf_bytes, find_mem_type(&mem_props, buf_req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
  if (p_vkAllocateMemory(dev, &buf_ai, NULL, &buf_mem) != VK_SUCCESS) return 10;
  if (p_vkBindBufferMemory(dev, buf, buf_mem, 0) != VK_SUCCESS) return 11;

  /* Persistent vkMapMemory before GPU submit, filled with sentinel 0x5A */
  uint8_t *mapped = NULL;
  if (p_vkMapMemory(dev, buf_mem, 0, buf_bytes, 0, (void **)&mapped) != VK_SUCCESS || !mapped) return 12;
  memset(mapped, 0x5A, (size_t)buf_bytes);

  VkCommandPool pool = NULL;
  VkCommandPoolCreateInfo cpci = {39, NULL, 0, 0};
  if (p_vkCreateCommandPool(dev, &cpci, NULL, &pool) != VK_SUCCESS) return 13;
  VkCommandBuffer cmd = NULL;
  VkCommandBufferAllocateInfo cbai = {40, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
  if (p_vkAllocateCommandBuffers(dev, &cbai, &cmd) != VK_SUCCESS) return 14;

  VkCommandBufferBeginInfo cbbi = {42, NULL, 0, NULL};
  if (p_vkBeginCommandBuffer(cmd, &cbbi) != VK_SUCCESS) return 15;

  VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkImageMemoryBarrier to_dst = {45, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ~0u, ~0u, img, range};
  p_vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_dst);

  /* Clear to BGRA8 (B=0x33, G=0x66, R=0x99, A=0xFF) */
  VkClearColorValue clear_val;
  clear_val.float32[0] = 0x99 / 255.0f;
  clear_val.float32[1] = 0x66 / 255.0f;
  clear_val.float32[2] = 0x33 / 255.0f;
  clear_val.float32[3] = 1.0f;
  p_vkCmdClearColorImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear_val, 1, &range);

  VkImageMemoryBarrier to_src = {45, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ~0u, ~0u, img, range};
  p_vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_src);

  VkBufferImageCopy copy = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
  p_vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy);

  VkBufferMemoryBarrier to_host = {44, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT, buf, 0, VK_WHOLE_SIZE};
  p_vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &to_host, 0, NULL);
  if (p_vkEndCommandBuffer(cmd) != VK_SUCCESS) return 16;

  VkFence fence = NULL;
  VkFenceCreateInfo fci = {8, NULL, 0};
  if (p_vkCreateFence(dev, &fci, NULL, &fence) != VK_SUCCESS) return 17;
  VkSubmitInfo si = {4, NULL, 0, NULL, NULL, 1, &cmd, 0, NULL};
  if (p_vkQueueSubmit(queue, 1, &si, fence) != VK_SUCCESS) return 18;
  if (p_vkWaitForFences(dev, 1, &fence, VK_TRUE, ~0ULL) != VK_SUCCESS) return 19;

  /* Byte-for-byte check WITHOUT vkInvalidateMappedMemoryRanges */
  const uint8_t expected[4] = {0x33, 0x66, 0x99, 0xFF};
  for (uint32_t i = 0; i < W * H; ++i) {
    if (memcmp(mapped + i * 4, expected, 4) != 0) {
      fprintf(stderr, "VK_READBACK_MISMATCH px=%u got=%02x%02x%02x%02x\n",
              i, mapped[i * 4], mapped[i * 4 + 1], mapped[i * 4 + 2], mapped[i * 4 + 3]);
      return 20;
    }
  }
  printf("VK_READBACK_COHERENT_OK\n");
  fflush(stdout);

  p_vkUnmapMemory(dev, buf_mem);
  p_vkDestroyFence(dev, fence, NULL);
  p_vkDestroyCommandPool(dev, pool, NULL);
  p_vkDestroyBuffer(dev, buf, NULL);
  p_vkFreeMemory(dev, buf_mem, NULL);
  p_vkDestroyImage(dev, img, NULL);
  p_vkFreeMemory(dev, im_mem, NULL);
  p_vkDestroyDevice(dev, NULL);
  p_vkDestroyInstance(inst, NULL);
  dlclose(lib);
  return 0;
}
