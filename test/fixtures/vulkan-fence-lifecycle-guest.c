#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>

typedef int32_t VkResult;
typedef uint32_t VkBool32;
typedef uint32_t VkFlags;
typedef void* VkInstance;
typedef void* VkPhysicalDevice;
typedef void* VkDevice;
typedef void* VkFence;

#define VK_SUCCESS 0
#define VK_NOT_READY 1
#define VK_TIMEOUT 2
#define VK_TRUE 1
#define VK_FENCE_CREATE_SIGNALED_BIT 1

typedef struct {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  const void* pApplicationInfo;
  uint32_t enabledLayerCount;
  const char* const* ppEnabledLayerNames;
  uint32_t enabledExtensionCount;
  const char* const* ppEnabledExtensionNames;
} VkInstanceCreateInfo;

typedef struct {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
  uint32_t queueFamilyIndex;
  uint32_t queueCount;
  const float* pQueuePriorities;
} VkDeviceQueueCreateInfo;

typedef struct {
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

typedef struct {
  uint32_t sType;
  const void* pNext;
  VkFlags flags;
} VkFenceCreateInfo;

typedef VkResult (*PFN_vkCreateInstance)(const VkInstanceCreateInfo*, const void*, VkInstance*);
typedef void (*PFN_vkDestroyInstance)(VkInstance, const void*);
typedef VkResult (*PFN_vkEnumeratePhysicalDevices)(VkInstance, uint32_t*, VkPhysicalDevice*);
typedef VkResult (*PFN_vkCreateDevice)(VkPhysicalDevice, const VkDeviceCreateInfo*, const void*, VkDevice*);
typedef void* (*PFN_vkGetDeviceProcAddr)(VkDevice, const char*);
typedef void (*PFN_vkDestroyDevice)(VkDevice, const void*);
typedef VkResult (*PFN_vkCreateFence)(VkDevice, const VkFenceCreateInfo*, const void*, VkFence*);
typedef VkResult (*PFN_vkGetFenceStatus)(VkDevice, VkFence);
typedef VkResult (*PFN_vkWaitForFences)(VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t);
typedef VkResult (*PFN_vkResetFences)(VkDevice, uint32_t, const VkFence*);
typedef void (*PFN_vkDestroyFence)(VkDevice, VkFence, const void*);

static int fail(const char* step, int32_t rc) {
  fprintf(stderr, "FAIL %s rc=%d\n", step, rc);
  return 1;
}

int main(void) {
  void* lib = dlopen("libvulkan.so.1", RTLD_NOW);
  if (!lib) {
    fprintf(stderr, "FAIL dlopen: %s\n", dlerror());
    return 1;
  }

  PFN_vkCreateInstance pCreateInstance = (PFN_vkCreateInstance)dlsym(lib, "vkCreateInstance");
  PFN_vkDestroyInstance pDestroyInstance = (PFN_vkDestroyInstance)dlsym(lib, "vkDestroyInstance");
  PFN_vkEnumeratePhysicalDevices pEnumPhys = (PFN_vkEnumeratePhysicalDevices)dlsym(lib, "vkEnumeratePhysicalDevices");
  PFN_vkCreateDevice pCreateDevice = (PFN_vkCreateDevice)dlsym(lib, "vkCreateDevice");
  PFN_vkGetDeviceProcAddr pGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)dlsym(lib, "vkGetDeviceProcAddr");
  if (!pCreateInstance || !pDestroyInstance || !pEnumPhys || !pCreateDevice || !pGetDeviceProcAddr) {
    return fail("dlsym_instance", -1);
  }

  VkInstanceCreateInfo ici = {1, NULL, 0, NULL, 0, NULL, 0, NULL};
  VkInstance inst = NULL;
  VkResult rc = pCreateInstance(&ici, NULL, &inst);
  if (rc != VK_SUCCESS || !inst) return fail("vkCreateInstance", rc);

  uint32_t phys_count = 1;
  VkPhysicalDevice phys = NULL;
  rc = pEnumPhys(inst, &phys_count, &phys);
  if (rc != VK_SUCCESS || phys_count == 0 || !phys) return fail("vkEnumeratePhysicalDevices", rc);

  float prio = 1.0f;
  VkDeviceQueueCreateInfo qci = {2, NULL, 0, 0, 1, &prio};
  VkDeviceCreateInfo dci = {3, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
  VkDevice dev = NULL;
  rc = pCreateDevice(phys, &dci, NULL, &dev);
  if (rc != VK_SUCCESS || !dev) return fail("vkCreateDevice", rc);

  PFN_vkDestroyDevice pDestroyDevice = (PFN_vkDestroyDevice)pGetDeviceProcAddr(dev, "vkDestroyDevice");
  PFN_vkCreateFence pCreateFence = (PFN_vkCreateFence)pGetDeviceProcAddr(dev, "vkCreateFence");
  PFN_vkGetFenceStatus pGetFenceStatus = (PFN_vkGetFenceStatus)pGetDeviceProcAddr(dev, "vkGetFenceStatus");
  PFN_vkWaitForFences pWaitForFences = (PFN_vkWaitForFences)pGetDeviceProcAddr(dev, "vkWaitForFences");
  PFN_vkResetFences pResetFences = (PFN_vkResetFences)pGetDeviceProcAddr(dev, "vkResetFences");
  PFN_vkDestroyFence pDestroyFence = (PFN_vkDestroyFence)pGetDeviceProcAddr(dev, "vkDestroyFence");
  if (!pDestroyDevice || !pCreateFence || !pGetFenceStatus || !pWaitForFences || !pResetFences || !pDestroyFence) {
    return fail("vkGetDeviceProcAddr", -1);
  }

  VkFenceCreateInfo fci_unsig = {8, NULL, 0};
  VkFence f_unsig = NULL;
  rc = pCreateFence(dev, &fci_unsig, NULL, &f_unsig);
  if (rc != VK_SUCCESS || !f_unsig) return fail("vkCreateFence(unsig)", rc);

  rc = pGetFenceStatus(dev, f_unsig);
  if (rc != VK_NOT_READY) return fail("vkGetFenceStatus(unsig)", rc);

  rc = pWaitForFences(dev, 1, &f_unsig, VK_TRUE, 0);
  if (rc != VK_TIMEOUT) return fail("vkWaitForFences(unsig,0)", rc);

  VkFenceCreateInfo fci_sig = {8, NULL, VK_FENCE_CREATE_SIGNALED_BIT};
  VkFence f_sig = NULL;
  rc = pCreateFence(dev, &fci_sig, NULL, &f_sig);
  if (rc != VK_SUCCESS || !f_sig) return fail("vkCreateFence(sig)", rc);

  rc = pGetFenceStatus(dev, f_sig);
  if (rc != VK_SUCCESS) return fail("vkGetFenceStatus(sig)", rc);

  rc = pWaitForFences(dev, 1, &f_sig, VK_TRUE, 0);
  if (rc != VK_SUCCESS) return fail("vkWaitForFences(sig,0)", rc);

  rc = pResetFences(dev, 1, &f_sig);
  if (rc != VK_SUCCESS) return fail("vkResetFences(sig)", rc);

  rc = pGetFenceStatus(dev, f_sig);
  if (rc != VK_NOT_READY) return fail("vkGetFenceStatus(reset)", rc);

  rc = pWaitForFences(dev, 1, &f_sig, VK_TRUE, 0);
  if (rc != VK_TIMEOUT) return fail("vkWaitForFences(reset,0)", rc);

  pDestroyFence(dev, f_unsig, NULL);
  pDestroyFence(dev, f_sig, NULL);
  pDestroyDevice(dev, NULL);
  pDestroyInstance(inst, NULL);
  dlclose(lib);

  printf("VK_FENCE_LIFECYCLE_OK\n");
  return 0;
}
